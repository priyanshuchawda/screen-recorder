#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "build_info.h"
#include "encoder/encoder_probe.h"
#include "encoder/video_encoder.h"
#include "storage/mux_writer.h"

using Microsoft::WRL::ComPtr;

namespace {
constexpr uint32_t kWidth = 1280;
constexpr uint32_t kHeight = 720;
constexpr uint32_t kFps = 30;
constexpr uint32_t kBitrate = 5'000'000;
constexpr uint32_t kAudioRate = 48'000;
constexpr uint32_t kAudioFrames = 480;
constexpr int64_t kTicksPerSecond = 10'000'000;
constexpr int64_t kVideoDuration = kTicksPerSecond / kFps;
constexpr int64_t kAudioDuration = kTicksPerSecond / 100;

struct RuntimeGuard {
    bool com = false;
    bool mf = false;
    ~RuntimeGuard() { if (mf) MFShutdown(); if (com) CoUninitialize(); }
};

struct Encoded {
    ComPtr<IMFSample> sample;
    uint64_t frame_id = 0;
    int64_t pts = -1;
};

std::string utf8(const std::wstring& value) {
    const int count = WideCharToMultiByte(CP_UTF8, 0, value.data(),
        static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (count <= 0) return {};
    std::string result(static_cast<size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
        result.data(), count, nullptr, nullptr);
    return result;
}

HRESULT make_nv12(ID3D11Device* device, ID3D11DeviceContext* context,
                  uint32_t frame_id, ComPtr<ID3D11Texture2D>& texture) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = kWidth; desc.Height = kHeight; desc.MipLevels = 1; desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12; desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
    HRESULT hr = device->CreateTexture2D(&desc, nullptr, &texture);
    if (FAILED(hr)) return hr;
    const size_t y_bytes = static_cast<size_t>(kWidth) * kHeight;
    std::vector<uint8_t> pixels(y_bytes + y_bytes / 2, 128);
    std::fill(pixels.begin(), pixels.begin() + static_cast<ptrdiff_t>(y_bytes),
              static_cast<uint8_t>(40));
    const uint32_t left = (frame_id * 17u) % (kWidth - 160u);
    for (uint32_t y = 100; y < 260; ++y)
        std::fill(pixels.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(y) * kWidth + left),
                  pixels.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(y) * kWidth + left + 160),
                  static_cast<uint8_t>(210));
    context->UpdateSubresource(texture.Get(), 0, nullptr, pixels.data(), kWidth,
                               static_cast<UINT>(pixels.size()));
    return S_OK;
}

HRESULT make_audio(int64_t pts, ComPtr<IMFSample>& sample) {
    constexpr DWORD bytes = kAudioFrames * 2 * sizeof(float);
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = MFCreateMemoryBuffer(bytes, &buffer);
    if (FAILED(hr)) return hr;
    BYTE* raw = nullptr;
    hr = buffer->Lock(&raw, nullptr, nullptr);
    if (FAILED(hr) || !raw) return FAILED(hr) ? hr : E_POINTER;
    auto* pcm = reinterpret_cast<float*>(raw);
    for (uint32_t i = 0; i < kAudioFrames; ++i) {
        const double t = static_cast<double>(pts) / kTicksPerSecond +
                         static_cast<double>(i) / kAudioRate;
        const float v = static_cast<float>(0.15 * std::sin(2.0 * 3.141592653589793 * 440.0 * t));
        pcm[2 * i] = v; pcm[2 * i + 1] = v;
    }
    const HRESULT unlock = buffer->Unlock();
    if (FAILED(unlock)) return unlock;
    hr = buffer->SetCurrentLength(bytes);
    if (SUCCEEDED(hr)) hr = MFCreateSample(&sample);
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(pts);
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(kAudioDuration);
    return hr;
}

