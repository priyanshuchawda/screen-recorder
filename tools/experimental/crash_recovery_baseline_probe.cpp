#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <codecapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

using Microsoft::WRL::ComPtr;

namespace {
constexpr uint32_t kWidth = 1280;
constexpr uint32_t kHeight = 720;
constexpr uint32_t kFps = 60;
constexpr uint32_t kVideoBitrate = 5'000'000;
constexpr uint32_t kAudioRate = 48'000;
constexpr uint32_t kAudioFrames = 480;
constexpr int64_t kVideoDuration = 166'667; // 60 FPS in 100 ns units
constexpr int64_t kAudioDuration = 100'000; // 10 ms
constexpr int64_t kTicksPerSecond = 10'000'000;

struct Options {
    std::wstring output;
    std::wstring marker;
    std::wstring status;
    std::wstring stage;
    std::wstring container = L"conventional";
    uint32_t frames = 300;
};

struct Counts {
    uint32_t video_submitted = 0;
    uint32_t audio_submitted = 0;
    int64_t last_video_pts = -1;
    int64_t last_audio_pts = -1;
};

struct RuntimeGuard {
    bool com = false;
    bool mf = false;
    ~RuntimeGuard() {
        if (mf) MFShutdown();
        if (com) CoUninitialize();
    }
};

bool parse_u32(const wchar_t* text, uint32_t& value) {
    if (!text || !*text) return false;
    wchar_t* end = nullptr;
    const unsigned long parsed = wcstoul(text, &end, 10);
    if (!end || *end != L'\0' || parsed == 0 || parsed > 100'000) return false;
    value = static_cast<uint32_t>(parsed);
    return true;
}

bool parse_options(int argc, wchar_t** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::wstring key = argv[i];
        if (key == L"--output" && i + 1 < argc) options.output = argv[++i];
        else if (key == L"--marker" && i + 1 < argc) options.marker = argv[++i];
        else if (key == L"--status" && i + 1 < argc) options.status = argv[++i];
        else if (key == L"--stage" && i + 1 < argc) options.stage = argv[++i];
        else if (key == L"--container" && i + 1 < argc) options.container = argv[++i];
        else if (key == L"--frames" && i + 1 < argc) {
            if (!parse_u32(argv[++i], options.frames)) return false;
        } else return false;
    }

    const bool valid_stage = options.stage == L"none" ||
        options.stage == L"before-first" || options.stage == L"after-initial" ||
        options.stage == L"steady-state" || options.stage == L"finalize";
    return !options.output.empty() && !options.stage.empty() && valid_stage &&
        (options.container == L"conventional" || options.container == L"fragmented") &&
        (options.stage == L"none" || (!options.marker.empty() && !options.status.empty()));
}

HRESULT make_video_sample(uint32_t frame_index, int64_t pts,
                          ComPtr<IMFSample>& sample) {
    const DWORD buffer_bytes = kWidth * kHeight * 4;
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = MFCreateMemoryBuffer(buffer_bytes, &buffer);
    if (FAILED(hr)) return hr;

    BYTE* bytes = nullptr;
    hr = buffer->Lock(&bytes, nullptr, nullptr);
    if (FAILED(hr) || !bytes) return FAILED(hr) ? hr : E_POINTER;

    for (uint32_t y = 0; y < kHeight; ++y) {
        BYTE* row = bytes + static_cast<size_t>(y) * kWidth * 4;
        for (uint32_t x = 0; x < kWidth; ++x) {
            const bool moving_box = x >= (frame_index * 13u) % (kWidth - 160u) &&
                x < (frame_index * 13u) % (kWidth - 160u) + 160u &&
                y >= 120 && y < 280;
            const BYTE base = static_cast<BYTE>(32u + ((x / 80u + y / 60u) % 4u) * 35u);
            row[x * 4 + 0] = moving_box ? 24 : base; // B
            row[x * 4 + 1] = moving_box ? 220 : static_cast<BYTE>(base + 12u); // G
            row[x * 4 + 2] = moving_box ? 240 : static_cast<BYTE>(base + 24u); // R
            row[x * 4 + 3] = 0xff;
        }
    }

    const HRESULT unlock_hr = buffer->Unlock();
    if (FAILED(unlock_hr)) return unlock_hr;
    hr = buffer->SetCurrentLength(buffer_bytes);
    if (FAILED(hr)) return hr;
    hr = MFCreateSample(&sample);
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(pts);
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(kVideoDuration);
    return hr;
}

HRESULT make_audio_sample(int64_t pts, ComPtr<IMFSample>& sample) {
    constexpr DWORD bytes_count = kAudioFrames * 2 * sizeof(int16_t);
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = MFCreateMemoryBuffer(bytes_count, &buffer);
    if (FAILED(hr)) return hr;

    BYTE* bytes = nullptr;
    hr = buffer->Lock(&bytes, nullptr, nullptr);
    if (FAILED(hr) || !bytes) return FAILED(hr) ? hr : E_POINTER;
    auto* pcm = reinterpret_cast<int16_t*>(bytes);
    for (uint32_t frame = 0; frame < kAudioFrames; ++frame) {
        const double t = static_cast<double>(pts) / kTicksPerSecond +
            static_cast<double>(frame) / kAudioRate;
        const auto value = static_cast<int16_t>(std::sin(2.0 * 3.141592653589793 * 440.0 * t) * 4500.0);
        pcm[frame * 2] = value;
        pcm[frame * 2 + 1] = value;
    }
    const HRESULT unlock_hr = buffer->Unlock();
    if (FAILED(unlock_hr)) return unlock_hr;
    hr = buffer->SetCurrentLength(bytes_count);
    if (FAILED(hr)) return hr;
    hr = MFCreateSample(&sample);
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(pts);
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(kAudioDuration);
    return hr;
}

bool write_status(const Options& options, const wchar_t* phase,
                  const Counts& counts, HRESULT result = S_OK) {
    std::ofstream out(std::filesystem::path(options.status),
                      std::ios::binary | std::ios::trunc);
    if (!out) return false;
    const std::string phase_ascii = [&] {
        std::string text;
        for (const wchar_t* cursor = phase; *cursor; ++cursor) {
            if (*cursor > 0x7f) return std::string{};
            text.push_back(static_cast<char>(*cursor));
        }
        return text;
    }();
    if (phase_ascii.empty()) return false;
    out << "{\"phase\":\"" << phase_ascii << "\",\"video_submitted\":"
        << counts.video_submitted << ",\"audio_submitted\":"
        << counts.audio_submitted << ",\"last_video_pts_100ns\":"
        << counts.last_video_pts << ",\"last_audio_pts_100ns\":"
        << counts.last_audio_pts << ",\"hresult\":"
        << static_cast<unsigned long>(result) << "}\n";
    out.flush();
    return static_cast<bool>(out);
}

bool signal_checkpoint(const Options& options, const wchar_t* phase,
                       const Counts& counts, bool wait_for_kill) {
    if (!write_status(options, phase, counts)) return false;
    if (options.marker.empty()) return true;
    HANDLE marker = CreateFileW(options.marker.c_str(), GENERIC_WRITE, 0, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (marker == INVALID_HANDLE_VALUE) return false;
    const char text[] = "checkpoint\n";
    DWORD written = 0;
    const BOOL ok = WriteFile(marker, text, sizeof(text) - 1, &written, nullptr);
    FlushFileBuffers(marker);
    CloseHandle(marker);
    if (!ok || written != sizeof(text) - 1) return false;
    if (wait_for_kill) Sleep(INFINITE);
    return true;
}

bool configure_types(IMFSinkWriter* writer, DWORD& video_stream,
                     DWORD& audio_stream) {
    HRESULT hr = S_OK;
    ComPtr<IMFMediaType> video_out;
    hr = MFCreateMediaType(&video_out);
    if (SUCCEEDED(hr)) hr = video_out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = video_out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    if (SUCCEEDED(hr)) hr = video_out->SetUINT32(MF_MT_AVG_BITRATE, kVideoBitrate);
    if (SUCCEEDED(hr)) hr = video_out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(video_out.Get(), MF_MT_FRAME_SIZE, kWidth, kHeight);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(video_out.Get(), MF_MT_FRAME_RATE, kFps, 1);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(video_out.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (SUCCEEDED(hr)) hr = video_out->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
    if (SUCCEEDED(hr)) hr = writer->AddStream(video_out.Get(), &video_stream);
    if (FAILED(hr)) return false;

    ComPtr<IMFMediaType> video_in;
    hr = MFCreateMediaType(&video_in);
    if (SUCCEEDED(hr)) hr = video_in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = video_in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    if (SUCCEEDED(hr)) hr = video_in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(video_in.Get(), MF_MT_FRAME_SIZE, kWidth, kHeight);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(video_in.Get(), MF_MT_FRAME_RATE, kFps, 1);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(video_in.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (SUCCEEDED(hr)) hr = writer->SetInputMediaType(video_stream, video_in.Get(), nullptr);
    if (FAILED(hr)) return false;

    ComPtr<IMFMediaType> audio_out;
    hr = MFCreateMediaType(&audio_out);
    if (SUCCEEDED(hr)) hr = audio_out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = audio_out->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioRate);
    if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 192'000 / 8);
    if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
    if (SUCCEEDED(hr)) hr = writer->AddStream(audio_out.Get(), &audio_stream);
    if (FAILED(hr)) return false;

    ComPtr<IMFMediaType> audio_in;
    hr = MFCreateMediaType(&audio_in);
    if (SUCCEEDED(hr)) hr = audio_in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = audio_in->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioRate);
    if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kAudioRate * 4);
    if (SUCCEEDED(hr)) hr = writer->SetInputMediaType(audio_stream, audio_in.Get(), nullptr);
    return SUCCEEDED(hr);
}

HRESULT create_fragmented_mp4_sink(const std::wstring& path,
                                   ComPtr<IMFByteStream>& byte_stream,
                                   ComPtr<IMFMediaSink>& media_sink) {
    HRESULT hr = MFCreateFile(MF_ACCESSMODE_READWRITE, MF_OPENMODE_FAIL_IF_EXIST,
                              MF_FILEFLAGS_NONE, path.c_str(), &byte_stream);
    if (FAILED(hr)) return hr;

    ComPtr<IMFMediaType> video;
    hr = MFCreateMediaType(&video);
    if (SUCCEEDED(hr)) hr = video->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = video->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    if (SUCCEEDED(hr)) hr = video->SetUINT32(MF_MT_AVG_BITRATE, kVideoBitrate);
    if (SUCCEEDED(hr)) hr = video->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(video.Get(), MF_MT_FRAME_SIZE, kWidth, kHeight);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(video.Get(), MF_MT_FRAME_RATE, kFps, 1);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(video.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (SUCCEEDED(hr)) hr = video->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
    // The sink documentation permits the sequence header to be supplied later
    // or extracted from the in-band Annex B SPS/PPS data.

    ComPtr<IMFMediaType> audio;
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(&audio);
    if (SUCCEEDED(hr)) hr = audio->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = audio->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    if (SUCCEEDED(hr)) hr = audio->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioRate);
    if (SUCCEEDED(hr)) hr = audio->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    if (SUCCEEDED(hr)) hr = audio->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 192'000 / 8);
    if (SUCCEEDED(hr)) hr = audio->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (SUCCEEDED(hr)) hr = audio->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
    if (SUCCEEDED(hr)) hr = MFCreateFMPEG4MediaSink(byte_stream.Get(), video.Get(),
                                                     audio.Get(), &media_sink);
    return hr;
}

HRESULT update_fragmented_video_sequence_header(IMFSinkWriter* writer,
                                                 IMFMediaSink* media_sink,
                                                 DWORD stream_index) {
    if (!writer || !media_sink) return E_POINTER;
    ComPtr<IMFTransform> encoder;
    HRESULT hr = writer->GetServiceForStream(stream_index, GUID_NULL,
                                              IID_PPV_ARGS(&encoder));
    if (FAILED(hr)) return hr;
    ComPtr<IMFMediaType> encoded_type;
    hr = encoder->GetOutputCurrentType(0, &encoded_type);
    if (FAILED(hr)) return hr;
    UINT32 header_bytes = 0;
    hr = encoded_type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &header_bytes);
    if (FAILED(hr) || header_bytes == 0) return FAILED(hr) ? hr : E_FAIL;

