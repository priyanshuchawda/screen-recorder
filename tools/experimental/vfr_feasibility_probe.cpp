#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "build_info.h"
#include "encoder/encoder_probe.h"
#include "encoder/video_encoder.h"
#include "storage/mux_writer.h"
#include "utils/render_frame.h"

using Microsoft::WRL::ComPtr;

namespace {
constexpr uint32_t kWidth = 1280;
constexpr uint32_t kHeight = 720;
constexpr uint32_t kNominalFps = 60;
constexpr uint32_t kBitrate = 5'000'000;
constexpr int64_t kTicksPerSecond = 10'000'000;
constexpr int64_t kTotalDuration = 12 * kTicksPerSecond;
constexpr uint32_t kAudioRate = 48'000;
constexpr uint32_t kAudioBlockFrames = 480; // 10 ms PCM blocks

struct InputFrame {
    int64_t pts = 0;
    int64_t duration = 0;
    uint8_t luma = 64;
    std::string phase;
    uint32_t ordinal = 0;
    bool av_marker = false;
};

struct EncodedFrame {
    sr::VideoEncoder::AsyncEncodedOutput output;
};

struct MuxEvent {
    int64_t pts = 0;
    int64_t duration = 0;
    bool video = false;
    ComPtr<IMFSample> sample;
    std::chrono::steady_clock::time_point enqueued_at{};
    size_t payload_bytes = 0;
    uint64_t allocated_bytes = 0;
};

enum class FragmentPolicy { Default, OneCodedSequence, MinimumDuration2s };

HRESULT create_silence_sample(int64_t pts, ComPtr<IMFSample>& sample);
HRESULT create_marker_audio_sample(int64_t pts, ComPtr<IMFSample>& sample, bool float_audio = false);

bool extract_h264_sequence_header(IMFSample* sample, std::vector<BYTE>& header) {
    if (!sample) return false;
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = sample->ConvertToContiguousBuffer(&buffer);
    if (FAILED(hr)) return false;
    BYTE* data = nullptr;
    DWORD max_length = 0, current_length = 0;
    hr = buffer->Lock(&data, &max_length, &current_length);
    if (FAILED(hr)) return false;
    struct StartCode { size_t offset; size_t length; };
    std::vector<StartCode> starts;
    for (size_t i = 0; i + 3 <= current_length;) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            starts.push_back({i, 3});
            i += 3;
        } else if (i + 4 <= current_length && data[i] == 0 && data[i + 1] == 0 &&
                   data[i + 2] == 0 && data[i + 3] == 1) {
            starts.push_back({i, 4});
            i += 4;
        } else {
            ++i;
        }
    }
    bool found_sps = false, found_pps = false;
    for (size_t i = 0; i < starts.size(); ++i) {
        const size_t nal = starts[i].offset + starts[i].length;
        const size_t end = i + 1 < starts.size() ? starts[i + 1].offset : current_length;
        if (nal >= end) continue;
        const BYTE type = data[nal] & 0x1f;
        if (type == 7 || type == 8) {
            header.insert(header.end(), data + starts[i].offset, data + end);
            found_sps = found_sps || type == 7;
            found_pps = found_pps || type == 8;
        }
    }
    buffer->Unlock();
    return found_sps && found_pps;
}

struct H264AccessUnitInspection {
    bool parsed = false;
    bool annex_b = false;
    bool idr = false;
    DWORD bytes = 0;
};

H264AccessUnitInspection inspect_h264_access_unit(IMFSample* sample) {
    H264AccessUnitInspection result{};
    if (!sample) return result;
    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) || !buffer) return result;
    BYTE* data = nullptr;
    DWORD maximum = 0, current = 0;
    if (FAILED(buffer->Lock(&data, &maximum, &current)) || !data) return result;
    result.bytes = current;
    auto nal_type = [](BYTE value) { return static_cast<BYTE>(value & 0x1f); };

    size_t first_start_length = 0;
    if (current >= 4 && data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1 &&
        current > 4 && nal_type(data[4]) > 0 && nal_type(data[4]) < 24) {
        first_start_length = 4;
    } else if (current >= 4 && data[0] == 0 && data[1] == 0 && data[2] == 1 &&
               nal_type(data[3]) > 0 && nal_type(data[3]) < 24) {
        first_start_length = 3;
    }
    if (first_start_length != 0) {
        result.parsed = true;
        result.annex_b = true;
        size_t offset = first_start_length;
        if (nal_type(data[offset]) == 5) result.idr = true;
        while (offset + 3 < current) {
            size_t code_length = 0;
            if (data[offset] == 0 && data[offset + 1] == 0 && data[offset + 2] == 1) {
                code_length = 3;
            } else if (offset + 4 < current && data[offset] == 0 && data[offset + 1] == 0 &&
                       data[offset + 2] == 0 && data[offset + 3] == 1) {
                code_length = 4;
            }
            if (code_length != 0) {
                const size_t nal = offset + code_length;
                if (nal < current && nal_type(data[nal]) == 5) result.idr = true;
                offset = nal;
            } else {
                ++offset;
            }
        }
    } else {
        // Media Foundation H.264 samples are commonly length-prefixed. This
        // probe's negotiated sequence header specifies a four-byte NAL length.
        size_t offset = 0;
        bool valid = current >= 4;
        while (valid && offset + 4 <= current) {
            const uint32_t length = (static_cast<uint32_t>(data[offset]) << 24) |
                (static_cast<uint32_t>(data[offset + 1]) << 16) |
                (static_cast<uint32_t>(data[offset + 2]) << 8) |
                static_cast<uint32_t>(data[offset + 3]);
            offset += 4;
            if (length == 0 || length > current - offset) { valid = false; break; }
            if (nal_type(data[offset]) == 5) result.idr = true;
            offset += length;
        }
        result.parsed = valid && offset == current;
    }
    buffer->Unlock();
    return result;
}