bool get_output(sr::VideoEncoder& encoder, int64_t pts, uint64_t frame_id,
                Encoded& result, std::vector<sr::VideoEncoder::AsyncEncodedOutput>& pending) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        for (auto it = pending.begin(); it != pending.end(); ++it) {
            if (it->pts == pts) {
                if (it->frame_id != frame_id) return false;
                result.sample = std::move(it->sample); result.frame_id = it->frame_id; result.pts = it->pts;
                pending.erase(it); return true;
            }
        }
        sr::VideoEncoder::AsyncEncodedOutput out;
        while (encoder.try_pop_async_output(out)) {
            if (out.pts == pts) {
                if (out.frame_id != frame_id) return false;
                result.sample = std::move(out.sample); result.frame_id = out.frame_id; result.pts = out.pts;
                return true;
            }
            if (pending.size() >= 32) return false;
            pending.push_back(std::move(out));
        }
        if (encoder.async_worker_failed()) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

bool encode_one(sr::VideoEncoder& encoder, ID3D11Texture2D* texture,
                uint64_t frame_id, int64_t pts, Encoded& out,
                std::vector<sr::VideoEncoder::AsyncEncodedOutput>& pending) {
    auto slot = std::make_shared<sr::TextureSurfaceSlot>();
    auto lease = std::make_shared<sr::TextureSurfaceLease>(slot);
    if (!encoder.encode_frame_vfr_probe(texture, pts, kVideoDuration, out.sample, std::move(lease))) return false;
    if (out.sample) { out.frame_id = frame_id; out.pts = pts; return true; }
    return get_output(encoder, pts, frame_id, out, pending);
}

struct Options {
    std::wstring final_path, marker_path, status_path;
    std::wstring container = L"fragmented";
    uint32_t duration_seconds = 12;
    uint32_t checkpoint_video_written = 0;
    bool before_first = false;
};

bool parse(int argc, wchar_t** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::wstring key = argv[i];
        if (key == L"--output" && i + 1 < argc) o.final_path = argv[++i];
        else if (key == L"--container" && i + 1 < argc) o.container = argv[++i];
        else if (key == L"--duration-seconds" && i + 1 < argc) o.duration_seconds = wcstoul(argv[++i], nullptr, 10);
        else if (key == L"--checkpoint-video-written" && i + 1 < argc) o.checkpoint_video_written = wcstoul(argv[++i], nullptr, 10);
        else if (key == L"--marker" && i + 1 < argc) o.marker_path = argv[++i];
        else if (key == L"--status" && i + 1 < argc) o.status_path = argv[++i];
        else if (key == L"--before-first") o.before_first = true;
        else return false;
    }
    const bool crash = o.before_first || o.checkpoint_video_written != 0;
    return !o.final_path.empty() && (o.container == L"fragmented" || o.container == L"conventional") &&
        o.duration_seconds >= 2 && o.duration_seconds <= 60 &&
        (!crash || (!o.marker_path.empty() && !o.status_path.empty()));
}

void checkpoint(const Options& o, const sr::MuxWriter::StatsSnapshot& s, const wchar_t* phase) {
    std::ofstream status(o.status_path, std::ios::trunc);
    status << "{\"phase\":\"" << utf8(phase) << "\",\"video_enqueued\":" << s.video_samples_enqueued
           << ",\"audio_enqueued\":" << s.audio_samples_enqueued
           << ",\"video_written\":" << s.video_samples_written
           << ",\"audio_written\":" << s.audio_samples_written
           << ",\"last_video_pts_100ns\":" << s.last_video_pts
           << ",\"last_audio_pts_100ns\":" << s.last_audio_pts
           << ",\"queue_high_water_packets\":" << s.queue.packet_high_watermark
           << ",\"queue_high_water_bytes\":" << s.queue.queued_bytes_high_watermark
           << ",\"allocated_high_water_bytes\":" << s.queue.total_allocated_bytes_high_watermark
           << ",\"failed\":" << (s.failed ? "true" : "false") << "}\n";
    status.flush();
    std::ofstream marker(o.marker_path, std::ios::trunc);
    marker << "checkpoint\n"; marker.flush();
    Sleep(INFINITE);
}
}