    ComPtr<IMFStreamSink> stream_sink;
    hr = media_sink->GetStreamSinkByIndex(stream_index, &stream_sink);
    if (FAILED(hr)) return hr;
    ComPtr<IMFMediaTypeHandler> type_handler;
    hr = stream_sink->GetMediaTypeHandler(&type_handler);
    if (FAILED(hr)) return hr;
    return type_handler->SetCurrentMediaType(encoded_type.Get());
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    Options options;
    if (!parse_options(argc, argv, options)) {
        std::wcerr << L"Usage: crash_recovery_baseline_probe.exe --output <file.partial.mp4> "
                      L"--stage none|before-first|after-initial|steady-state|finalize "
                      L"[--container conventional|fragmented] [--marker <path>] "
                      L"[--status <path>] [--frames N]\n";
        return 2;
    }
    if (std::filesystem::exists(options.output)) {
        std::wcerr << L"Refusing to overwrite existing probe output: " << options.output << L"\n";
        return 3;
    }
    constexpr std::wstring_view partial_suffix = L".partial.mp4";
    if (options.output.size() <= partial_suffix.size() ||
        _wcsicmp(options.output.c_str() + options.output.size() - partial_suffix.size(),
                 partial_suffix.data()) != 0) {
        std::wcerr << L"Output must end in .partial.mp4.\n";
        return 3;
    }
    std::error_code fs_error;
    const auto parent = std::filesystem::path(options.output).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, fs_error);
    if (fs_error) {
        std::wcerr << L"Could not create output directory: " << fs_error.value() << L"\n";
        return 3;
    }

    RuntimeGuard runtime;
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) return 4;
    runtime.com = true;
    hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) return 4;
    runtime.mf = true;

    ComPtr<IMFAttributes> attributes;
    hr = MFCreateAttributes(&attributes, 2);
    if (SUCCEEDED(hr)) hr = attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    if (FAILED(hr)) return 5;

    ComPtr<IMFByteStream> fragmented_byte_stream;
    ComPtr<IMFMediaSink> fragmented_media_sink;
    ComPtr<IMFSinkWriter> writer;
    if (options.container == L"fragmented") {
        hr = create_fragmented_mp4_sink(options.output, fragmented_byte_stream,
                                        fragmented_media_sink);
        if (SUCCEEDED(hr)) {
            hr = MFCreateSinkWriterFromMediaSink(fragmented_media_sink.Get(),
                                                  attributes.Get(), &writer);
        }
    } else {
        hr = MFCreateSinkWriterFromURL(options.output.c_str(), nullptr,
                                       attributes.Get(), &writer);
    }
    if (FAILED(hr)) {
        std::wcerr << (options.container == L"fragmented"
            ? L"Fragmented media sink/Sink Writer creation failed: 0x"
            : L"MFCreateSinkWriterFromURL failed: 0x") << std::hex << hr << L"\n";
        return 5;
    }
    DWORD video_stream = 0;
    DWORD audio_stream = 0;
    if (!configure_types(writer.Get(), video_stream, audio_stream)) {
        std::wcerr << L"Could not negotiate H.264/AAC Sink Writer streams.\n";
        return 6;
    }
    hr = writer->BeginWriting();
    if (FAILED(hr)) return 6;

    Counts counts{};
    if (options.stage == L"before-first" &&
        !signal_checkpoint(options, L"before-first", counts, true)) return 7;

    const uint32_t initial_checkpoint = (std::min)(30u, options.frames);
    const uint32_t steady_checkpoint = (std::max)(initial_checkpoint + 1u,
                                                  options.frames / 2u);
    int64_t next_audio_pts = 0;
    for (uint32_t frame_index = 0; frame_index < options.frames; ++frame_index) {
        const int64_t video_pts = static_cast<int64_t>(frame_index) * kVideoDuration;
        ComPtr<IMFSample> video;
        hr = make_video_sample(frame_index, video_pts, video);
        if (SUCCEEDED(hr)) hr = writer->WriteSample(video_stream, video.Get());
        if (FAILED(hr)) {
            std::wcerr << L"Video WriteSample failed at frame " << frame_index
                       << L": 0x" << std::hex << hr << L"\n";
            return 8;
        }
        ++counts.video_submitted;
        counts.last_video_pts = video_pts;

        const int64_t video_end = video_pts + kVideoDuration;
        while (next_audio_pts < video_end) {
            ComPtr<IMFSample> audio;
            hr = make_audio_sample(next_audio_pts, audio);
            if (SUCCEEDED(hr)) hr = writer->WriteSample(audio_stream, audio.Get());
            if (FAILED(hr)) {
                std::wcerr << L"Audio WriteSample failed at PTS " << next_audio_pts
                           << L": 0x" << std::hex << hr << L"\n";
                return 9;
            }
            ++counts.audio_submitted;
            counts.last_audio_pts = next_audio_pts;
            next_audio_pts += kAudioDuration;
        }

        if (options.container == L"fragmented" && frame_index == 0) {
            hr = update_fragmented_video_sequence_header(writer.Get(),
                                                          fragmented_media_sink.Get(),
                                                          video_stream);
            if (FAILED(hr)) {
                std::wcerr << L"Could not publish encoded H.264 sequence header to fragmented sink: 0x"
                           << std::hex << hr << L"\n";
                return 10;
            }
        }

        if (options.stage == L"after-initial" &&
            counts.video_submitted == initial_checkpoint &&
            !signal_checkpoint(options, L"after-initial", counts, true)) return 10;
        if (options.stage == L"steady-state" &&
            counts.video_submitted == steady_checkpoint &&
            !signal_checkpoint(options, L"steady-state", counts, true)) return 10;
    }

    if (options.stage == L"finalize" &&
        !signal_checkpoint(options, L"immediately-before-finalize", counts, false)) return 11;
    hr = writer->Finalize();
    write_status(options, L"finalized", counts, hr);
    if (FAILED(hr)) {
        std::wcerr << L"Sink Writer Finalize failed: 0x" << std::hex << hr << L"\n";
        return 12;
    }
    if (fragmented_media_sink) {
        // Microsoft requires releasing the Sink Writer before shutting down
        // the application-created media sink.
        writer.Reset();
        hr = fragmented_media_sink->Shutdown();
        if (FAILED(hr)) {
            std::wcerr << L"Fragmented media sink Shutdown failed: 0x"
                       << std::hex << hr << L"\n";
            return 13;
        }
        fragmented_media_sink.Reset();
        fragmented_byte_stream.Reset();
    }
    std::wcout << L"orderly_finalize=1 video_submitted=" << counts.video_submitted
               << L" audio_submitted=" << counts.audio_submitted
               << L" container=" << options.container
               << L" output=" << options.output << L"\n";
    return 0;
}