HRESULT write_fragmented_media(const std::wstring& path,
                                    IMFMediaType* encoder_output_type,
                                    const std::vector<BYTE>& sequence_header,
                                    const std::vector<EncodedFrame>& frames,
                                    bool use_existing_sink_stream,
                                    bool include_audio,
                                    bool av_markers,
                                    uint32_t checkpoint_after_video_written,
                                    const std::wstring& checkpoint_marker,
                                    const std::wstring& checkpoint_status) {
    if (!encoder_output_type || sequence_header.empty() || frames.empty()) return E_INVALIDARG;
    ComPtr<IMFMediaType> video_type;
    HRESULT hr = MFCreateMediaType(&video_type);
    if (SUCCEEDED(hr)) hr = encoder_output_type->CopyAllItems(video_type.Get());
    if (SUCCEEDED(hr)) hr = video_type->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER,
        sequence_header.data(), static_cast<UINT32>(sequence_header.size()));

    ComPtr<IMFMediaType> audio_out;
    if (include_audio) {
        if (SUCCEEDED(hr)) hr = MFCreateMediaType(&audio_out);
        if (SUCCEEDED(hr)) hr = audio_out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        if (SUCCEEDED(hr)) hr = audio_out->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioRate);
        if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24'000);
        if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
    }

    ComPtr<IMFByteStream> byte_stream;
    if (SUCCEEDED(hr)) hr = MFCreateFile(MF_ACCESSMODE_READWRITE, MF_OPENMODE_FAIL_IF_EXIST,
        MF_FILEFLAGS_NONE, path.c_str(), &byte_stream);
    ComPtr<IMFMediaSink> media_sink;
    if (SUCCEEDED(hr)) hr = MFCreateFMPEG4MediaSink(byte_stream.Get(), video_type.Get(),
                                                    audio_out.Get(), &media_sink);
    DWORD sink_streams_before = 0;
    if (SUCCEEDED(hr)) hr = media_sink->GetStreamSinkCount(&sink_streams_before);
    ComPtr<IMFSinkWriter> writer;
    if (SUCCEEDED(hr)) hr = MFCreateSinkWriterFromMediaSink(media_sink.Get(), nullptr, &writer);
    DWORD stream_index = 0;
    if (SUCCEEDED(hr) && !use_existing_sink_stream)
        hr = writer->AddStream(video_type.Get(), &stream_index);
    const DWORD audio_stream_index = 1;
    DWORD sink_streams_after = 0;
    if (SUCCEEDED(hr)) hr = media_sink->GetStreamSinkCount(&sink_streams_after);
    std::wcout << L"event=fragmented_stream_mapping mode="
               << (use_existing_sink_stream ? L"existing_sink_stream" : L"add_stream")
               << L" audio=" << (include_audio ? 1 : 0)
               << L" sink_streams_before="
               << sink_streams_before << L" writer_stream_index=" << stream_index
               << L" sink_streams_after=" << sink_streams_after << L"\n";
    // The initial type seeds the fragmented sink; Sink Writer accepts the
    // already-compressed H.264 samples as input and performs no pixel encoding.
    if (SUCCEEDED(hr)) hr = writer->SetInputMediaType(stream_index, video_type.Get(), nullptr);
    ComPtr<IMFMediaType> audio_in;
    if (include_audio && SUCCEEDED(hr)) hr = MFCreateMediaType(&audio_in);
    if (include_audio && SUCCEEDED(hr)) hr = audio_in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    if (include_audio && SUCCEEDED(hr)) hr = audio_in->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    if (include_audio && SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioRate);
    if (include_audio && SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    if (include_audio && SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (include_audio && SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    if (include_audio && SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kAudioRate * 4);
    if (include_audio && SUCCEEDED(hr))
        hr = writer->SetInputMediaType(audio_stream_index, audio_in.Get(), nullptr);
    if (SUCCEEDED(hr)) hr = writer->BeginWriting();
    if (FAILED(hr)) return hr;

    std::vector<MuxEvent> events;
    events.reserve(frames.size() + (include_audio ? kTotalDuration / 100'000 : 0));
    for (const auto& frame : frames)
        events.push_back({frame.output.pts, kTicksPerSecond / kNominalFps, true, frame.output.sample});
    if (include_audio) {
        for (int64_t pts = 0; pts < kTotalDuration; pts += 100'000) {
            ComPtr<IMFSample> audio;
            hr = av_markers ? create_marker_audio_sample(pts, audio)
                            : create_silence_sample(pts, audio);
            if (FAILED(hr)) return hr;
            events.push_back({pts, 100'000, false, std::move(audio)});
        }
    }
    std::stable_sort(events.begin(), events.end(), [](const auto& lhs, const auto& rhs) {
        if (lhs.pts != rhs.pts) return lhs.pts < rhs.pts;
        if (lhs.video != rhs.video) return lhs.video;
        return false;
    });
    uint32_t video_samples_submitted = 0;
    uint32_t audio_samples_submitted = 0;
    for (size_t i = 0; i < events.size(); ++i) {
        const DWORD current_stream = events[i].video ? stream_index : audio_stream_index;
        hr = writer->WriteSample(current_stream, events[i].sample.Get());
        if (FAILED(hr)) {
            std::wcerr << L"Fragmented " << (events[i].video ? L"video" : L"audio")
                       << L" WriteSample failed at event " << i << L": 0x"
                       << std::hex << static_cast<unsigned>(hr) << L"\n";
            writer->Finalize();
            writer.Reset();
            media_sink->Shutdown();
            return hr;
        }
        if (events[i].video) ++video_samples_submitted;
        else ++audio_samples_submitted;
        if (events[i].video && (video_samples_submitted == 1 || (video_samples_submitted % 60) == 0)) {
            QWORD bytes = 0;
            const HRESULT length_hr = byte_stream->GetLength(&bytes);
            LARGE_INTEGER disk_bytes{};
            DWORD disk_error = ERROR_SUCCESS;
            HANDLE disk_view = CreateFileW(path.c_str(), GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (disk_view != INVALID_HANDLE_VALUE) {
                if (!GetFileSizeEx(disk_view, &disk_bytes))
                    disk_error = GetLastError();
                CloseHandle(disk_view);
            } else {
                disk_error = GetLastError();
            }
            std::wcout << L"event=fragmented_pre_finalize_progress video_frames="
                       << video_samples_submitted << L" audio_samples=" << audio_samples_submitted
                       << L" byte_stream_length_hr=0x" << std::hex
                       << static_cast<unsigned>(length_hr) << std::dec
                       << L" byte_stream_length=" << bytes
                       << L" disk_file_size=" << disk_bytes.QuadPart
                       << L" disk_file_error=" << disk_error << L"\n";
        }
        if (checkpoint_after_video_written > 0 &&
            video_samples_submitted >= checkpoint_after_video_written) {
            QWORD bytes = 0;
            (void)byte_stream->GetLength(&bytes);
            std::ofstream status(checkpoint_status, std::ios::binary | std::ios::trunc);
            status << "{\"video_samples_submitted\":" << video_samples_submitted
                   << ",\"audio_samples_submitted\":" << audio_samples_submitted
                   << ",\"byte_stream_length\":" << bytes
                   << ",\"sink_stream_count\":" << sink_streams_after
                   << ",\"finalize_called\":false}\n";
            status.flush();
            if (!status) return E_FAIL;
            HANDLE marker = CreateFileW(checkpoint_marker.c_str(), GENERIC_WRITE, 0,
                nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (marker == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
            const char text[] = "fragmented-sink-active-before-finalize\n";
            DWORD written = 0;
            const BOOL marker_ok = WriteFile(marker, text, sizeof(text) - 1, &written, nullptr);
            FlushFileBuffers(marker);
            CloseHandle(marker);
            if (!marker_ok || written != sizeof(text) - 1) return E_FAIL;
            std::wcout << L"event=fragmented_crash_checkpoint video_frames="
                       << video_samples_submitted << L" audio_samples=" << audio_samples_submitted
                       << L" byte_stream_length=" << bytes << L" finalize_called=0\n";
            Sleep(INFINITE); // The external supervisor terminates this isolated process.
        }
    }
    hr = writer->Finalize();
    writer.Reset();
    const HRESULT shutdown_hr = media_sink->Shutdown();
    media_sink.Reset();
    byte_stream.Reset();
    if (FAILED(hr)) return hr;
    return shutdown_hr;
}

bool parse_refresh_ms(const wchar_t* value, uint32_t& refresh_ms) {
    if (!value || !*value) return false;
    wchar_t* end = nullptr;
    const unsigned long parsed = wcstoul(value, &end, 10);
    if (!end || *end != L'\0' ||
        (parsed != 17 && parsed != 250 && parsed != 500 && parsed != 1000 && parsed != 2000)) {
        return false;
    }
    refresh_ms = static_cast<uint32_t>(parsed);
    return true;
}

std::vector<InputFrame> make_schedule(uint32_t refresh_ms) {
    const int64_t refresh_ticks = static_cast<int64_t>(refresh_ms) * 10'000;
    std::vector<InputFrame> frames;

    auto append_periodic = [&](int64_t begin, int64_t end, uint8_t luma,
                               const char* phase) {
        uint32_t ordinal = 0;
        for (int64_t pts = begin; pts < end; pts += refresh_ticks) {
            frames.push_back({pts, 0, luma, phase, ordinal++});
        }
    };
    auto append_rapid = [&](int64_t begin, int64_t end, const char* phase,
                            uint32_t phase_offset) {
        uint32_t ordinal = 0;
        for (int64_t pts = begin; pts < end; pts += refresh_ticks, ++ordinal) {
            const uint8_t luma = static_cast<uint8_t>(48 + ((ordinal + phase_offset) % 6) * 32);
            frames.push_back({pts, 0, luma, phase, ordinal});
        }
    };

    append_periodic(0, 4 * kTicksPerSecond, 64, "static_a");
    append_rapid(4 * kTicksPerSecond, 5 * kTicksPerSecond, "rapid_a", 0);
    append_periodic(5 * kTicksPerSecond, 8 * kTicksPerSecond, 176, "static_b");
    append_rapid(8 * kTicksPerSecond, 9 * kTicksPerSecond, "rapid_b", 3);
    append_periodic(9 * kTicksPerSecond, kTotalDuration, 112, "static_c");

    // Full-frame flash markers at 2, 4, 6, 8, and 10 seconds, each lasting
    // 100 ms. Audio marker blocks use the same media intervals.
    for (auto& frame : frames) {
        const int64_t marker_index = frame.pts / (2 * kTicksPerSecond);
        const int64_t marker_begin = marker_index * 2 * kTicksPerSecond;
        frame.av_marker = marker_index >= 1 && marker_index <= 5 &&
                          frame.pts >= marker_begin &&
                          frame.pts < marker_begin + 1'000'000;
    }

    std::sort(frames.begin(), frames.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.pts < rhs.pts;
    });
    for (size_t i = 0; i < frames.size(); ++i) {
        const int64_t next_pts = i + 1 < frames.size() ? frames[i + 1].pts : kTotalDuration;
        frames[i].duration = next_pts - frames[i].pts;
    }
    return frames;
}

std::vector<InputFrame> make_sparse_schedule(const std::vector<InputFrame>& source) {
    std::vector<InputFrame> frames;
    frames.reserve(source.size() / 20 + 32);
    int64_t next_heartbeat = 0;
    std::string previous_phase;
    bool previous_marker = false;
    for (const auto& frame : source) {
        const bool phase_change = frame.phase != previous_phase;
        const bool marker_change = frame.av_marker != previous_marker;
        const bool heartbeat = frame.pts >= next_heartbeat;
        if (phase_change || marker_change || heartbeat ||
            frame.phase == "rapid_a" || frame.phase == "rapid_b") {
            frames.push_back(frame);
            while (next_heartbeat <= frame.pts) next_heartbeat += 5'000'000; // 500 ms
        }
        previous_phase = frame.phase;
        previous_marker = frame.av_marker;
    }
    for (size_t i = 0; i < frames.size(); ++i) {
        const int64_t next_pts = i + 1 < frames.size() ? frames[i + 1].pts : kTotalDuration;
        frames[i].duration = next_pts - frames[i].pts;
    }
    return frames;
}

HRESULT create_nv12_texture(ID3D11Device* device, ID3D11DeviceContext* context,
                            const InputFrame& frame, ComPtr<ID3D11Texture2D>& texture) {
    if (!device || !context) return E_POINTER;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = kWidth;
    desc.Height = kHeight;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;

    HRESULT hr = device->CreateTexture2D(&desc, nullptr, &texture);
    if (FAILED(hr)) return hr;

    const size_t y_bytes = static_cast<size_t>(kWidth) * kHeight;
    static thread_local std::vector<uint8_t> pixels(y_bytes + y_bytes / 2, 128);
    std::fill(pixels.begin(), pixels.begin() + static_cast<ptrdiff_t>(y_bytes), frame.luma);
    std::fill(pixels.begin() + static_cast<ptrdiff_t>(y_bytes), pixels.end(), static_cast<uint8_t>(128));
    const bool scrolling = frame.phase == "rapid_a";
    const bool motion = frame.phase == "rapid_b";
    const uint32_t scroll_offset = (frame.ordinal * 7) % kHeight;
    const uint32_t box_x = (frame.ordinal * 19) % kWidth;
    const uint32_t box_y = kHeight / 3 + (frame.ordinal % 11) * 3;
    for (uint32_t y = 0; y < kHeight; ++y) {
        auto* row = pixels.data() + static_cast<size_t>(y) * kWidth;
        const uint32_t content_y = scrolling ? (y + scroll_offset) % kHeight : y;
        const bool text_line = (content_y % 40) >= 8 && (content_y % 40) <= 12;
        if (text_line) {
            for (uint32_t x = 48; x < kWidth - 48; ++x) {
                const bool glyph = ((x / 9 + content_y / 3) % 7) != 0;
                if (glyph && x % 37 < 24) row[x] = 38;
            }
        }
        if (motion && y >= box_y && y < box_y + 96) {
            for (uint32_t x = box_x; x < (std::min)(kWidth, box_x + 192); ++x) {
                row[x] = static_cast<uint8_t>(235 - frame.luma / 2);
            }
        }
    }
    if (frame.av_marker) {
        std::fill(pixels.begin(), pixels.begin() + static_cast<ptrdiff_t>(y_bytes),
                  static_cast<uint8_t>(235));
    }
    context->UpdateSubresource(texture.Get(), 0, nullptr, pixels.data(), kWidth,
                               static_cast<UINT>(pixels.size()));
    return S_OK;
}

HRESULT create_silence_sample(int64_t pts, ComPtr<IMFSample>& sample) {
    constexpr DWORD bytes = kAudioBlockFrames * 2 * sizeof(int16_t);
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = MFCreateMemoryBuffer(bytes, &buffer);
    if (FAILED(hr)) return hr;
    BYTE* data = nullptr;
    hr = buffer->Lock(&data, nullptr, nullptr);
    if (FAILED(hr) || !data) return FAILED(hr) ? hr : E_POINTER;
    ZeroMemory(data, bytes);
    const HRESULT unlock_hr = buffer->Unlock();
    const HRESULT length_hr = SUCCEEDED(unlock_hr) ? buffer->SetCurrentLength(bytes) : unlock_hr;
    if (FAILED(length_hr)) return length_hr;

    hr = MFCreateSample(&sample);
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(pts);
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(100'000); // 10 ms
    return hr;
}

HRESULT create_marker_audio_sample(int64_t pts, ComPtr<IMFSample>& sample, bool float_audio) {
    const DWORD bytes = kAudioBlockFrames * 2 * (float_audio ? sizeof(float) : sizeof(int16_t));
    constexpr int64_t marker_period = 2 * kTicksPerSecond;
    const int64_t marker_index = pts / marker_period;
    const bool tone = marker_index >= 1 && marker_index <= 5 &&
                      pts >= marker_index * marker_period &&
                      pts < marker_index * marker_period + 1'000'000;
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = MFCreateMemoryBuffer(bytes, &buffer);
    if (FAILED(hr)) return hr;
    BYTE* data = nullptr;
    hr = buffer->Lock(&data, nullptr, nullptr);
    if (FAILED(hr) || !data) return FAILED(hr) ? hr : E_POINTER;
    if (float_audio) {
        auto* samples = reinterpret_cast<float*>(data);
        for (uint32_t i = 0; i < kAudioBlockFrames; ++i) {
            const int64_t first_frame = pts * kAudioRate / kTicksPerSecond;
            const double phase = 2.0 * 3.14159265358979323846 * 1000.0 *
                                 static_cast<double>(first_frame + i) / kAudioRate;
            const float value = tone ? static_cast<float>(std::sin(phase) * 0.35) : 0.0f;
            samples[2 * i] = value;
            samples[2 * i + 1] = value;
        }
    } else {
        auto* samples = reinterpret_cast<int16_t*>(data);
        for (uint32_t i = 0; i < kAudioBlockFrames; ++i) {
            const int64_t first_frame = pts * kAudioRate / kTicksPerSecond;
            const double phase = 2.0 * 3.14159265358979323846 * 1000.0 *
                                 static_cast<double>(first_frame + i) / kAudioRate;
            const int16_t value = tone ? static_cast<int16_t>(std::sin(phase) * 12000.0) : 0;
            samples[2 * i] = value;
            samples[2 * i + 1] = value;
        }
    }
    const HRESULT unlock_hr = buffer->Unlock();
    const HRESULT length_hr = SUCCEEDED(unlock_hr) ? buffer->SetCurrentLength(bytes) : unlock_hr;
    if (FAILED(length_hr)) return length_hr;
    hr = MFCreateSample(&sample);
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(pts);
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(100'000);
    return hr;
}

class AsyncFragmentedWriter {
public:
    struct SamplePayload {
        ComPtr<IMFSample> sample;
        std::chrono::steady_clock::time_point enqueued_at{};
    };
    using Writer = sr::AsyncMediaWriter<SamplePayload>;
    using Packet = Writer::Packet;

    AsyncFragmentedWriter(std::wstring path, IMFMediaType* video_type,
                           uint32_t checkpoint_frames, std::wstring checkpoint_marker,
                           std::wstring checkpoint_status, bool float_audio,
                           FragmentPolicy fragment_policy)
        : path_(std::move(path)), checkpoint_marker_(std::move(checkpoint_marker)),
          checkpoint_status_(std::move(checkpoint_status)), checkpoint_frames_(checkpoint_frames),
          video_type_(video_type), float_audio_(float_audio), fragment_policy_(fragment_policy),
          writer_(sr::MediaQueueLimits{96, 8ull * 1024 * 1024, 12'500'000,
                                       8ull * 1024 * 1024}) {}

    ~AsyncFragmentedWriter() {
        if (!joined_) (void)finish();
    }

    bool start() {
        return writer_.start(
            [this](Packet& packet) { return write_packet(packet); },
            [this] { return worker_setup(); },
            [this] { worker_teardown(); });
    }

    bool enqueue_media(int64_t pts, int64_t duration, bool video,
                       ComPtr<IMFSample> sample) {
        if (!sample) return false;
        DWORD payload_bytes = 0, buffer_count = 0;
        if (FAILED(sample->GetTotalLength(&payload_bytes)) || payload_bytes == 0 ||
            FAILED(sample->GetBufferCount(&buffer_count)) || buffer_count == 0) return false;
        uint64_t allocated_bytes = 0;
        for (DWORD i = 0; i < buffer_count; ++i) {
            ComPtr<IMFMediaBuffer> buffer;
            DWORD capacity = 0;
            if (FAILED(sample->GetBufferByIndex(i, &buffer)) || !buffer ||
                FAILED(buffer->GetMaxLength(&capacity))) return false;
            allocated_bytes += capacity;
        }
        if (allocated_bytes == 0) allocated_bytes = payload_bytes;
        Packet packet{};
        packet.stream = video ? sr::MediaStream::Video : sr::MediaStream::Audio;
        packet.payload.sample = std::move(sample);
        packet.payload.enqueued_at = std::chrono::steady_clock::now();
        packet.bytes = payload_bytes;
        packet.allocated_bytes = allocated_bytes;
        packet.pts_100ns = pts;
        packet.duration_100ns = duration;
        const auto stream = packet.stream;
        const auto result = writer_.enqueue(std::move(packet));
        if (result != sr::MediaQueueResult::Accepted) {
            last_enqueue_result_ = result;
            return false;
        }
        if (stream == sr::MediaStream::Video) ++video_enqueued_;
        else ++audio_enqueued_;
        return true;
    }

    bool healthy() const { return !writer_.failed(); }

    bool finish() {
        if (joined_) return final_result_;
        final_result_ = writer_.finish();
        joined_ = true;
        print_summary();
        return final_result_;
    }

private:
    bool worker_setup() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        com_initialized_ = SUCCEEDED(hr);
        if (FAILED(hr)) last_error_ = hr;
        return com_initialized_;
    }

    void worker_teardown() {
        if (initialized_ && !writer_.failed()) {
            const auto begin = std::chrono::steady_clock::now();
            finalize_hr_ = writer_sink_ ? writer_sink_->Finalize() : E_POINTER;
            finalize_ms_ = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - begin).count());
        }
        writer_sink_.Reset();
        if (media_sink_) shutdown_hr_ = media_sink_->Shutdown();
        media_sink_.Reset();
        byte_stream_.Reset();
        if (com_initialized_) CoUninitialize();
        com_initialized_ = false;
    }

    HRESULT initialize_from_first_video(IMFSample* first_video) {
        if (!first_video || !video_type_) return E_POINTER;
        std::vector<BYTE> sequence_header;
        if (!extract_h264_sequence_header(first_video, sequence_header)) return MF_E_INVALIDMEDIATYPE;
        ComPtr<IMFMediaType> video_out;
        HRESULT hr = MFCreateMediaType(&video_out);
        if (SUCCEEDED(hr)) hr = video_type_->CopyAllItems(video_out.Get());
        if (SUCCEEDED(hr)) hr = video_out->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER,
            sequence_header.data(), static_cast<UINT32>(sequence_header.size()));

        ComPtr<IMFMediaType> audio_out;
        if (SUCCEEDED(hr)) hr = MFCreateMediaType(&audio_out);
        if (SUCCEEDED(hr)) hr = audio_out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        if (SUCCEEDED(hr)) hr = audio_out->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioRate);
        if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24'000);
        if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);

        if (SUCCEEDED(hr)) hr = MFCreateFile(MF_ACCESSMODE_READWRITE, MF_OPENMODE_FAIL_IF_EXIST,
            MF_FILEFLAGS_NONE, path_.c_str(), &byte_stream_);
        if (SUCCEEDED(hr)) hr = MFCreateFMPEG4MediaSink(byte_stream_.Get(), video_out.Get(),
                                                        audio_out.Get(), &media_sink_);
        if (SUCCEEDED(hr) && fragment_policy_ != FragmentPolicy::Default) {
            ComPtr<IMFAttributes> attributes;
            const HRESULT query_hr = media_sink_.As(&attributes);
            HRESULT set_hr = query_hr;
            HRESULT readback_hr = query_hr;
            UINT32 sequence_value = 0;
            UINT64 duration_value = 0;
            if (SUCCEEDED(query_hr)) {
                if (fragment_policy_ == FragmentPolicy::OneCodedSequence) {
                    set_hr = attributes->SetUINT32(MF_MPEG4SINK_MAX_CODED_SEQUENCES_PER_FRAGMENT, 1);
                    readback_hr = attributes->GetUINT32(MF_MPEG4SINK_MAX_CODED_SEQUENCES_PER_FRAGMENT,
                                                        &sequence_value);
                } else {
                    constexpr UINT64 kMinFragmentDuration100ns = 2 * kTicksPerSecond;
                    set_hr = attributes->SetUINT64(MF_MPEG4SINK_MIN_FRAGMENT_DURATION,
                                                   kMinFragmentDuration100ns);
                    readback_hr = attributes->GetUINT64(MF_MPEG4SINK_MIN_FRAGMENT_DURATION,
                                                        &duration_value);
                }
            }
            std::wcout << L"event=fragment_policy name="
                       << (fragment_policy_ == FragmentPolicy::OneCodedSequence
                               ? L"max_coded_sequences" : L"minimum_duration")
                       << L" query_hr=0x" << std::hex << static_cast<uint32_t>(query_hr)
                       << L" set_hr=0x" << static_cast<uint32_t>(set_hr)
                       << L" readback_hr=0x" << static_cast<uint32_t>(readback_hr) << std::dec;
            if (fragment_policy_ == FragmentPolicy::OneCodedSequence) {
                std::wcout << L" requested=1 readback=" << sequence_value;
            } else {
                std::wcout << L" requested_100ns=20000000 readback_100ns=" << duration_value;
            }
            std::wcout << L"\n";
            if (FAILED(query_hr) || FAILED(set_hr)) return FAILED(query_hr) ? query_hr : set_hr;
        }
        DWORD stream_count = 0;
        if (SUCCEEDED(hr)) hr = media_sink_->GetStreamSinkCount(&stream_count);
        if (SUCCEEDED(hr) && stream_count < 2) hr = MF_E_INVALIDSTREAMNUMBER;
        if (SUCCEEDED(hr)) hr = MFCreateSinkWriterFromMediaSink(media_sink_.Get(), nullptr, &writer_sink_);
        if (SUCCEEDED(hr)) hr = writer_sink_->SetInputMediaType(0, video_out.Get(), nullptr);

        ComPtr<IMFMediaType> audio_in;
        if (SUCCEEDED(hr)) hr = MFCreateMediaType(&audio_in);
        if (SUCCEEDED(hr)) hr = audio_in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        if (SUCCEEDED(hr)) hr = audio_in->SetGUID(MF_MT_SUBTYPE,
            float_audio_ ? MFAudioFormat_Float : MFAudioFormat_PCM);
        if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioRate);
        if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE,
            float_audio_ ? 32 : 16);
        if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT,
            float_audio_ ? 8 : 4);
        if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
            kAudioRate * (float_audio_ ? 8 : 4));
        if (SUCCEEDED(hr)) hr = writer_sink_->SetInputMediaType(1, audio_in.Get(), nullptr);
        if (SUCCEEDED(hr)) hr = writer_sink_->BeginWriting();
        if (SUCCEEDED(hr)) {
            initialized_ = true;
            std::wcout << L"event=live_fragmented_initialized sequence_header_bytes="
                       << sequence_header.size() << L" sink_streams=" << stream_count << L"\n";
        }
        return hr;
    }

    bool write_packet(Packet& packet) {
        if (!initialized_) {
            if (packet.stream != sr::MediaStream::Video) {
                last_error_ = MF_E_INVALIDREQUEST;
                return false;
            }
            const HRESULT init_hr = initialize_from_first_video(packet.payload.sample.Get());
            if (FAILED(init_hr)) { last_error_ = init_hr; return false; }
        }
        const auto write_start = std::chrono::steady_clock::now();
        const auto residence = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            write_start - packet.payload.enqueued_at).count());
        const DWORD stream = packet.stream == sr::MediaStream::Video ? 0 : 1;
        const HRESULT hr = writer_sink_->WriteSample(stream, packet.payload.sample.Get());
        const auto write_us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - write_start).count());
        write_total_us_ += write_us;
        write_max_us_ = (std::max)(write_max_us_, write_us);
        residence_total_us_ += residence;
        residence_max_us_ = (std::max)(residence_max_us_, residence);
        if (FAILED(hr)) { last_error_ = hr; return false; }
        if (packet.stream == sr::MediaStream::Video) {
            ++video_written_;
            return checkpoint_if_needed();
        }
        ++audio_written_;
        return true;
    }

    bool checkpoint_if_needed() {
        if (checkpoint_frames_ == 0 || video_written_ < checkpoint_frames_) return true;
        const auto snapshot = writer_.snapshot(); // queue counters are synchronized internally
        QWORD bytes = 0;
        if (byte_stream_) (void)byte_stream_->GetLength(&bytes);
        std::ofstream status(checkpoint_status_, std::ios::binary | std::ios::trunc);
        status << "{\"mode\":\"live_incremental\",\"video_samples_written\":"
               << video_written_ << ",\"audio_samples_written\":" << audio_written_
               << ",\"accepted_events\":" << snapshot.samples_accepted
               << ",\"queue_high_packets\":" << snapshot.queue.packet_high_watermark
               << ",\"queue_high_payload_bytes\":" << snapshot.queue.queued_bytes_high_watermark
               << ",\"queue_high_allocated_bytes\":" << snapshot.queue.total_allocated_bytes_high_watermark
               << ",\"queue_high_media_span_100ns\":" << snapshot.queue.stream_span_high_watermark_100ns
               << ",\"byte_stream_length\":" << bytes << ",\"finalize_called\":false}\n";
        status.flush();
        if (!status) { last_error_ = E_FAIL; return false; }
        HANDLE marker = CreateFileW(checkpoint_marker_.c_str(), GENERIC_WRITE, 0, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (marker == INVALID_HANDLE_VALUE) { last_error_ = HRESULT_FROM_WIN32(GetLastError()); return false; }
        const char text[] = "live-fragmented-checkpoint-before-finalize\n";
        DWORD written = 0;
        const BOOL ok = WriteFile(marker, text, static_cast<DWORD>(sizeof(text) - 1), &written, nullptr);
        FlushFileBuffers(marker);
        CloseHandle(marker);
        if (!ok || written != sizeof(text) - 1) { last_error_ = E_FAIL; return false; }
        std::wcout << L"event=live_fragmented_crash_checkpoint video_written="
                   << video_written_ << L" audio_written=" << audio_written_
                   << L" bytes=" << bytes << L" finalize_called=0\n";
        Sleep(INFINITE);
        return false;
    }

    void print_summary() const {
        const auto snapshot = writer_.snapshot();
        std::wcout << L"event=live_fragmented_writer_final initialized=" << (initialized_ ? 1 : 0)
                   << L" video_enqueued=" << video_enqueued_ << L" audio_enqueued=" << audio_enqueued_
                   << L" video_written=" << video_written_ << L" audio_written=" << audio_written_
                   << L" accepted_events=" << snapshot.samples_accepted
                   << L" written_events=" << snapshot.samples_written
                   << L" failed_events=" << snapshot.write_failures
                   << L" rejected_events=" << snapshot.queue.rejected_packets
                   << L" discarded_events=" << snapshot.queue.discarded_packets
                   << L" last_enqueue_result=" << static_cast<unsigned>(last_enqueue_result_)
                   << L" queue_high_packets=" << snapshot.queue.packet_high_watermark
                   << L" queue_high_payload_bytes=" << snapshot.queue.queued_bytes_high_watermark
                   << L" queue_high_allocated_bytes=" << snapshot.queue.total_allocated_bytes_high_watermark
                   << L" queue_high_media_span_100ns=" << snapshot.queue.stream_span_high_watermark_100ns
                   << L" write_total_us=" << write_total_us_ << L" write_max_us=" << write_max_us_
                   << L" residence_total_us=" << residence_total_us_ << L" residence_max_us="
                   << residence_max_us_ << L" finalize_ms=" << finalize_ms_ << L" finalize_hr=0x"
                   << std::hex << static_cast<unsigned>(finalize_hr_) << L" shutdown_hr=0x"
                   << static_cast<unsigned>(shutdown_hr_) << L" last_error=0x"
                   << static_cast<unsigned>(last_error_) << std::dec << L"\n";
    }

    std::wstring path_;
    std::wstring checkpoint_marker_;
    std::wstring checkpoint_status_;
    uint32_t checkpoint_frames_ = 0;
    bool float_audio_ = false;
    FragmentPolicy fragment_policy_ = FragmentPolicy::Default;
    ComPtr<IMFMediaType> video_type_;
    ComPtr<IMFByteStream> byte_stream_;
    ComPtr<IMFMediaSink> media_sink_;
    ComPtr<IMFSinkWriter> writer_sink_;
    Writer writer_;
    bool com_initialized_ = false, initialized_ = false, joined_ = false;
    bool final_result_ = false;
    uint64_t video_enqueued_ = 0, audio_enqueued_ = 0;
    uint64_t video_written_ = 0, audio_written_ = 0;
    uint64_t write_total_us_ = 0, write_max_us_ = 0, finalize_ms_ = 0;
    uint64_t residence_total_us_ = 0, residence_max_us_ = 0;
    HRESULT last_error_ = S_OK, finalize_hr_ = S_OK, shutdown_hr_ = S_OK;
    sr::MediaQueueResult last_enqueue_result_ = sr::MediaQueueResult::Accepted;
};