int wmain(int argc, wchar_t** argv) {
    Options options;
    if (!parse(argc, argv, options)) {
        std::wcerr << L"Usage: continuous_cfr_fragment_probe --output <file.mp4> [--container fragmented|conventional] "
                      L"[--duration-seconds 2..60] [--before-first --marker path --status path] "
                      L"[--checkpoint-video-written N --marker path --status path]\n";
        return 2;
    }
    if (std::filesystem::exists(options.final_path) ||
        std::filesystem::exists(options.final_path + L".partial.mp4")) return 3;
    const auto partial_path = options.final_path.substr(0, options.final_path.size() - 4) + L".partial.mp4";
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(options.final_path).parent_path(), ec);
    if (ec) return 3;
    RuntimeGuard runtime;
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) return 4; runtime.com = true;
    hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) return 4; runtime.mf = true;

    sr::ProbeResult hardware{};
    if (!sr::EncoderProbe::run(hardware)) return 5;
    sr::EncoderProfile profile{};
    profile.width = kWidth; profile.height = kHeight; profile.fps = kFps;
    profile.bitrate_bps = kBitrate; profile.gop_seconds = 1;
    sr::VideoEncoder encoder;
    if (!encoder.initialize(profile, hardware.dxgi_device_manager.Get(),
                            hardware.d3d_device.Get(), hardware.d3d_context.Get()) ||
        encoder.mode() != sr::EncoderMode::HardwareMFT) {
        encoder.shutdown(); return 6;
    }

    sr::MuxConfig config{};
    config.video_width = kWidth; config.video_height = kHeight;
    config.video_fps_num = kFps; config.video_fps_den = 1;
    config.video_bitrate = kBitrate; config.audio_sample_rate = kAudioRate;
    config.audio_channels = 2; config.audio_bits_per_sample = 32; config.audio_is_float = true;
    if (options.container == L"fragmented") {
        config.container_format = sr::MuxConfig::ContainerFormat::FragmentedMp4Experimental;
        const auto h264 = encoder.h264_output_configuration();
        config.h264_profile_available = h264.profile_available; config.h264_profile = h264.profile;
        config.h264_level_available = h264.level_available; config.h264_level = h264.level;
        config.h264_sequence_header = h264.sequence_header;
    }
    sr::MuxWriter mux;
    if (!mux.initialize(partial_path, options.final_path, config)) { encoder.shutdown(); return 7; }
    if (options.before_first) checkpoint(options, mux.snapshot(), L"before_first_video");

    const uint64_t frames = static_cast<uint64_t>(options.duration_seconds) * kFps;
    const int64_t total_ticks = static_cast<int64_t>(options.duration_seconds) * kTicksPerSecond;
    const auto media_start = std::chrono::steady_clock::now();
    std::atomic<bool> audio_ok{true};
    std::thread audio([&] {
        if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) { audio_ok.store(false); return; }
        for (int64_t pts = 0; pts < total_ticks; pts += kAudioDuration) {
            std::this_thread::sleep_until(media_start + std::chrono::nanoseconds(pts * 100));
            ComPtr<IMFSample> sample;
            if (FAILED(make_audio(pts, sample)) || !mux.write_audio(sample.Get())) {
                audio_ok.store(false, std::memory_order_release); break;
            }
        }
        CoUninitialize();
    });

    bool ok = true;
    std::vector<sr::VideoEncoder::AsyncEncodedOutput> pending;
    uint64_t encoded = 0, submitted = 0;
    for (uint64_t i = 0; i < frames && ok; ++i) {
        const int64_t pts = static_cast<int64_t>(i) * kVideoDuration;
        std::this_thread::sleep_until(media_start + std::chrono::nanoseconds(pts * 100));
        ComPtr<ID3D11Texture2D> texture;
        Encoded output;
        ok = SUCCEEDED(make_nv12(hardware.d3d_device.Get(), hardware.d3d_context.Get(),
                                 static_cast<uint32_t>(i), texture)) &&
             encode_one(encoder, texture.Get(), i + 1, pts, output, pending);
        if (ok) ++encoded;
        if (ok) ok = mux.write_video(output.sample.Get());
        if (ok) { ++submitted; output.sample.Reset(); }
        const auto stats = mux.snapshot();
        if (stats.failed) ok = false;
        if (options.checkpoint_video_written != 0 &&
            stats.video_samples_written >= options.checkpoint_video_written) {
            checkpoint(options, stats, L"video_written_checkpoint");
        }
    }
    audio.join();
    std::vector<sr::VideoEncoder::AsyncEncodedOutput> drained;
    const bool encoder_drained = encoder.flush(drained);
    const std::wstring encoder_name = encoder.active_mft_name_for_probe();
    const std::wstring encoder_clsid = encoder.active_mft_clsid_for_probe();
    const std::wstring adapter_name = hardware.adapter_name;
    encoder.shutdown();
    const bool can_finalize = ok && audio_ok.load(std::memory_order_acquire) && encoder_drained &&
        drained.empty() && pending.empty() && submitted == frames;
    const bool finalized = can_finalize && mux.finalize();
    if (!finalized) mux.abort();
    const auto stats = mux.snapshot();
    const auto bytes = std::filesystem::exists(options.final_path, ec) && !ec
        ? std::filesystem::file_size(options.final_path, ec) : 0;
    std::ofstream report(options.final_path + L".cfr.json", std::ios::trunc);
    report << "{\n\"build_commit\":\"" << utf8(SR_BUILD_COMMIT)
        << "\",\n\"tree_state\":\"" << utf8(SR_BUILD_TREE_STATE)
        << "\",\n\"configuration\":\"" << utf8(SR_BUILD_CONFIGURATION)
        << "\",\n\"container\":\"" << utf8(options.container)
        << "\",\n\"encoder_name\":\"" << utf8(encoder_name)
        << "\",\n\"encoder_clsid\":\"" << utf8(encoder_clsid)
        << "\",\n\"adapter_name\":\"" << utf8(adapter_name)
        << "\",\n\"requested_video_frames\":" << frames
        << ",\n\"encoded_video_frames\":" << encoded
        << ",\n\"writer_submitted_video_frames\":" << submitted
        << ",\n\"writer_video_written\":" << stats.video_samples_written
        << ",\n\"writer_audio_written\":" << stats.audio_samples_written
        << ",\n\"writer_video_enqueued\":" << stats.video_samples_enqueued
        << ",\n\"writer_audio_enqueued\":" << stats.audio_samples_enqueued
        << ",\n\"last_video_pts_100ns\":" << stats.last_video_pts
        << ",\n\"last_audio_pts_100ns\":" << stats.last_audio_pts
        << ",\n\"queue_high_water_packets\":" << stats.queue.packet_high_watermark
        << ",\n\"queue_high_water_bytes\":" << stats.queue.queued_bytes_high_watermark
        << ",\n\"allocated_high_water_bytes\":" << stats.queue.total_allocated_bytes_high_watermark
        << ",\n\"write_max_us\":" << stats.write_max_us
        << ",\n\"writer_failed\":" << (stats.failed ? "true" : "false")
        << ",\n\"audio_ok\":" << (audio_ok.load() ? "true" : "false")
        << ",\n\"encoder_drained\":" << (encoder_drained ? "true" : "false")
        << ",\n\"writer_finalized\":" << (finalized ? "true" : "false")
        << ",\n\"bytes\":" << bytes << "\n}\n";
    return report && finalized && stats.video_samples_written == frames ? 0 : 8;
}
