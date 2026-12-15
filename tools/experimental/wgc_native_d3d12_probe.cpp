#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <wrl/client.h>

#include <chrono>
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
                      int64_t pts, std::shared_ptr<sr::TextureSurfaceLease> lease)
        : texture_(std::move(texture)), width_(width), height_(height), pts_(pts),
          lease_(std::move(lease)) {}

    void* GetY() const override { return nullptr; }
    void* GetUV() const override { return nullptr; }
    size_t GetLinesizeY() const override { return 0; }
    size_t GetLinesizeUV() const override { return 0; }
    uint32_t GetWidth() const override { return width_; }
    uint32_t GetHeight() const override { return height_; }
    ID3D12Resource* GetD3D12Texture() const override { return texture_.Get(); }
    int64_t pts() const noexcept { return pts_; }

private:
    ComPtr<ID3D12Resource> texture_;
    uint32_t width_;
    uint32_t height_;
    int64_t pts_;
    std::shared_ptr<sr::TextureSurfaceLease> lease_;
};

void wait_for_d3d11_producer(ID3D11DeviceContext* context, ID3D11Query* query) {
    context->End(query);
    context->Flush();
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    BOOL complete = FALSE;
    while (std::chrono::steady_clock::now() < deadline) {
        const HRESULT hr = context->GetData(query, &complete, sizeof(complete), 0);
        if (hr == S_OK && complete) return;
        if (FAILED(hr)) throw std::runtime_error("D3D11 producer query failed");
        Sleep(1);
    }
    throw std::runtime_error("timed out waiting for WGC NV12 conversion");
}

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
    if (argc != 2) {
        std::wcerr << L"Usage: wgc_native_d3d12_probe.exe <output.h264>\n";
        return 2;
    }
    const std::wstring output_path = argv[1];
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 3;
    const HRESULT mf_hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(mf_hr)) { CoUninitialize(); return 4; }

    int exit_code = 1;
    try {
        sr::ProbeResult hardware{};
        if (!sr::EncoderProbe::run(hardware)) throw std::runtime_error("D3D11 device probe failed");
        ComPtr<IDXGIDevice> dxgi_device;
        ComPtr<IDXGIAdapter> adapter;
        ThrowIfFailed(hardware.d3d_device.As(&dxgi_device));
        ThrowIfFailed(dxgi_device->GetAdapter(&adapter));
        ComPtr<ID3D12Device> d3d12_device;
        ThrowIfFailed(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                                        IID_PPV_ARGS(&d3d12_device)));

        constexpr uint32_t fps = 30;
        constexpr uint32_t frame_limit = 180;
        sr::FrameQueue frames;
        sr::CaptureEngine capture;
        if (!capture.initialize(hardware.d3d_device.Get(), hardware.d3d_context.Get(), &frames,
                sr::kHighQualityRecordingResolution, fps, true)) {
            throw std::runtime_error("could not initialize WGC with shareable NV12 output");
        }
        const uint32_t width = capture.width();
        const uint32_t height = capture.height();

        auto encoder = CreateH264Encoder(d3d12_device, EncoderConfiguration{
            .width = width, .height = height,
            .fps = {.numerator = fps, .denominator = 1},
            .keyFrameInterval = fps * 2, .bFramesCount = 0,
            .maxReferenceFrameCount = 2,
        });
        D3D11_QUERY_DESC query_desc{D3D11_QUERY_EVENT, 0};
        ComPtr<ID3D11Query> producer_query;
        ThrowIfFailed(hardware.d3d_device->CreateQuery(&query_desc, &producer_query));
        std::unordered_map<ID3D11Texture2D*, ComPtr<ID3D12Resource>> imported_pool;
        std::ofstream output(output_path, std::ios::binary | std::ios::trunc);
        if (!output) throw std::runtime_error("could not create H.264 output file");
        if (!capture.start()) throw std::runtime_error("WGC capture failed to start");

        uint32_t submitted = 0;
        uint32_t encoded = 0;
        uint64_t encoded_bytes = 0;
        const auto started_at = std::chrono::steady_clock::now();
        const auto deadline = std::chrono::steady_clock::now() + 30s;
        while (submitted < frame_limit && std::chrono::steady_clock::now() < deadline) {
            auto frame = frames.wait_pop(250ms);
            if (!frame || !frame->texture) continue;
            wait_for_d3d11_producer(hardware.d3d_context.Get(), producer_query.Get());

            auto it = imported_pool.find(frame->texture.Get());
            if (it == imported_pool.end()) {
                auto imported = import_shared_texture(frame->texture.Get(), d3d12_device.Get(),
                                                      frame->width, frame->height);
                it = imported_pool.emplace(frame->texture.Get(), std::move(imported)).first;
            }
            auto input = std::make_shared<CapturedNv12Frame>(
                it->second, frame->width, frame->height, frame->pts,
                std::move(frame->surface_lease));
            encoder->PushFrame(input);
            if (!encoder->StartEncodingPushedFrame()) {
                throw std::runtime_error("native D3D12 encoder did not schedule captured frame");
            }
            EncodedFrame encoded_frame;
            if (!encoder->WaitForEncodedFrame(encoded_frame) || encoded_frame.encodedData.empty()) {
                throw std::runtime_error("native D3D12 encoder returned no captured frame");
            }
            output.write(reinterpret_cast<const char*>(encoded_frame.encodedData.data()),
                         static_cast<std::streamsize>(encoded_frame.encodedData.size()));
            if (!output) throw std::runtime_error("could not write encoded frame");
            encoded_bytes += encoded_frame.encodedData.size();
            ++submitted;
            ++encoded;
        }
        capture.stop();
        encoder->Terminate();
        output.close();
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started_at).count();
        std::wcout << L"event=wgc_native_d3d12_result adapter=" << hardware.adapter_name
                   << L" captured=" << capture.frames_captured()
                   << L" submitted=" << submitted << L" encoded=" << encoded
                   << L" encoded_bytes=" << encoded_bytes << L" elapsed_ms=" << elapsed_ms
                   << L" encoded_fps=" << (elapsed_ms > 0 ? encoded * 1000 / elapsed_ms : 0)
                   << L" imported_surfaces=" << imported_pool.size()
                   << L" capture_drops=" << capture.frames_dropped()
                   << L" queue_drops=" << capture.queue_drops()
                   << L" native_d3d12_h264=1 output=" << output_path << L"\n";
        exit_code = submitted == frame_limit && encoded == frame_limit ? 0 : 5;
    } catch (const std::exception& e) {
        std::cerr << "event=wgc_native_d3d12_failed error=" << e.what() << '\n';
    }
    MFShutdown();
    CoUninitialize();
    return exit_code;
}