bool run_live_fragmented_probe(const std::wstring& output_path,
                               const std::vector<InputFrame>& schedule,
                               sr::VideoEncoder& encoder,
                               ID3D11Device* device, ID3D11DeviceContext* context,
                               uint32_t checkpoint_frames,
                               const std::wstring& checkpoint_marker,
                               const std::wstring& checkpoint_status,
                               bool float_audio, int64_t pause_at_pts,
                               uint32_t pause_duration_ms,
                               uint32_t keyframe_interval_ms,
                               FragmentPolicy fragment_policy) {
    ComPtr<IMFMediaType> output_type;
    HRESULT type_hr = encoder.output_media_type_for_probe(&output_type);
    if (FAILED(type_hr) || !output_type) {
        std::wcerr << L"Live fragmented probe could not query negotiated H.264 output type.\n";
        return false;
    }
    AsyncFragmentedWriter writer(output_path, output_type.Get(), checkpoint_frames,
                                  checkpoint_marker, checkpoint_status, float_audio, fragment_policy);
    if (!writer.start()) {
        std::wcerr << L"Live fragmented writer worker failed to start.\n";
        return false;
    }
    std::vector<MuxEvent> reorder;
    reorder.reserve(96);
    size_t reorder_bytes = 0, reorder_video = 0, reorder_audio = 0;
    uint64_t reorder_allocated_bytes = 0, reorder_high_allocated_bytes = 0;
    size_t reorder_high_packets = 0, reorder_high_bytes = 0;
    int64_t reorder_high_span = 0;
    int64_t last_video_output_pts = -1;
    int64_t next_audio_pts = 0;
    uint32_t video_outputs = 0, audio_inputs = 0, input_frames = 0;
    uint64_t texture_time_us = 0, encoder_submit_time_us = 0, capacity_wait_time_us = 0;
    uint64_t keyframe_requests = 0, requested_keyframes_with_api_success = 0;
    uint64_t requested_keyframes_with_idr = 0, observed_idr_count = 0;
    uint64_t cleanpoint_true_count = 0, cleanpoint_missing_count = 0;
    std::vector<int64_t> idr_pts;
    auto fail_probe = [&](const wchar_t* message) {
        std::wcerr << message << L"\n";
        encoder.shutdown();
        (void)writer.finish();
        return false;
    };
    auto queue_reorder = [&](MuxEvent event) {
        DWORD length = 0;
        if (!event.sample || FAILED(event.sample->GetTotalLength(&length))) return false;
        DWORD buffer_count = 0;
        if (FAILED(event.sample->GetBufferCount(&buffer_count)) || buffer_count == 0) return false;
        uint64_t allocated = 0;
        for (DWORD i = 0; i < buffer_count; ++i) {
            ComPtr<IMFMediaBuffer> buffer;
            DWORD capacity = 0;
            if (FAILED(event.sample->GetBufferByIndex(i, &buffer)) || !buffer ||
                FAILED(buffer->GetMaxLength(&capacity))) return false;
            allocated += capacity;
        }
        if (allocated == 0) allocated = length;
        if ((event.video && reorder_video >= 32) || (!event.video && reorder_audio >= 64) ||
            reorder_bytes + length > 8 * 1024 * 1024 ||
            reorder_allocated_bytes + allocated > 8 * 1024 * 1024) return false;
        event.payload_bytes = length;
        event.allocated_bytes = allocated;
        int64_t low = event.pts, high = event.pts;
        for (const auto& queued : reorder) {
            low = (std::min)(low, queued.pts);
            high = (std::max)(high, queued.pts);
        }
        if (high - low > 12'500'000) return false;
        event.enqueued_at = std::chrono::steady_clock::now();
        reorder_bytes += length;
        reorder_allocated_bytes += allocated;
        if (event.video) ++reorder_video; else ++reorder_audio;
        reorder.push_back(std::move(event));
        reorder_high_packets = (std::max)(reorder_high_packets, reorder.size());
        reorder_high_bytes = (std::max)(reorder_high_bytes, reorder_bytes);
        reorder_high_allocated_bytes = (std::max)(reorder_high_allocated_bytes, reorder_allocated_bytes);
        reorder_high_span = (std::max)(reorder_high_span, high - low);
        return true;
    };
    auto flush_reorder = [&](int64_t watermark) {
        std::stable_sort(reorder.begin(), reorder.end(), [](const auto& a, const auto& b) {
            if (a.pts != b.pts) return a.pts < b.pts;
            if (a.video != b.video) return a.video; // Video first at equal PTS.
            return false;
        });
        while (!reorder.empty() && reorder.front().pts <= watermark) {
            auto event = std::move(reorder.front());
            DWORD length = 0;
            if (!event.sample || FAILED(event.sample->GetTotalLength(&length))) return false;
            const bool ok = writer.enqueue_media(event.pts, event.duration, event.video,
                                                 std::move(event.sample));
            if (!ok) return false;
            reorder_bytes -= event.payload_bytes;
            reorder_allocated_bytes -= event.allocated_bytes;
            if (event.video) --reorder_video; else --reorder_audio;
            reorder.erase(reorder.begin());
        }
        return writer.healthy();
    };
    auto queue_audio_through = [&](int64_t inclusive_pts) {
        uint32_t queued_since_flush = 0;
        while (next_audio_pts <= inclusive_pts && next_audio_pts < kTotalDuration) {
            const int64_t audio_pts = next_audio_pts;
            ComPtr<IMFSample> audio;
            const HRESULT hr = create_marker_audio_sample(audio_pts, audio, float_audio);
            if (FAILED(hr) || !queue_reorder({audio_pts, 100'000, false, std::move(audio)})) return false;
            next_audio_pts += 100'000;
            ++audio_inputs;
            if (++queued_since_flush >= 32) {
                if (!flush_reorder(audio_pts)) return false;
                queued_since_flush = 0;
            }
        }
        return true;
    };
    auto accept_output = [&](sr::VideoEncoder::AsyncEncodedOutput output) {
        if (!output.sample || output.pts <= last_video_output_pts) return false;
        const auto access_unit = inspect_h264_access_unit(output.sample.Get());
        UINT32 clean_point = 0;
        const HRESULT clean_point_hr = output.sample->GetUINT32(
            MFSampleExtension_CleanPoint, &clean_point);
        if (SUCCEEDED(clean_point_hr) && clean_point != 0) ++cleanpoint_true_count;
        if (FAILED(clean_point_hr)) ++cleanpoint_missing_count;
        if (access_unit.idr) {
            idr_pts.push_back(output.pts);
            ++observed_idr_count;
            if (output.force_keyframe_requested) ++requested_keyframes_with_idr;
        }
        if (output.force_keyframe_requested && SUCCEEDED(output.force_keyframe_query_hr) &&
            SUCCEEDED(output.force_keyframe_set_hr)) ++requested_keyframes_with_api_success;
        if (output.force_keyframe_requested || access_unit.idr ||
            (SUCCEEDED(clean_point_hr) && clean_point != 0)) {
        std::wcout << L"event=keyframe_observation frame_id=" << output.frame_id
                   << L" pts_100ns=" << output.pts
                   << L" request=" << (output.force_keyframe_requested ? 1 : 0)
                   << L" codecapi_attempts=" << output.force_keyframe_attempts
                   << L" codecapi_query_hr=0x" << std::hex
                   << static_cast<unsigned>(output.force_keyframe_query_hr)
                   << L" codecapi_set_hr=0x" << static_cast<unsigned>(output.force_keyframe_set_hr)
                   << std::dec << L" h264_parsed=" << (access_unit.parsed ? 1 : 0)
                   << L" annex_b=" << (access_unit.annex_b ? 1 : 0)
                   << L" idr_nal=" << (access_unit.idr ? 1 : 0)
                   << L" cleanpoint_hr=0x" << std::hex
                   << static_cast<unsigned>(clean_point_hr) << std::dec
                   << L" cleanpoint=" << (SUCCEEDED(clean_point_hr) ? clean_point : 0)
                   << L" sample_bytes=" << access_unit.bytes << std::endl;
        }
        int64_t output_duration = 0;
        if (FAILED(output.sample->GetSampleDuration(&output_duration)) || output_duration <= 0 ||
            !queue_reorder({output.pts, output_duration, true, std::move(output.sample)})) return false;
        last_video_output_pts = output.pts;
        ++video_outputs;
        return true;
    };
    auto drain_outputs = [&]() {
        sr::VideoEncoder::AsyncEncodedOutput output;
        while (encoder.try_pop_async_output(output)) {
            if (!accept_output(std::move(output))) return false;
        }
        return !encoder.async_worker_failed();
    };

    const auto media_clock_start = std::chrono::steady_clock::now();
    std::chrono::steady_clock::duration paused_wall_time{};
    bool pause_inserted = false;
    int64_t next_keyframe_request_pts = keyframe_interval_ms > 0
        ? static_cast<int64_t>(keyframe_interval_ms) * 10'000 : (std::numeric_limits<int64_t>::max)();
    for (const auto& frame : schedule) {
        if (!pause_inserted && pause_at_pts >= 0 && frame.pts >= pause_at_pts && pause_duration_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(pause_duration_ms));
            paused_wall_time += std::chrono::milliseconds(pause_duration_ms);
            pause_inserted = true;
            std::wcout << L"event=live_probe_pause_resume media_pts_100ns=" << frame.pts
                       << L" paused_ms=" << pause_duration_ms << L" media_clock_preserved=1\n";
        }
        const auto deadline = media_clock_start + std::chrono::nanoseconds(frame.pts * 100) + paused_wall_time;
        std::this_thread::sleep_until(deadline);
        const auto wait_begin = std::chrono::steady_clock::now();
        while (!encoder.input_capacity_available()) {
            if (!drain_outputs() || std::chrono::steady_clock::now() - wait_begin >
                std::chrono::seconds(5)) {
                return fail_probe(L"Live probe timed out waiting for encoder input capacity.");
            }
            Sleep(1);
        }
        capacity_wait_time_us += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - wait_begin).count());
        ComPtr<ID3D11Texture2D> texture;
        const auto texture_begin = std::chrono::steady_clock::now();
        HRESULT hr = create_nv12_texture(device, context, frame, texture);
        texture_time_us += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - texture_begin).count());
        if (FAILED(hr)) return fail_probe(L"Live probe NV12 texture creation failed.");
        auto slot = std::make_shared<sr::TextureSurfaceSlot>();
        auto lease = std::make_shared<sr::TextureSurfaceLease>(slot);
        ComPtr<IMFSample> synchronous_output;
        if (keyframe_interval_ms > 0 && frame.pts >= next_keyframe_request_pts) {
            const uint64_t expected_frame_id = static_cast<uint64_t>(input_frames) + 1;
            ++keyframe_requests;
            std::wcout << L"event=keyframe_request expected_frame_id=" << expected_frame_id
                       << L" requested_pts_100ns=" << frame.pts
                       << L" interval_ms=" << keyframe_interval_ms << std::endl;
            encoder.request_keyframe();
            do {
                next_keyframe_request_pts += static_cast<int64_t>(keyframe_interval_ms) * 10'000;
            } while (next_keyframe_request_pts <= frame.pts);
        }
        const auto submit_begin = std::chrono::steady_clock::now();
        if (!encoder.encode_frame_vfr_probe(texture.Get(), frame.pts, frame.duration,
                                             synchronous_output, std::move(lease))) {
            return fail_probe(L"Live probe hardware encoder rejected a video input.");
        }
        encoder_submit_time_us += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - submit_begin).count());
        ++input_frames;
        if (synchronous_output) {
            sr::VideoEncoder::AsyncEncodedOutput output{};
            output.sample = std::move(synchronous_output);
            output.pts = frame.pts;
            if (!accept_output(std::move(output))) return fail_probe(L"Live probe could not enqueue a synchronous encoder output.");
        }
        if (!drain_outputs()) return fail_probe(L"Live probe encoder output worker failed.");
        if (last_video_output_pts >= 0 && !queue_audio_through(last_video_output_pts))
            return fail_probe(L"Live probe bounded audio/reorder queue limit was reached.");
        if (last_video_output_pts >= 0 && !flush_reorder(last_video_output_pts))
            return fail_probe(L"Live probe writer queue failed or exceeded its bounded capacity.");
    }

    std::vector<sr::VideoEncoder::AsyncEncodedOutput> drained;
    if (!encoder.flush(drained)) return fail_probe(L"Live probe encoder drain failed.");
    for (auto& output : drained) {
        if (!accept_output(std::move(output))) return fail_probe(L"Live probe could not queue a drained output.");
    }
    if (!drain_outputs() || video_outputs != schedule.size())
        return fail_probe(L"Live probe encoder output accounting did not match submitted inputs.");
    if (!queue_audio_through(kTotalDuration - 1))
        return fail_probe(L"Live probe could not generate bounded final audio samples.");
    if (!flush_reorder((std::numeric_limits<int64_t>::max)()))
        return fail_probe(L"Live probe failed to submit the final ordered media tail.");
    encoder.shutdown();
    const auto writer_ok = writer.finish();
    int64_t max_idr_gap_100ns = 0;
    for (size_t i = 1; i < idr_pts.size(); ++i)
        max_idr_gap_100ns = (std::max)(max_idr_gap_100ns, idr_pts[i] - idr_pts[i - 1]);
    std::wcout << L"event=live_fragmented_probe_summary input_frames=" << input_frames
               << L" video_outputs=" << video_outputs << L" pcm_blocks=" << audio_inputs
               << L" reorder_high_packets=" << reorder_high_packets
               << L" reorder_high_payload_bytes=" << reorder_high_bytes
               << L" reorder_high_allocated_bytes=" << reorder_high_allocated_bytes
               << L" reorder_high_span_100ns=" << reorder_high_span
               << L" texture_create_update_total_us=" << texture_time_us
               << L" encoder_submit_total_us=" << encoder_submit_time_us
               << L" encoder_capacity_wait_total_us=" << capacity_wait_time_us
               << L" keyframe_interval_ms=" << keyframe_interval_ms
               << L" keyframe_requests=" << keyframe_requests
               << L" keyframe_api_success=" << requested_keyframes_with_api_success
               << L" requested_keyframes_with_idr=" << requested_keyframes_with_idr
               << L" observed_idr_count=" << observed_idr_count
               << L" max_idr_gap_100ns=" << max_idr_gap_100ns
               << L" cleanpoint_true=" << cleanpoint_true_count
               << L" cleanpoint_missing=" << cleanpoint_missing_count
               << L" writer_success=" << (writer_ok ? 1 : 0) << L"\n";
    return writer_ok;
}

