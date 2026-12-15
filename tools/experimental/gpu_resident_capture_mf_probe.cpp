#include <windows.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cwchar>
#include <iomanip>
#include <iostream>
#include <unordered_set>
#include <vector>

#include "capture/capture_engine.h"
#include "encoder/encoder_probe.h"
#include "encoder/video_encoder.h"
#include "sync/sync_manager.h"
#include "utils/render_frame.h"

using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;

namespace {
constexpr int64_t kTicksPerSecond = 10'000'000;

struct RuntimeGuard {
    bool com = false;
    bool mf = false;
    ~RuntimeGuard() {
        if (mf) MFShutdown();
        if (com) CoUninitialize();
    }
};

bool sample_size_and_prefix(IMFSample* sample, uint64_t& bytes, std::wstring& prefix) {
    bytes = 0;
    prefix.clear();
    if (!sample) return false;
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = sample->ConvertToContiguousBuffer(&buffer);
    if (FAILED(hr) || !buffer) return false;
    DWORD current = 0;
    hr = buffer->GetCurrentLength(&current);
    if (FAILED(hr)) return false;
    bytes = current;
    BYTE* data = nullptr;
    hr = buffer->Lock(&data, nullptr, nullptr);
    if (FAILED(hr) || !data) return false;
    const size_t n = (std::min<size_t>)(current, 24);
    for (size_t i = 0; i < n; ++i) {
        wchar_t byte[3]{};
        swprintf_s(byte, L"%02x", static_cast<unsigned>(data[i]));
        prefix += byte;
    }
    buffer->Unlock();
    return true;
}

void account_output(IMFSample* sample, uint64_t& outputs, uint64_t& bytes,
                    bool& first_seen, std::wstring& first_prefix, int64_t& first_pts) {
    uint64_t current_bytes = 0;
    std::wstring prefix;
    if (!sample_size_and_prefix(sample, current_bytes, prefix)) return;
    bytes += current_bytes;
    ++outputs;
    if (!first_seen) {
        first_seen = true;
        first_prefix = std::move(prefix);
        if (FAILED(sample->GetSampleTime(&first_pts))) first_pts = -1;
    }
}
}

