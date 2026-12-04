#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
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
};

struct EncodedFrame {
    sr::VideoEncoder::AsyncEncodedOutput output;
};

struct MuxEvent {
    int64_t pts = 0;
    bool video = false;
    ComPtr<IMFSample> sample;
};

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

    std::sort(frames.begin(), frames.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.pts < rhs.pts;
    });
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
    if (argc < 4 || wcscmp(argv[1], L"--refresh-ms") != 0) {
        std::wcerr << L"Usage: vfr_feasibility_probe.exe --refresh-ms 17|250|500|1000|2000 <output.mp4> "
                      L"[--checkpoint-after-video-written N --checkpoint-marker PATH --checkpoint-status PATH]\n";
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
        } else return 2;
    }
    const bool has_checkpoint = checkpoint_after_video_written != 0;
    if (has_checkpoint != (!checkpoint_marker.empty() && !checkpoint_status.empty())) return 2;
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

    const auto schedule = make_schedule(refresh_ms);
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
    std::vector<MuxEvent> events;
    events.reserve(encoded.size() + (kTotalDuration / 100'000));
    for (auto& frame : encoded) {
        events.push_back({frame.output.pts, true, frame.output.sample});
    }
    for (int64_t pts = 0; pts < kTotalDuration; pts += 100'000) {
        ComPtr<IMFSample> audio;
        hr = create_silence_sample(pts, audio);
        if (FAILED(hr)) {
            std::wcerr << L"Could not create PCM continuity sample: 0x" << std::hex << hr << L"\n";
            return 14;
        }
        events.push_back({pts, false, std::move(audio)});
    }
    std::stable_sort(events.begin(), events.end(), [](const auto& lhs, const auto& rhs) {
        if (lhs.pts != rhs.pts) return lhs.pts < rhs.pts;
        return lhs.video; // Video first for an equal-time initial boundary.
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