bool collect_async_outputs(sr::VideoEncoder& encoder,
                           std::vector<EncodedFrame>& outputs) {
    sr::VideoEncoder::AsyncEncodedOutput output;
    while (encoder.try_pop_async_output(output)) {
        outputs.push_back({std::move(output)});
    }
    return !encoder.async_worker_failed();
}

std::wstring partial_path_for(const std::wstring& final_path) {
    if (final_path.size() >= 4 && final_path.substr(final_path.size() - 4) == L".mp4") {
        return final_path.substr(0, final_path.size() - 4) + L".partial.mp4";
    }
    return final_path + L".partial.mp4";
}

std::string narrow(const std::wstring& value) {
    if (value.empty()) return {};
    const int count = WideCharToMultiByte(CP_UTF8, 0, value.data(),
        static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (count <= 0) return {};
    std::string result(static_cast<size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
        result.data(), count, nullptr, nullptr);
    return result;
}

struct RuntimeGuard {
    bool com = false;
    bool mf = false;
    ~RuntimeGuard() {
        if (mf) MFShutdown();
        if (com) CoUninitialize();
    }
};
}

int wmain(int argc, wchar_t** argv) {
    uint32_t checkpoint_after_video_written = 0;
    std::wstring checkpoint_marker;
    std::wstring checkpoint_status;
    bool fragmented_video_only = false;
    bool fragmented_with_audio = false;
    bool fragmented_av_markers = false;
    bool fragmented_live = false;
    bool fragmented_live_sparse = false;
    bool fragmented_live_float_audio = false;
    uint32_t keyframe_interval_ms = 0;
    FragmentPolicy fragment_policy = FragmentPolicy::Default;
    int64_t pause_at_pts = -1;
    uint32_t pause_duration_ms = 0;
    bool use_existing_sink_stream = false;
    if (argc < 4 || wcscmp(argv[1], L"--refresh-ms") != 0) {
        std::wcerr << L"Usage: vfr_feasibility_probe.exe --refresh-ms 17|250|500|1000|2000 <output.mp4> "
                      L"[--checkpoint-after-video-written N --checkpoint-marker PATH --checkpoint-status PATH] "
                      L"[--fragmented-video-only] [--fragmented-existing-track] "
                      L"[--fragmented-with-audio] [--fragmented-av-markers] [--fragmented-live] "
                      L"[--fragmented-live-sparse] [--fragmented-live-float32] "
                      L"[--keyframe-interval-ms 1000|2000] "
                      L"[--fragment-policy default|one-sequence|min-duration-2s] "
                      L"[--pause-at-ms N --pause-duration-ms N]\n";
        return 2;
    }
    for (int arg = 4; arg < argc;) {
        if (wcscmp(argv[arg], L"--checkpoint-after-video-written") == 0 && arg + 1 < argc) {
            wchar_t* end = nullptr;
            const auto parsed = wcstoul(argv[arg + 1], &end, 10);
            if (!end || *end || parsed == 0 || parsed > 100000) return 2;
            checkpoint_after_video_written = static_cast<uint32_t>(parsed);
            arg += 2;
        } else if (wcscmp(argv[arg], L"--checkpoint-marker") == 0 && arg + 1 < argc) {
            checkpoint_marker = argv[arg + 1];
            arg += 2;
        } else if (wcscmp(argv[arg], L"--checkpoint-status") == 0 && arg + 1 < argc) {
            checkpoint_status = argv[arg + 1];
            arg += 2;
        } else if (wcscmp(argv[arg], L"--fragmented-video-only") == 0) {
            fragmented_video_only = true;
            ++arg;
        } else if (wcscmp(argv[arg], L"--fragmented-existing-track") == 0) {
            use_existing_sink_stream = true;
            ++arg;
        } else if (wcscmp(argv[arg], L"--fragmented-with-audio") == 0) {
            fragmented_video_only = true;
            fragmented_with_audio = true;
        } else if (wcscmp(argv[arg], L"--fragmented-av-markers") == 0) {
            fragmented_video_only = true;
            fragmented_with_audio = true;
            fragmented_av_markers = true;
            use_existing_sink_stream = true;
            ++arg;
        } else if (wcscmp(argv[arg], L"--fragmented-live") == 0) {
            fragmented_live = true;
            fragmented_video_only = true;
            fragmented_with_audio = true;
            fragmented_av_markers = true;
            use_existing_sink_stream = true;
            ++arg;
        } else if (wcscmp(argv[arg], L"--fragmented-live-sparse") == 0) {
            fragmented_live = true;
            fragmented_live_sparse = true;
            fragmented_video_only = true;
            fragmented_with_audio = true;
            fragmented_av_markers = true;
            use_existing_sink_stream = true;
            ++arg;
        } else if (wcscmp(argv[arg], L"--fragmented-live-float32") == 0) {
            fragmented_live = true;
            fragmented_live_float_audio = true;
            fragmented_video_only = true;
            fragmented_with_audio = true;
            fragmented_av_markers = true;
            use_existing_sink_stream = true;
            ++arg;
        } else if (wcscmp(argv[arg], L"--keyframe-interval-ms") == 0 && arg + 1 < argc) {
            wchar_t* end = nullptr;
            const auto parsed = wcstoul(argv[arg + 1], &end, 10);
            if (!end || *end || (parsed != 1000 && parsed != 2000)) return 2;
            keyframe_interval_ms = static_cast<uint32_t>(parsed);
            arg += 2;
        } else if (wcscmp(argv[arg], L"--fragment-policy") == 0 && arg + 1 < argc) {
            if (wcscmp(argv[arg + 1], L"default") == 0) {
                fragment_policy = FragmentPolicy::Default;
            } else if (wcscmp(argv[arg + 1], L"one-sequence") == 0) {
                fragment_policy = FragmentPolicy::OneCodedSequence;
            } else if (wcscmp(argv[arg + 1], L"min-duration-2s") == 0) {
                fragment_policy = FragmentPolicy::MinimumDuration2s;
            } else {
                return 2;
            }
            arg += 2;
        } else if ((wcscmp(argv[arg], L"--pause-at-ms") == 0 ||
                    wcscmp(argv[arg], L"--pause-duration-ms") == 0) && arg + 1 < argc) {
            const bool is_at = wcscmp(argv[arg], L"--pause-at-ms") == 0;
            wchar_t* end = nullptr;
            const auto parsed = wcstoul(argv[arg + 1], &end, 10);
            if (!end || *end || parsed > 1'000'000) return 2;
            if (is_at) pause_at_pts = static_cast<int64_t>(parsed) * 10'000;
            else pause_duration_ms = static_cast<uint32_t>(parsed);
            arg += 2;
        } else return 2;
    }
    const bool has_checkpoint = checkpoint_after_video_written != 0;
    if (has_checkpoint != (!checkpoint_marker.empty() && !checkpoint_status.empty())) return 2;
    if (use_existing_sink_stream && !fragmented_video_only) return 2;
    if ((keyframe_interval_ms > 0 || fragment_policy != FragmentPolicy::Default) &&
        (!fragmented_live || !fragmented_live_sparse)) return 2;
    uint32_t refresh_ms = 0;
    if (!parse_refresh_ms(argv[2], refresh_ms)) {
        std::wcerr << L"Refresh interval must be 17, 250, 500, 1000, or 2000 ms.\n";
        return 2;
    }
    const std::wstring output_path = argv[3];
    std::error_code fs_error;
    const auto parent = std::filesystem::path(output_path).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, fs_error);
    if (fs_error) {
        std::wcerr << L"Could not create output directory (error=" << fs_error.value() << L").\n";
        return 3;
    }

    RuntimeGuard runtime;
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        std::wcerr << L"CoInitializeEx failed: 0x" << std::hex << hr << L"\n";
        return 3;
    }
    runtime.com = true;
    hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) {
        std::wcerr << L"MFStartup failed: 0x" << std::hex << hr << L"\n";
        return 3;
    }
    runtime.mf = true;

    sr::ProbeResult hardware{};
    if (!sr::EncoderProbe::run(hardware)) {
        std::wcerr << L"EncoderProbe could not create a D3D11 device.\n";
        return 4;
    }
    sr::EncoderProfile profile{};
    profile.width = kWidth;
    profile.height = kHeight;
    profile.fps = kNominalFps;
    profile.bitrate_bps = kBitrate;
    profile.gop_seconds = 1;

    sr::VideoEncoder encoder;
    const auto encoder_init_begin = std::chrono::steady_clock::now();
    if (!encoder.initialize(profile, hardware.dxgi_device_manager.Get(),
                            hardware.d3d_device.Get(), hardware.d3d_context.Get())) {
        std::wcerr << L"VideoEncoder initialization failed.\n";
        return 5;
    }
    const auto encoder_init_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - encoder_init_begin).count();
    if (encoder.mode() != sr::EncoderMode::HardwareMFT) {
        std::wcerr << L"Hardware MFT unavailable; software fallback is rejected for this feasibility test.\n";
        return 6;
    }

    auto schedule = make_schedule(refresh_ms);
    if (fragmented_live && fragmented_live_sparse) schedule = make_sparse_schedule(schedule);
    if (pause_duration_ms > 0 && pause_at_pts < 0) return 2;
    if (fragmented_live) {
        std::wcout << L"event=live_probe_configuration mode="
                   << (fragmented_live_sparse ? L"sparse" : L"dense")
                   << L" audio_format=" << (fragmented_live_float_audio ? L"float32" : L"int16")
                   << L" input_frames=" << schedule.size() << L" pause_at_pts_100ns="
                   << pause_at_pts << L" pause_duration_ms=" << pause_duration_ms
                   << L" keyframe_interval_ms=" << keyframe_interval_ms
                   << L" fragment_policy=" << static_cast<unsigned>(fragment_policy) << L"\n";
        const bool ok = run_live_fragmented_probe(output_path, schedule, encoder,
            hardware.d3d_device.Get(), hardware.d3d_context.Get(),
            checkpoint_after_video_written, checkpoint_marker, checkpoint_status,
            fragmented_live_float_audio, pause_at_pts, pause_duration_ms,
            keyframe_interval_ms, fragment_policy);
        if (!ok) {
            std::wcerr << L"Live incremental fragmented MP4 probe failed.\n";
            return 18;
        }
        return 0;
    }
    std::vector<EncodedFrame> encoded;
    encoded.reserve(schedule.size());
    uint64_t texture_create_update_us = 0;
    uint64_t input_submit_call_us = 0;
    uint64_t capacity_wait_us = 0;
    for (const auto& frame : schedule) {
        const auto wait_started = GetTickCount64();
        const auto capacity_wait_begin = std::chrono::steady_clock::now();
        while (!encoder.input_capacity_available()) {
            if (!collect_async_outputs(encoder, encoded) || GetTickCount64() - wait_started > 5'000) {
                std::wcerr << L"Timed out waiting for hardware encoder input capacity.\n";
                encoder.shutdown();
                return 7;
            }
            Sleep(1);
        }
        capacity_wait_us += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - capacity_wait_begin).count());

        ComPtr<ID3D11Texture2D> texture;
        const auto texture_begin = std::chrono::steady_clock::now();
        hr = create_nv12_texture(hardware.d3d_device.Get(), hardware.d3d_context.Get(),
                                 frame, texture);
        texture_create_update_us += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - texture_begin).count());
        if (FAILED(hr)) {
            std::wcerr << L"NV12 texture creation/update failed: 0x" << std::hex << hr << L"\n";
            encoder.shutdown();
            return 8;
        }
        auto slot = std::make_shared<sr::TextureSurfaceSlot>();
        auto lease = std::make_shared<sr::TextureSurfaceLease>(slot);
        ComPtr<IMFSample> synchronous_output;
        const auto submit_begin = std::chrono::steady_clock::now();
        if (!encoder.encode_frame_vfr_probe(texture.Get(), frame.pts, frame.duration,
                                             synchronous_output, std::move(lease))) {
            std::wcerr << L"Hardware MFT rejected frame at PTS " << frame.pts << L".\n";
            encoder.shutdown();
            return 9;
        }
        input_submit_call_us += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - submit_begin).count());
        if (synchronous_output) {
            sr::VideoEncoder::AsyncEncodedOutput output{};
            output.sample = std::move(synchronous_output);
            output.pts = frame.pts;
            encoded.push_back({std::move(output)});
        }
        if (!collect_async_outputs(encoder, encoded)) {
            std::wcerr << L"Hardware MFT worker failed during input.\n";
            encoder.shutdown();
            return 10;
        }
    }

    std::vector<sr::VideoEncoder::AsyncEncodedOutput> drained;
    const auto drain_begin = std::chrono::steady_clock::now();
    if (!encoder.flush(drained)) {
        std::wcerr << L"Hardware MFT drain failed.\n";
        encoder.shutdown();
        return 11;
    }
    const auto encoder_drain_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - drain_begin).count();
    for (auto& output : drained) encoded.push_back({std::move(output)});
    if (!collect_async_outputs(encoder, encoded)) {
        std::wcerr << L"Hardware MFT worker failed after drain.\n";
        encoder.shutdown();
        return 12;
    }

    const std::wstring mft_name = encoder.active_mft_name_for_probe();
    const std::wstring mft_clsid = encoder.active_mft_clsid_for_probe();
    ComPtr<IMFMediaType> negotiated_output_type;
    const HRESULT output_type_hr = encoder.output_media_type_for_probe(&negotiated_output_type);
    UINT32 sequence_header_bytes = 0;
    HRESULT sequence_header_hr = output_type_hr;
    std::vector<BYTE> sequence_header;
    if (SUCCEEDED(output_type_hr) && negotiated_output_type) {
        sequence_header_hr = negotiated_output_type->GetBlobSize(
            MF_MT_MPEG_SEQUENCE_HEADER, &sequence_header_bytes);
        if (SUCCEEDED(sequence_header_hr) && sequence_header_bytes > 0) {
            sequence_header.resize(sequence_header_bytes);
            sequence_header_hr = negotiated_output_type->GetBlob(
                MF_MT_MPEG_SEQUENCE_HEADER, sequence_header.data(), sequence_header_bytes,
                nullptr);
        }
    }
    std::wcout << L"event=encoded_h264_metadata output_type_hr=0x" << std::hex
               << static_cast<unsigned>(output_type_hr) << L" sequence_header_hr=0x"
               << static_cast<unsigned>(sequence_header_hr) << std::dec
               << L" sequence_header_bytes=" << sequence_header.size() << L" sample_count="
               << encoded.size() << L"\n";
    if (!sequence_header.empty()) {
        std::wcout << L"event=h264_sequence_header_hex=";
        const size_t count = std::min<size_t>(sequence_header.size(), 256);
        for (size_t i = 0; i < count; ++i) {
            std::wcout << std::hex << std::setw(2) << std::setfill(L'0')
                       << static_cast<unsigned>(sequence_header[i]);
        }
        std::wcout << std::dec << L"\n";
    }
    if (!encoded.empty() && encoded.front().output.sample) {
        ComPtr<IMFMediaBuffer> sample_buffer;
        HRESULT sample_hr = encoded.front().output.sample->ConvertToContiguousBuffer(&sample_buffer);
        BYTE* sample_data = nullptr;
        DWORD max_length = 0, current_length = 0;
        if (SUCCEEDED(sample_hr)) sample_hr = sample_buffer->Lock(&sample_data, &max_length, &current_length);
        if (SUCCEEDED(sample_hr)) {
            std::wcout << L"event=first_encoded_sample_bytes size=" << current_length << L" prefix_hex=";
            const size_t count = std::min<size_t>(current_length, 64);
            for (size_t i = 0; i < count; ++i) {
                std::wcout << std::hex << std::setw(2) << std::setfill(L'0')
                           << static_cast<unsigned>(sample_data[i]);
            }
            std::wcout << std::dec << L"\n";
            sample_buffer->Unlock();
        } else {
            std::wcout << L"event=first_encoded_sample_read_failed hr=0x" << std::hex
                       << static_cast<unsigned>(sample_hr) << std::dec << L"\n";
        }
    }
    const auto encoder_stats = encoder.diagnostics_snapshot();
    encoder.shutdown();
    if (encoded.size() != schedule.size()) {
        std::wcerr << L"Encoded sample count mismatch: submitted=" << schedule.size()
                   << L" output=" << encoded.size() << L"\n";
        return 13;
    }

    std::sort(encoded.begin(), encoded.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.output.pts < rhs.output.pts;
    });
    if (fragmented_video_only) {
        std::vector<BYTE> fragmented_sequence_header = sequence_header;
        if (fragmented_sequence_header.empty() &&
            !extract_h264_sequence_header(encoded.front().output.sample.Get(),
                                          fragmented_sequence_header)) {
            std::wcerr << L"First encoded H.264 sample did not contain both Annex-B SPS and PPS.\n";
            return 16;
        }
        std::wcout << L"event=fragmented_sequence_header_source="
                   << (sequence_header.empty() ? L"first_encoded_sample_annex_b" : L"encoder_media_type")
                   << L" bytes=" << fragmented_sequence_header.size() << L"\n";
        const HRESULT fragment_hr = write_fragmented_media(
            output_path, negotiated_output_type.Get(), fragmented_sequence_header, encoded,
            use_existing_sink_stream, fragmented_with_audio, fragmented_av_markers,
            checkpoint_after_video_written,
            checkpoint_marker, checkpoint_status);
        if (FAILED(fragment_hr)) {
            std::wcerr << L"Fragmented media sink failed: 0x" << std::hex
                       << static_cast<unsigned>(fragment_hr) << L"\n";
            return 17;
        }
        std::wcout << L"Fragmented output finalized: " << output_path << L"\n";
        return 0;
    }
    std::vector<MuxEvent> events;
    events.reserve(encoded.size() + (kTotalDuration / 100'000));
    for (auto& frame : encoded) {
        events.push_back({frame.output.pts, kTicksPerSecond / kNominalFps, true, frame.output.sample});
    }
    for (int64_t pts = 0; pts < kTotalDuration; pts += 100'000) {
        ComPtr<IMFSample> audio;
        hr = create_silence_sample(pts, audio);
        if (FAILED(hr)) {
            std::wcerr << L"Could not create PCM continuity sample: 0x" << std::hex << hr << L"\n";
            return 14;
        }
        events.push_back({pts, 100'000, false, std::move(audio)});
    }
    std::stable_sort(events.begin(), events.end(), [](const auto& lhs, const auto& rhs) {
        if (lhs.pts != rhs.pts) return lhs.pts < rhs.pts;
        if (lhs.video != rhs.video) return lhs.video;
        return false; // Video first for an equal-time initial boundary.
    });

    sr::MuxConfig mux_config{};
    mux_config.video_width = kWidth;
    mux_config.video_height = kHeight;
    mux_config.video_fps_num = kNominalFps;
    mux_config.video_fps_den = 1;
    mux_config.video_bitrate = kBitrate;
    mux_config.audio_sample_rate = kAudioRate;
    mux_config.audio_channels = 2;
    mux_config.audio_bits_per_sample = 16;
    mux_config.audio_is_float = false;

    sr::MuxWriter muxer;
    if (!muxer.initialize(partial_path_for(output_path), output_path, mux_config)) {
        std::wcerr << L"MuxWriter initialization failed.\n";
        return 15;
    }
    bool enqueue_ok = true;
    uint64_t video_samples_enqueued = 0;
    for (const auto& event : events) {
        const ULONGLONG queue_wait_started = GetTickCount64();
        for (;;) {
            const auto queue = muxer.snapshot().queue;
            if (queue.max_stream_span_100ns < 4 * kTicksPerSecond &&
                queue.packet_count < 900 && queue.queued_allocated_bytes < 24ull * 1024 * 1024) {
                break;
            }
            if (!muxer.healthy() || GetTickCount64() - queue_wait_started > 15'000) {
                enqueue_ok = false;
                break;
            }
            Sleep(1);
        }
        if (!enqueue_ok) break;
        enqueue_ok = event.video ? muxer.write_video(event.sample.Get())
                                 : muxer.write_audio(event.sample.Get());
        if (!enqueue_ok) break;
        if (event.video) ++video_samples_enqueued;
        if (has_checkpoint) {
            const auto snapshot = muxer.snapshot();
            if (snapshot.video_samples_written >= checkpoint_after_video_written) {
                std::ofstream status(checkpoint_status, std::ios::binary | std::ios::trunc);
                status << "{\"video_enqueued\":" << video_samples_enqueued
                       << ",\"video_written\":" << snapshot.video_samples_written
                       << ",\"audio_enqueued\":" << snapshot.audio_samples_enqueued
                       << ",\"audio_written\":" << snapshot.audio_samples_written
                       << ",\"writer_failures\":" << snapshot.write_failures
                       << ",\"bytes_written\":" << snapshot.bytes_written << "}\n";
                status.flush();
                if (!status) {
                    std::wcerr << L"Could not persist production-writer checkpoint status.\n";
                    enqueue_ok = false;
                    break;
                }
                HANDLE marker = CreateFileW(checkpoint_marker.c_str(), GENERIC_WRITE, 0,
                    nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (marker == INVALID_HANDLE_VALUE) {
                    std::wcerr << L"Could not create production-writer checkpoint marker.\n";
                    enqueue_ok = false;
                    break;
                }
                const char text[] = "mux-writer-active\n";
                DWORD written = 0;
                const BOOL marker_ok = WriteFile(marker, text, sizeof(text) - 1, &written, nullptr);
                FlushFileBuffers(marker);
                CloseHandle(marker);
                if (!marker_ok || written != sizeof(text) - 1) {
                    enqueue_ok = false;
                    break;
                }
                Sleep(INFINITE); // Supervisor terminates this isolated process, never its COM worker.
            }
        }
    }
    const bool finalized = muxer.finalize();
    const auto writer_stats = muxer.snapshot();
    if (!enqueue_ok || !finalized || writer_stats.failed ||
        writer_stats.video_samples_written != schedule.size()) {
        std::wcerr << L"Mux/finalize failed: enqueue=" << enqueue_ok
                   << L" finalized=" << finalized
                   << L" video_written=" << writer_stats.video_samples_written
                   << L" expected=" << schedule.size() << L"\n";
        return 16;
    }

    const std::filesystem::path csv_path(output_path + L".samples.csv");
    std::ofstream csv(csv_path, std::ios::binary | std::ios::trunc);
    if (!csv) {
        std::wcerr << L"Could not write per-sample report.\n";
        return 17;
    }
    csv << "frame_id,input_pts_100ns,input_duration_100ns,phase,luma,"
           "mft_pts_hr,mft_pts_100ns,mft_duration_hr,mft_duration_100ns,"
           "mux_pts_100ns,mux_duration_100ns\n";
    for (const auto& input : schedule) {
        const auto output_it = std::find_if(encoded.begin(), encoded.end(), [&](const auto& candidate) {
            return candidate.output.pts == input.pts;
        });
        if (output_it == encoded.end()) continue;
        LONGLONG mux_pts = -1;
        LONGLONG mux_duration = -1;
        output_it->output.sample->GetSampleTime(&mux_pts);
        output_it->output.sample->GetSampleDuration(&mux_duration);
#ifdef SR_LOCAL_VFR_PROBE
        csv << output_it->output.frame_id << ',' << input.pts << ',' << input.duration << ','
            << input.phase << ',' << static_cast<unsigned>(input.luma) << ','
            << "0x" << std::hex << static_cast<uint32_t>(output_it->output.mft_pts_hr)
            << std::dec << ',' << output_it->output.mft_pts_before_normalization << ','
            << "0x" << std::hex << static_cast<uint32_t>(output_it->output.mft_duration_hr)
            << std::dec << ',' << output_it->output.mft_duration_before_normalization << ','
            << mux_pts << ',' << mux_duration << '\n';
#else
        csv << output_it->output.frame_id << ',' << input.pts << ',' << input.duration << ','
            << input.phase << ',' << static_cast<unsigned>(input.luma)
            << ",0x80004005,-1,0x80004005,-1," << mux_pts << ',' << mux_duration << '\n';
#endif
    }
    csv.close();

    const auto file_size = std::filesystem::file_size(output_path, fs_error);
    char* codec_experiment = nullptr;
    size_t codec_experiment_length = 0;
    _dupenv_s(&codec_experiment, &codec_experiment_length, "SR_CODEC_EXPERIMENT");
    std::ofstream json(output_path + L".probe.json", std::ios::binary | std::ios::trunc);
    json << "{\n"
         << "  \"build_commit\": \"" << narrow(SR_BUILD_COMMIT) << "\",\n"
         << "  \"build_tree_state\": \"" << narrow(SR_BUILD_TREE_STATE) << "\",\n"
         << "  \"configuration\": \"" << narrow(SR_BUILD_CONFIGURATION) << "\",\n"
         << "  \"codec_experiment\": \"" << (codec_experiment ? codec_experiment : "baseline") << "\",\n"
         << "  \"profile\": \"1280x720@60,5000000\",\n"
         << "  \"d3d_adapter\": \"" << narrow(hardware.adapter_name) << "\",\n"
         << "  \"refresh_ms\": " << refresh_ms << ",\n"
         << "  \"duration_100ns\": " << kTotalDuration << ",\n"
         << "  \"mft_name\": \"" << narrow(mft_name) << "\",\n"
         << "  \"mft_clsid\": \"" << narrow(mft_clsid) << "\",\n"
         << "  \"hardware_encoder_mode\": true,\n"
         << "  \"input_frames\": " << schedule.size() << ",\n"
         << "  \"encoded_frames\": " << encoded.size() << ",\n"
         << "  \"audio_pcm_blocks\": " << (kTotalDuration / 100'000) << ",\n"
         << "  \"writer_video_samples\": " << writer_stats.video_samples_written << ",\n"
         << "  \"writer_audio_samples\": " << writer_stats.audio_samples_written << ",\n"
         << "  \"writer_losses\": " << writer_stats.write_failures << ",\n"
         << "  \"encoder_accepted_inputs\": " << encoder_stats.input_samples_accepted << ",\n"
         << "  \"encoder_outputs\": " << encoder_stats.output_samples_produced << ",\n"
         << "  \"encoder_pending_inputs_peak\": " << encoder_stats.pending_inputs_high_watermark << ",\n"
         << "  \"encoder_queue_residence_p95_us\": " << encoder_stats.async_input_queue_residence_us.p95_upper_us << ",\n"
         << "  \"encoder_process_input_p95_us\": " << encoder_stats.async_process_input_us.p95_upper_us << ",\n"
         << "  \"encoder_process_output_p95_us\": " << encoder_stats.async_process_output_us.p95_upper_us << ",\n"
         << "  \"encoder_accept_to_output_p95_us\": " << encoder_stats.async_accept_to_output_us.p95_upper_us << ",\n"
         << "  \"encoder_init_us\": " << encoder_init_us << ",\n"
         << "  \"encoder_input_submit_call_total_us\": " << input_submit_call_us << ",\n"
         << "  \"input_texture_create_update_total_us\": " << texture_create_update_us << ",\n"
         << "  \"encoder_capacity_wait_total_us\": " << capacity_wait_us << ",\n"
         << "  \"encoder_drain_us\": " << encoder_drain_us << ",\n"
         << "  \"output_bytes\": " << (fs_error ? 0 : file_size) << "\n"
         << "}\n";
    std::free(codec_experiment);
    if (!json) {
        std::wcerr << L"Could not write JSON summary.\n";
        return 18;
    }

    std::wcout << L"VFR hardware probe completed: MFT=" << mft_name
               << L" CLSID=" << mft_clsid << L" refresh_ms=" << refresh_ms
               << L" frames=" << encoded.size() << L" audio_blocks="
               << (kTotalDuration / 100'000) << L" output=" << output_path << L"\n";
    return 0;
}
