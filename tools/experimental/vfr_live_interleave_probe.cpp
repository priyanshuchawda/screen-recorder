#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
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
constexpr uint32_t kFps = 60;
constexpr uint32_t kBitrate = 5'000'000;
constexpr int64_t kTicksPerMs = 10'000;
constexpr int64_t kTotalMs = 2'000;
constexpr int64_t kTotalTicks = kTotalMs * kTicksPerMs;
constexpr int64_t kAudioBlockTicks = 100'000; // 10 ms at 48 kHz, 480 frames.
constexpr uint32_t kAudioRate = 48'000;

struct RuntimeGuard {
    bool com = false;
    bool mf = false;
    ~RuntimeGuard() {
        if (mf) MFShutdown();
        if (com) CoUninitialize();
    }
};

struct EncodedSample {
    ComPtr<IMFSample> sample;
    uint64_t frame_id = 0;
    int64_t pts = -1;
};

std::wstring partial_path_for(const std::wstring& path) {
    if (path.size() >= 4 && path.substr(path.size() - 4) == L".mp4") {
        return path.substr(0, path.size() - 4) + L".partial.mp4";
    }
    return path + L".partial.mp4";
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

HRESULT create_nv12_texture(ID3D11Device* device, ID3D11DeviceContext* context,
                            uint8_t luma, ComPtr<ID3D11Texture2D>& texture) {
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
    std::vector<uint8_t> pixels(y_bytes + y_bytes / 2, 128);
    std::fill(pixels.begin(), pixels.begin() + static_cast<ptrdiff_t>(y_bytes), luma);
    context->UpdateSubresource(texture.Get(), 0, nullptr, pixels.data(), kWidth,
                               static_cast<UINT>(pixels.size()));
    return S_OK;
}

HRESULT create_silence_sample(int64_t pts, ComPtr<IMFSample>& sample) {
    constexpr DWORD bytes = 480 * 2 * sizeof(float);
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
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(kAudioBlockTicks);
    return hr;
}

bool take_output(sr::VideoEncoder& encoder, int64_t pts, uint64_t frame_id,
                 EncodedSample& output,
                 std::vector<sr::VideoEncoder::AsyncEncodedOutput>& unmatched,
                 uint64_t timeout_ms = 5'000) {
    auto take_match = [&](auto it) {
        if (it->frame_id != frame_id) return false;
        output.sample = std::move(it->sample);
        output.frame_id = it->frame_id;
        output.pts = it->pts;
        unmatched.erase(it);
        return true;
    };
    for (auto it = unmatched.begin(); it != unmatched.end(); ++it) {
        if (it->pts == pts) return take_match(it);
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        sr::VideoEncoder::AsyncEncodedOutput candidate;
        while (encoder.try_pop_async_output(candidate)) {
            if (candidate.pts == pts) {
                if (candidate.frame_id != frame_id) return false;
                output.sample = std::move(candidate.sample);
                output.frame_id = candidate.frame_id;
                output.pts = candidate.pts;
                return true;
            }
            if (unmatched.size() >= 16) return false;
            unmatched.push_back(std::move(candidate));
        }
        if (encoder.async_worker_failed()) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

bool encode_texture(sr::VideoEncoder& encoder, ID3D11Texture2D* texture,
                    uint64_t frame_id, int64_t pts, int64_t duration,
                    EncodedSample& output,
                    std::vector<sr::VideoEncoder::AsyncEncodedOutput>& unmatched) {
    auto slot = std::make_shared<sr::TextureSurfaceSlot>();
    auto lease = std::make_shared<sr::TextureSurfaceLease>(slot);
    ComPtr<IMFSample> sync_output;
    if (!encoder.encode_frame_vfr_probe(texture, pts, duration,
                                         sync_output, std::move(lease))) {
        return false;
    }
    if (sync_output) {
        output.sample = std::move(sync_output);
        output.frame_id = frame_id;
        output.pts = pts;
        return true;
    }
    return take_output(encoder, pts, frame_id, output, unmatched);
}

bool set_duration(IMFSample* sample, int64_t duration) {
    return sample && duration > 0 && SUCCEEDED(sample->SetSampleDuration(duration));
}

}

int wmain(int argc, wchar_t** argv) {
    if (argc < 5 || argc > 8 || wcscmp(argv[1], L"--strategy") != 0) {
        std::wcerr << L"Usage: vfr_live_interleave_probe.exe --strategy raw|compressed "
                      L"<heartbeat-ms:500|1000> <output.mp4> [conventional|fragmented] "
                      L"[--hold-after-writes <marker-file>]\n";
        return 2;
    }
    std::wstring container = L"conventional";
    std::wstring hold_marker_path;
    for (int arg = 5; arg < argc; ++arg) {
        const std::wstring option = argv[arg];
        if (option == L"conventional" || option == L"fragmented") {
            container = option;
        } else if (option == L"--hold-after-writes" && arg + 1 < argc) {
            hold_marker_path = argv[++arg];
        } else {
            std::wcerr << L"Invalid optional argument: " << option << L".\n";
            return 2;
        }
    }
    if (container != L"conventional" && container != L"fragmented") {
        std::wcerr << L"Container must be conventional or fragmented.\n";
        return 2;
    }
    const std::wstring strategy = argv[2];
    uint32_t heartbeat_ms = 0;
    if (strategy != L"raw" && strategy != L"compressed") {
        std::wcerr << L"Strategy must be raw or compressed.\n";
        return 2;
    }
    wchar_t* parse_end = nullptr;
    const unsigned long parsed = wcstoul(argv[3], &parse_end, 10);
    if (!parse_end || *parse_end != L'\0' || (parsed != 500 && parsed != 1000)) {
        std::wcerr << L"Heartbeat interval must be 500 or 1000 ms.\n";
        return 2;
    }
    heartbeat_ms = static_cast<uint32_t>(parsed);
    const std::wstring output_path = argv[4];
    std::error_code fs_error;
    const auto parent = std::filesystem::path(output_path).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, fs_error);
    if (fs_error) {
        std::wcerr << L"Could not create output directory (error=" << fs_error.value() << L").\n";
        return 3;
    }

    RuntimeGuard runtime;
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) return 3;
    runtime.com = true;
    hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) return 3;
    runtime.mf = true;

    sr::ProbeResult hardware{};
    if (!sr::EncoderProbe::run(hardware)) {
        std::wcerr << L"EncoderProbe could not create a D3D11 device.\n";
        return 4;
    }
    sr::EncoderProfile profile{};
    profile.width = kWidth;
    profile.height = kHeight;
    profile.fps = kFps;
    profile.bitrate_bps = kBitrate;
    profile.gop_seconds = 1;

    sr::VideoEncoder encoder;
    if (!encoder.initialize(profile, hardware.dxgi_device_manager.Get(),
                            hardware.d3d_device.Get(), hardware.d3d_context.Get()) ||
        encoder.mode() != sr::EncoderMode::HardwareMFT) {
        std::wcerr << L"A hardware MFT is required; software fallback is rejected.\n";
        encoder.shutdown();
        return 5;
    }

    const int64_t boundary = static_cast<int64_t>(heartbeat_ms) * kTicksPerMs;
    ComPtr<ID3D11Texture2D> raw_first;
    ComPtr<ID3D11Texture2D> raw_second;
    EncodedSample first{};
    EncodedSample second{};
    const uint64_t raw_surface_bytes = static_cast<uint64_t>(kWidth) * kHeight * 3 / 2;
    uint64_t first_encode_us = 0;
    uint64_t second_encode_us = 0;
    std::vector<sr::VideoEncoder::AsyncEncodedOutput> unmatched_outputs;
    ComPtr<ID3D11Texture2D> compressed_first_texture;
    bool ok = true;
    if (strategy == L"raw") {
        ok = SUCCEEDED(create_nv12_texture(hardware.d3d_device.Get(),
            hardware.d3d_context.Get(), 64, raw_first));
    } else {
        ok = SUCCEEDED(create_nv12_texture(hardware.d3d_device.Get(),
            hardware.d3d_context.Get(), 64, compressed_first_texture));
    }
    if (!ok) {
        encoder.shutdown();
        std::wcerr << L"Could not prepare the opening frame.\n";
        return 6;
    }

    sr::MuxConfig mux_config{};
    mux_config.video_width = kWidth;
    mux_config.video_height = kHeight;
    mux_config.video_fps_num = kFps;
    mux_config.video_fps_den = 1;
    mux_config.video_bitrate = kBitrate;
    mux_config.audio_sample_rate = kAudioRate;
    mux_config.audio_channels = 2;
    // Match the production mixer's canonical 48 kHz stereo float32 output.
    mux_config.audio_bits_per_sample = 32;
    mux_config.audio_is_float = true;
    if (container == L"fragmented") {
        mux_config.container_format =
            sr::MuxConfig::ContainerFormat::FragmentedMp4Experimental;
        const auto h264 = encoder.h264_output_configuration();
        mux_config.h264_profile_available = h264.profile_available;
        mux_config.h264_profile = h264.profile;
        mux_config.h264_level_available = h264.level_available;
        mux_config.h264_level = h264.level;
        mux_config.h264_sequence_header = h264.sequence_header;
    }
    sr::MuxWriter muxer;
    if (!muxer.initialize(partial_path_for(output_path), output_path, mux_config)) {
        encoder.shutdown();
        std::wcerr << L"MuxWriter initialization failed.\n";
        return 7;
    }

    const auto timeline_start = std::chrono::steady_clock::now();
    std::atomic<uint64_t> pcm_submitted{0};
    std::atomic<bool> audio_failed{false};
    std::thread audio_producer([&] {
        const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(co_hr)) {
            audio_failed.store(true, std::memory_order_release);
            return;
        }
        for (int64_t pts = 0; pts < kTotalTicks; pts += kAudioBlockTicks) {
            const auto deadline = timeline_start + std::chrono::nanoseconds(
                static_cast<int64_t>(pts) * 100);
            std::this_thread::sleep_until(deadline);
            ComPtr<IMFSample> sample;
            if (FAILED(create_silence_sample(pts, sample)) ||
                !muxer.write_audio(sample.Get())) {
                audio_failed.store(true, std::memory_order_release);
                CoUninitialize();
                return;
            }
            pcm_submitted.fetch_add(1, std::memory_order_relaxed);
        }
        CoUninitialize();
    });

    // Start the media clock and audio producer before encoding the compressed
    // opening sample; encoding latency is part of the live interval.
    if (strategy == L"compressed") {
        const auto started = std::chrono::steady_clock::now();
        ok = encode_texture(encoder, compressed_first_texture.Get(), 1, 0, 1,
                            first, unmatched_outputs);
        first_encode_us = static_cast<uint64_t>(std::chrono::duration_cast<
            std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
    }

    // Hold whichever representation the selected strategy retains while
    // continuous timestamped PCM progresses through the independent writer.
    std::this_thread::sleep_until(timeline_start + std::chrono::milliseconds(heartbeat_ms));
    const auto release_boundary_started = std::chrono::steady_clock::now();
    uint64_t first_video_write_elapsed_ms = 0;

    if (strategy == L"raw") {
        ok = encode_texture(encoder, raw_first.Get(), 1, 0, boundary, first,
                            unmatched_outputs);
        first_encode_us = static_cast<uint64_t>(std::chrono::duration_cast<
            std::chrono::microseconds>(std::chrono::steady_clock::now() - release_boundary_started).count());
        if (ok) ok = SUCCEEDED(create_nv12_texture(hardware.d3d_device.Get(),
            hardware.d3d_context.Get(), 192, raw_second));
        raw_first.Reset();
    } else {
        ok = set_duration(first.sample.Get(), boundary);
        ComPtr<ID3D11Texture2D> texture;
        if (ok) ok = SUCCEEDED(create_nv12_texture(hardware.d3d_device.Get(),
            hardware.d3d_context.Get(), 192, texture));
        const auto started = std::chrono::steady_clock::now();
        if (ok) ok = encode_texture(encoder, texture.Get(), 2, boundary, 1, second,
                                    unmatched_outputs);
        second_encode_us = static_cast<uint64_t>(std::chrono::duration_cast<
            std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
    }
    if (ok) ok = set_duration(first.sample.Get(), boundary);
    const auto before_first_video = muxer.snapshot();
    const uint64_t audio_written_before_video = before_first_video.audio_samples_written;
    const int64_t last_audio_pts_before_video = before_first_video.last_audio_pts;
    const bool strict_reversal_observed = audio_written_before_video >= 2 &&
                                          last_audio_pts_before_video > 0;
    const bool fragmented_audio_held_for_video = container == L"fragmented" &&
                                                  audio_written_before_video == 0;
    DWORD first_compressed_bytes = 0;
    if (first.sample) first.sample->GetTotalLength(&first_compressed_bytes);
    if (ok) ok = muxer.write_video(first.sample.Get());
    if (ok) first.sample.Reset();
    first_video_write_elapsed_ms = static_cast<uint64_t>(std::chrono::duration_cast<
        std::chrono::milliseconds>(std::chrono::steady_clock::now() - release_boundary_started).count());

    std::this_thread::sleep_until(timeline_start + std::chrono::milliseconds(kTotalMs));
    if (strategy == L"raw") {
        const auto started = std::chrono::steady_clock::now();
        if (ok) ok = encode_texture(encoder, raw_second.Get(), 2, boundary,
                                    kTotalTicks - boundary, second, unmatched_outputs);
        second_encode_us = static_cast<uint64_t>(std::chrono::duration_cast<
            std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
        raw_second.Reset();
    } else if (ok) {
        ok = set_duration(second.sample.Get(), kTotalTicks - boundary);
    }
    if (ok) ok = set_duration(second.sample.Get(), kTotalTicks - boundary) &&
                 muxer.write_video(second.sample.Get());
    if (ok) second.sample.Reset();
    audio_producer.join();

    const std::wstring mft_name = encoder.active_mft_name_for_probe();
    const std::wstring mft_clsid = encoder.active_mft_clsid_for_probe();
    const std::wstring adapter_name = hardware.adapter_name;
    const bool hardware_mode = encoder.mode() == sr::EncoderMode::HardwareMFT;
    std::vector<sr::VideoEncoder::AsyncEncodedOutput> drained;
    const bool encoder_drained = encoder.flush(drained);
    encoder.shutdown();
    if (!drained.empty() || !unmatched_outputs.empty()) {
        // This experiment expects exactly two no-reorder inputs and collects
        // each output by PTS before submitting video to the writer.
        ok = false;
    }
    if (!hold_marker_path.empty()) {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(15);
        sr::MuxWriter::StatsSnapshot stats{};
        do {
            stats = muxer.snapshot();
            if (stats.failed) break;
            if (stats.samples_written == stats.samples_enqueued) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (std::chrono::steady_clock::now() < deadline);
        if (stats.failed || stats.samples_written != stats.samples_enqueued) {
            std::wcerr << L"Writer did not drain before the controlled hold checkpoint.\n";
            return 9;
        }
        std::ofstream marker(hold_marker_path, std::ios::binary | std::ios::trunc);
        if (!marker) return 10;
        marker << "samples_enqueued=" << stats.samples_enqueued << "\n"
               << "samples_written=" << stats.samples_written << "\n"
               << "video_written=" << stats.video_samples_written << "\n"
               << "audio_written=" << stats.audio_samples_written << "\n"
               << "queue_packets=" << stats.queue.packet_count << "\n";
        marker.flush();
        if (!marker) return 10;
        // The parent supervisor terminates this isolated process after observing
        // the marker. No production thread or desktop recording is involved.
        Sleep(INFINITE);
    }
    const bool finalized = muxer.finalize();
    const auto stats = muxer.snapshot();
    const auto file_size = std::filesystem::exists(output_path, fs_error)
        ? std::filesystem::file_size(output_path, fs_error) : 0;
    const std::filesystem::path report_path(output_path + L".live.json");
    std::ofstream report(report_path, std::ios::binary | std::ios::trunc);
    report << "{\n"
           << "  \"build_commit\": \"" << narrow(SR_BUILD_COMMIT) << "\",\n"
           << "  \"build_tree_state\": \"" << narrow(SR_BUILD_TREE_STATE) << "\",\n"
           << "  \"configuration\": \"" << narrow(SR_BUILD_CONFIGURATION) << "\",\n"
           << "  \"profile\": \"1280x720@60,5000000\",\n"
           << "  \"strategy\": \"" << narrow(strategy) << "\",\n"
           << "  \"container\": \"" << narrow(container) << "\",\n"
           << "  \"heartbeat_ms\": " << heartbeat_ms << ",\n"
           << "  \"encoder_name\": \"" << narrow(mft_name) << "\",\n"
           << "  \"encoder_clsid\": \"" << narrow(mft_clsid) << "\",\n"
           << "  \"d3d_adapter\": \"" << narrow(adapter_name) << "\",\n"
           << "  \"hardware_encoder_mode\": " << (hardware_mode ? "true" : "false") << ",\n"
           << "  \"raw_surface_bytes\": " << raw_surface_bytes << ",\n"
           << "  \"first_encode_us\": " << first_encode_us << ",\n"
           << "  \"second_encode_us\": " << second_encode_us << ",\n"
           << "  \"first_compressed_sample_bytes\": "
           << first_compressed_bytes << ",\n"
           << "  \"pcm_samples_submitted_to_sink_writer\": " << pcm_submitted.load() << ",\n"
           << "  \"pcm_samples_written_before_first_video\": "
           << audio_written_before_video << ",\n"
           << "  \"last_audio_pts_before_first_video_100ns\": "
           << last_audio_pts_before_video << ",\n"
           << "  \"strict_audio_then_earlier_video_pts_observed\": "
           << (strict_reversal_observed ? "true" : "false") << ",\n"
           << "  \"fragmented_audio_held_until_video\": "
           << (fragmented_audio_held_for_video ? "true" : "false") << ",\n"
           << "  \"first_video_write_elapsed_ms_after_boundary\": "
           << first_video_write_elapsed_ms << ",\n"
           << "  \"pcm_samples_written_by_sink_writer\": " << stats.audio_samples_written << ",\n"
           << "  \"encoded_aac_packet_count\": null,\n"
           << "  \"unmatched_encoder_output_count\": " << unmatched_outputs.size() << ",\n"
           << "  \"writer_video_written\": " << stats.video_samples_written << ",\n"
           << "  \"writer_queue_peak_packets\": " << stats.queue.packet_high_watermark << ",\n"
           << "  \"writer_queue_peak_bytes\": " << stats.queue.queued_bytes_high_watermark << ",\n"
           << "  \"writer_max_write_us\": " << stats.write_max_us << ",\n"
           << "  \"writer_losses\": " << stats.write_failures << ",\n"
           << "  \"audio_producer_failed\": "
           << (audio_failed.load(std::memory_order_acquire) ? "true" : "false") << ",\n"
           << "  \"encoder_drained\": " << (encoder_drained ? "true" : "false") << ",\n"
           << "  \"writer_finalized\": " << (finalized ? "true" : "false") << ",\n"
           << "  \"output_bytes\": " << (fs_error ? 0 : file_size) << "\n}\n";

    const bool audio_order_valid = container == L"fragmented"
        ? fragmented_audio_held_for_video : strict_reversal_observed;
    if (!report || !ok || audio_failed.load(std::memory_order_acquire) ||
        !encoder_drained || !finalized || stats.failed ||
        !audio_order_valid ||
        stats.video_samples_written != 2 ||
        stats.audio_samples_written != static_cast<uint64_t>(kTotalMs / 10) ||
        !unmatched_outputs.empty()) {
        std::wcerr << L"Live interleave probe failed. See local .live.json report.\n";
        return 8;
    }
    std::wcout << L"Live retention probe passed: strategy=" << strategy
               << L" container=" << container
               << L" heartbeat_ms=" << heartbeat_ms
               << L" audio_before_video=" << audio_written_before_video
               << L" output=" << output_path << L"\n";
    return 0;
}