int wmain(int argc, wchar_t** argv) {
    uint32_t duration_seconds = 15;
    uint32_t fps = 30;
    uint32_t height = 1080;
    bool d3d12_interop = false;
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], L"--d3d12-interop") == 0) {
            d3d12_interop = true;
            continue;
        }
        if ((wcscmp(argv[i], L"--duration-seconds") == 0 ||
             wcscmp(argv[i], L"--fps") == 0 || wcscmp(argv[i], L"--height") == 0) && i + 1 < argc) {
            wchar_t* end = nullptr;
            const unsigned long value = wcstoul(argv[++i], &end, 10);
            if (!end || *end || value == 0 || value > 3600) return 2;
            if (wcscmp(argv[i - 1], L"--duration-seconds") == 0) duration_seconds = static_cast<uint32_t>(value);
            else if (wcscmp(argv[i - 1], L"--fps") == 0) fps = static_cast<uint32_t>(value);
            else height = static_cast<uint32_t>(value);
        } else {
            std::wcerr << L"Usage: gpu_resident_capture_mf_probe.exe [--duration-seconds N] [--fps 30|60] [--height 720|1080] [--d3d12-interop]\n";
            return 2;
        }
    }
    if ((fps != 30 && fps != 60) || (height != 720 && height != 1080)) return 2;

    RuntimeGuard runtime;
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) return 3;
    runtime.com = true;
    hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) return 4;
    runtime.mf = true;

    sr::ProbeResult hardware{};
    if (!sr::EncoderProbe::run(hardware)) return 5;
    std::wcout << L"event=device adapter=" << hardware.adapter_name
               << L" h264_hw_available=" << (hardware.hw_encoder_available ? 1 : 0) << L"\n";

    ComPtr<ID3D12Device> d3d12_device;
    if (d3d12_interop) {
        ComPtr<IDXGIDevice> dxgi_device;
        ComPtr<IDXGIAdapter> adapter;
        hr = hardware.d3d_device.As(&dxgi_device);
        if (SUCCEEDED(hr)) hr = dxgi_device->GetAdapter(&adapter);
        if (SUCCEEDED(hr)) {
            hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                                   IID_PPV_ARGS(&d3d12_device));
        }
        if (FAILED(hr) || !d3d12_device) {
            std::wcerr << L"event=d3d12_interop_device_failed hr=0x" << std::hex
                       << static_cast<unsigned>(hr) << L"\n";
            return 10;
        }
    }

    sr::FrameQueue frames;
    sr::CaptureEngine capture;
    const auto resolution = sr::recording_resolution_for_height(height);
    if (!capture.initialize(hardware.d3d_device.Get(), hardware.d3d_context.Get(), &frames,
                            resolution, fps, d3d12_interop)) return 6;

    sr::SyncManager sync;
    sync.start();
    capture.set_sync_manager(&sync);
    capture.set_sync_anchor_100ns(sync.anchor_100ns());

    sr::EncoderProfile profile{};
    profile.width = capture.width();
    profile.height = capture.height();
    profile.fps = fps;
    profile.bitrate_bps = height == 1080 ? 8'000'000 : 5'000'000;
    profile.gop_seconds = 2;
    sr::VideoEncoder encoder;
    if (!encoder.initialize(profile, hardware.dxgi_device_manager.Get(),
                            hardware.d3d_device.Get(), hardware.d3d_context.Get(),
                            sr::VideoEncoderInitOptions{.require_hardware = true,
                                .gop_frames = fps * profile.gop_seconds}) ||
        encoder.mode() != sr::EncoderMode::HardwareMFT) {
        encoder.shutdown();
        capture.stop();
        return 7;
    }

    if (!capture.start()) {
        encoder.shutdown();
        capture.stop();
        return 8;
    }
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + std::chrono::seconds(duration_seconds);
    uint64_t submitted = 0, outputs = 0, encoded_bytes = 0;
    uint64_t submit_us = 0, submit_max_us = 0;
    bool first_seen = false;
    std::wstring first_prefix;
    int64_t first_pts = -1;
    bool failed = false;
    std::unordered_set<ID3D11Texture2D*> imported_sources;
    std::vector<ComPtr<ID3D12Resource>> imported_resources;
    while (std::chrono::steady_clock::now() < deadline) {
        auto frame = frames.wait_pop(100ms);
        if (frame && frame->texture) {
            if (d3d12_interop && imported_sources.insert(frame->texture.Get()).second) {
                ComPtr<IDXGIResource1> dxgi_resource;
                HANDLE shared_handle = nullptr;
                ComPtr<ID3D12Resource> imported;
                HRESULT import_hr = frame->texture.As(&dxgi_resource);
                if (SUCCEEDED(import_hr)) {
                    import_hr = dxgi_resource->CreateSharedHandle(
                        nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                        nullptr, &shared_handle);
                }
                if (SUCCEEDED(import_hr) && shared_handle) {
                    import_hr = d3d12_device->OpenSharedHandle(
                        shared_handle, IID_PPV_ARGS(&imported));
                }
                if (shared_handle) CloseHandle(shared_handle);
                if (FAILED(import_hr) || !imported) {
                    std::wcerr << L"event=d3d12_capture_surface_import_failed hr=0x" << std::hex
                               << static_cast<unsigned>(import_hr) << L"\n";
                    failed = true;
                    break;
                }
                const auto imported_desc = imported->GetDesc();
                if (imported_desc.Format != DXGI_FORMAT_NV12 ||
                    imported_desc.Width != frame->width || imported_desc.Height != frame->height) {
                    std::wcerr << L"event=d3d12_capture_surface_mismatch width="
                               << imported_desc.Width << L" height=" << imported_desc.Height
                               << L" format=" << static_cast<unsigned>(imported_desc.Format) << L"\n";
                    failed = true;
                    break;
                }
                imported_resources.push_back(std::move(imported));
            }
            ComPtr<IMFSample> immediate;
            const auto before = std::chrono::steady_clock::now();
            const bool ok = encoder.encode_frame(frame->texture.Get(), frame->pts, immediate,
                                                  std::move(frame->surface_lease),
                                                  frame->is_duplicate);
            const auto elapsed = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - before).count());
            submit_us += elapsed;
            submit_max_us = (std::max)(submit_max_us, elapsed);
            if (!ok) { failed = true; break; }
            ++submitted;
            if (immediate) account_output(immediate.Get(), outputs, encoded_bytes,
                                          first_seen, first_prefix, first_pts);
        }
        sr::VideoEncoder::AsyncEncodedOutput output;
        while (encoder.try_pop_async_output(output)) {
            account_output(output.sample.Get(), outputs, encoded_bytes,
                           first_seen, first_prefix, first_pts);
        }
        if (encoder.async_worker_failed()) { failed = true; break; }
    }

    capture.stop();
    std::vector<sr::VideoEncoder::AsyncEncodedOutput> drained;
    const bool drain_ok = encoder.flush(drained);
    for (auto& output : drained) account_output(output.sample.Get(), outputs, encoded_bytes,
                                               first_seen, first_prefix, first_pts);
    const auto elapsed_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count());
    const auto pool = capture.nv12_surface_pool_snapshot();
    const auto diagnostics = encoder.diagnostics_snapshot();
    std::wcout << L"event=gpu_resident_capture_mf_result"
               << L" requested_width=" << resolution.width << L" requested_height=" << resolution.height
               << L" actual_capture_width=" << capture.width() << L" actual_capture_height=" << capture.height()
               << L" fps=" << fps << L" elapsed_ms=" << elapsed_ms
               << L" captured=" << capture.frames_captured() << L" capture_drops=" << capture.frames_dropped()
               << L" queue_drops=" << capture.queue_drops() << L" queue_high_water=" << frames.high_watermark()
               << L" submitted=" << submitted << L" outputs=" << outputs
               << L" output_bytes=" << encoded_bytes
               << L" output_fps=" << (elapsed_ms ? outputs * 1000 / elapsed_ms : 0)
               << L" submit_avg_us=" << (submitted ? submit_us / submitted : 0)
               << L" submit_max_us=" << submit_max_us
               << L" surface_leased_high_water=" << pool.leased_high_water
               << L" surface_capacity=" << pool.capacity
               << L" encoder_pending_high_water=" << diagnostics.pending_inputs_high_watermark
               << L" encoder_queue_high_water=" << diagnostics.input_queue_high_watermark
               << L" output_queue_high_water=" << diagnostics.async_output_queue_high_watermark
               << L" d3d12_interop=" << (d3d12_interop ? 1 : 0)
               << L" d3d12_imported_capture_surfaces=" << imported_resources.size()
               << L" first_output_pts_100ns=" << first_pts
               << L" first_output_prefix_hex=" << (first_prefix.empty() ? L"none" : first_prefix)
               << L" drain_ok=" << (drain_ok ? 1 : 0)
               << L" failed=" << (failed ? 1 : 0) << L"\n";
    encoder.shutdown();
    return failed || !drain_ok || submitted == 0 || outputs == 0 ? 9 : 0;
}
