#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <wrl/client.h>

#include <chrono>
#include <algorithm>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include "EncoderAPI.h"
#include "Utils.h"
#include "capture/capture_engine.h"
#include "encoder/encoder_probe.h"
#include "utils/render_frame.h"

using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;
using namespace DX12VideoEncoding;

namespace {
class CapturedNv12Frame final : public IRawFrameData {
public:
    CapturedNv12Frame(ComPtr<ID3D12Resource> texture, uint32_t width, uint32_t height,
                      int64_t pts, ComPtr<ID3D12Fence> producer_fence,
                      uint64_t producer_fence_value,
                      std::shared_ptr<sr::TextureSurfaceLease> lease)
        : texture_(std::move(texture)), width_(width), height_(height), pts_(pts),
          producer_fence_(std::move(producer_fence)), producer_fence_value_(producer_fence_value),
          lease_(std::move(lease)) {}

    void* GetY() const override { return nullptr; }
    void* GetUV() const override { return nullptr; }
    size_t GetLinesizeY() const override { return 0; }
    size_t GetLinesizeUV() const override { return 0; }
    uint32_t GetWidth() const override { return width_; }
    uint32_t GetHeight() const override { return height_; }
    ID3D12Resource* GetD3D12Texture() const override { return texture_.Get(); }
    ID3D12Fence* GetD3D12ProducerFence() const override { return producer_fence_.Get(); }
    UINT64 GetD3D12ProducerFenceValue() const override { return producer_fence_value_; }
    int64_t pts() const noexcept { return pts_; }

private:
    ComPtr<ID3D12Resource> texture_;
    uint32_t width_;
    uint32_t height_;
    int64_t pts_;
    ComPtr<ID3D12Fence> producer_fence_;
    uint64_t producer_fence_value_;
    std::shared_ptr<sr::TextureSurfaceLease> lease_;
};

struct StageTime {
    uint64_t total_us = 0;
    uint64_t max_us = 0;
    void add(std::chrono::steady_clock::duration elapsed) {
        const auto us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
        total_us += us;
        max_us = (std::max)(max_us, us);
    }
};

ComPtr<ID3D12Resource> import_shared_texture(ID3D11Texture2D* texture,
                                             ID3D12Device* device,
                                             uint32_t width,
                                             uint32_t height) {
    ComPtr<IDXGIResource1> dxgi_resource;
    ThrowIfFailed(texture->QueryInterface(IID_PPV_ARGS(&dxgi_resource)));
    HANDLE handle = nullptr;
    ThrowIfFailed(dxgi_resource->CreateSharedHandle(
        nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
        nullptr, &handle));
    ComPtr<ID3D12Resource> imported;
    const HRESULT open_hr = device->OpenSharedHandle(handle, IID_PPV_ARGS(&imported));
    CloseHandle(handle);
    ThrowIfFailed(open_hr);
    const auto desc = imported->GetDesc();
    if (desc.Format != DXGI_FORMAT_NV12 || desc.Width != width || desc.Height != height) {
        throw std::runtime_error("imported WGC surface has unexpected dimensions or format");
    }
    return imported;
}
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2 || argc > 5) {
        std::wcerr << L"Usage: wgc_native_d3d12_probe.exe <output.h264> [frame-count] [target-fps] [async-depth]\n";
        return 2;
    }
    const std::wstring output_path = argv[1];
    uint32_t frame_limit = 180;
    if (argc >= 3) {
        wchar_t* end = nullptr;
        const unsigned long requested = std::wcstoul(argv[2], &end, 10);
        if (!end || *end != L'\0' || requested == 0 || requested > 3000) return 2;
        frame_limit = static_cast<uint32_t>(requested);
    }
    uint32_t target_fps = 30;
    if (argc >= 4) {
        wchar_t* end = nullptr;
        const unsigned long requested = std::wcstoul(argv[3], &end, 10);
        if (!end || *end != L'\0' || requested < 15 || requested > 60) return 2;
        target_fps = static_cast<uint32_t>(requested);
    }
    uint32_t async_depth = kNativeEncoderFrameSlotCount;
    if (argc >= 5) {
        wchar_t* end = nullptr;
        const unsigned long requested = std::wcstoul(argv[4], &end, 10);
        if (!end || *end != L'\0' || requested < 1 || requested > kNativeEncoderFrameSlotCount) return 2;
        async_depth = static_cast<uint32_t>(requested);
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 3;
    const HRESULT mf_hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(mf_hr)) { CoUninitialize(); return 4; }

    int exit_code = 1;
    try {
        SetLogLevel(LogLevel::E_ERROR);
        sr::ProbeResult hardware{};
        if (!sr::EncoderProbe::run(hardware)) throw std::runtime_error("D3D11 device probe failed");
        ComPtr<IDXGIDevice> dxgi_device;
        ComPtr<IDXGIAdapter> adapter;
        ThrowIfFailed(hardware.d3d_device.As(&dxgi_device));
        ThrowIfFailed(dxgi_device->GetAdapter(&adapter));
        ComPtr<ID3D12Device> d3d12_device;
        ThrowIfFailed(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                                        IID_PPV_ARGS(&d3d12_device)));

        sr::FrameQueue frames;
        sr::CaptureEngine capture;
        if (!capture.initialize(hardware.d3d_device.Get(), hardware.d3d_context.Get(), &frames,
                sr::kHighQualityRecordingResolution, target_fps, true)) {
            throw std::runtime_error("could not initialize WGC with shareable NV12 output");
        }
        const uint32_t width = capture.width();
        const uint32_t height = capture.height();

        ComPtr<ID3D12Fence> producer_fence12;
        ThrowIfFailed(d3d12_device->CreateFence(0, D3D12_FENCE_FLAG_SHARED,
                                                IID_PPV_ARGS(&producer_fence12)));
        HANDLE fence_handle = nullptr;
        ThrowIfFailed(d3d12_device->CreateSharedHandle(producer_fence12.Get(), nullptr,
            GENERIC_ALL, nullptr, &fence_handle));
        ComPtr<ID3D11Device5> d3d11_device5;
        ThrowIfFailed(hardware.d3d_device.As(&d3d11_device5));
        ComPtr<ID3D11Fence> producer_fence11;
        const HRESULT open_fence_hr = d3d11_device5->OpenSharedFence(
            fence_handle, IID_PPV_ARGS(&producer_fence11));
        CloseHandle(fence_handle);
        ThrowIfFailed(open_fence_hr);
        if (!capture.configure_experimental_d3d12_producer_fence(producer_fence11.Get()))
            throw std::runtime_error("could not configure asynchronous D3D11/D3D12 fence handoff");

        auto encoder = CreateH264Encoder(d3d12_device, EncoderConfiguration{
            .width = width, .height = height,
            .fps = {.numerator = target_fps, .denominator = 1},
            .keyFrameInterval = target_fps * 2, .bFramesCount = 0,
            .maxReferenceFrameCount = 2,
        });
        std::unordered_map<ID3D11Texture2D*, ComPtr<ID3D12Resource>> imported_pool;
        std::ofstream output(output_path, std::ios::binary | std::ios::trunc);
        if (!output) throw std::runtime_error("could not create H.264 output file");
        if (!capture.start()) throw std::runtime_error("WGC capture failed to start");

        uint32_t submitted = 0;
        uint32_t encoded = 0;
        uint32_t in_flight = 0;
        uint64_t encoded_bytes = 0;
        int64_t first_frame_pts = -1;
        int64_t last_frame_pts = -1;
        std::chrono::steady_clock::time_point first_frame_at{};
        StageTime capture_wait_time, import_time, submit_time, encode_wait_time, write_time;
        auto collect_oldest = [&]() {
            EncodedFrame encoded_frame;
            const auto encode_wait_started = std::chrono::steady_clock::now();
            if (!encoder->WaitForEncodedFrame(encoded_frame) || encoded_frame.encodedData.empty())
                throw std::runtime_error("native D3D12 encoder returned no captured frame");
            encode_wait_time.add(std::chrono::steady_clock::now() - encode_wait_started);
            const auto write_started = std::chrono::steady_clock::now();
            output.write(reinterpret_cast<const char*>(encoded_frame.encodedData.data()),
                         static_cast<std::streamsize>(encoded_frame.encodedData.size()));
            if (!output) throw std::runtime_error("could not write encoded frame");
            write_time.add(std::chrono::steady_clock::now() - write_started);
            encoded_bytes += encoded_frame.encodedData.size();
            ++encoded;
            --in_flight;
        };
        const auto started_at = std::chrono::steady_clock::now();
        const auto deadline = std::chrono::steady_clock::now() + 30s;
        while (submitted < frame_limit && std::chrono::steady_clock::now() < deadline) {
            const auto capture_wait_started = std::chrono::steady_clock::now();
            auto frame = frames.wait_pop(250ms);
            capture_wait_time.add(std::chrono::steady_clock::now() - capture_wait_started);
            if (!frame || !frame->texture) continue;
            // Keep the experiment's queue bounded to two genuinely submitted
            // encoder operations. Reuse a slot only after collecting its fence.
            if (in_flight >= async_depth)
                collect_oldest();
            if (first_frame_pts < 0) {
                first_frame_pts = frame->pts;
                first_frame_at = std::chrono::steady_clock::now();
            }
            last_frame_pts = frame->pts;
            if (frame->producer_fence_value == 0)
                throw std::runtime_error("captured frame is missing its producer fence value");

            const auto import_started = std::chrono::steady_clock::now();
            auto it = imported_pool.find(frame->texture.Get());
            if (it == imported_pool.end()) {
                auto imported = import_shared_texture(frame->texture.Get(), d3d12_device.Get(),
                                                      frame->width, frame->height);
                it = imported_pool.emplace(frame->texture.Get(), std::move(imported)).first;
            }
            import_time.add(std::chrono::steady_clock::now() - import_started);
            auto input = std::make_shared<CapturedNv12Frame>(
                it->second, frame->width, frame->height, frame->pts,
                producer_fence12, frame->producer_fence_value,
                std::move(frame->surface_lease));
            const auto submit_started = std::chrono::steady_clock::now();
            encoder->PushFrame(input);
            if (!encoder->StartEncodingPushedFrame()) {
                throw std::runtime_error("native D3D12 encoder did not schedule captured frame");
            }
            submit_time.add(std::chrono::steady_clock::now() - submit_started);
            ++in_flight;
            ++submitted;
        }
        capture.stop();
        while (in_flight != 0)
            collect_oldest();
        encoder->Terminate();
        output.close();
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started_at).count();
        const int64_t source_span_100ns = last_frame_pts - first_frame_pts;
        const uint64_t source_fps_milli = source_span_100ns > 0 && encoded > 1
            ? static_cast<uint64_t>(encoded - 1) * 10'000'000'000ULL /
                static_cast<uint64_t>(source_span_100ns) : 0;
        const auto startup_ms = first_frame_pts >= 0
            ? std::chrono::duration_cast<std::chrono::milliseconds>(first_frame_at - started_at).count() : 0;
        std::wcout << L"event=wgc_native_d3d12_result adapter=" << hardware.adapter_name
                   << L" captured=" << capture.frames_captured()
                   << L" submitted=" << submitted << L" encoded=" << encoded
                   << L" encoded_bytes=" << encoded_bytes << L" elapsed_ms=" << elapsed_ms
                   << L" encoded_fps=" << (elapsed_ms > 0 ? encoded * 1000 / elapsed_ms : 0)
                   << L" imported_surfaces=" << imported_pool.size()
                   << L" callbacks=" << capture.wgc_frame_arrived_callbacks()
                   << L" acquired=" << capture.wgc_frames_acquired()
                   << L" cadence_rejected=" << capture.cadence_rejections()
                   << L" wgc_min_interval_supported=" << capture.wgc_min_update_interval_supported()
                   << L" wgc_min_interval_applied=" << capture.wgc_min_update_interval_applied()
                   << L" conversion_avg_us=" << (capture.conversion_submission_samples()
                        ? capture.conversion_submission_total_us() / capture.conversion_submission_samples() : 0)
                   << L" conversion_max_us=" << capture.conversion_submission_max_us()
                   << L" capture_wait_avg_us=" << (submitted ? capture_wait_time.total_us / submitted : 0)
                   << L" capture_wait_max_us=" << capture_wait_time.max_us
                   << L" first_frame_latency_ms=" << startup_ms
                   << L" source_pts_span_ms=" << (source_span_100ns / 10'000)
                   << L" source_fps=" << (source_fps_milli / 1000) << L'.'
                   << ((source_fps_milli % 1000) / 10)
                   << L" import_avg_us=" << (submitted ? import_time.total_us / submitted : 0)
                   << L" submit_avg_us=" << (submitted ? submit_time.total_us / submitted : 0)
                   << L" encode_wait_avg_us=" << (submitted ? encode_wait_time.total_us / submitted : 0)
                   << L" encode_wait_max_us=" << encode_wait_time.max_us
                   << L" file_write_avg_us=" << (submitted ? write_time.total_us / submitted : 0)
                   << L" capture_drops=" << capture.frames_dropped()
                   << L" queue_drops=" << capture.queue_drops()
                   << L" target_fps=" << target_fps
                   << L" async_depth=" << async_depth
                   << L" peak_submitted_not_collected=" << encoder->GetAsyncMetrics().peak_submitted_not_collected
                   << L" peak_gpu_fence_pending=" << encoder->GetAsyncMetrics().peak_gpu_fence_pending
                   << L" submits_while_prior_gpu_work_pending=" << encoder->GetAsyncMetrics().submits_while_prior_gpu_work_pending
                   << L" native_d3d12_h264=1 output=" << output_path << L"\n";
        exit_code = submitted == frame_limit && encoded == frame_limit ? 0 : 5;
    } catch (const std::exception& e) {
        std::cerr << "event=wgc_native_d3d12_failed error=" << e.what() << '\n';
    }
    MFShutdown();
    CoUninitialize();
    return exit_code;
}
