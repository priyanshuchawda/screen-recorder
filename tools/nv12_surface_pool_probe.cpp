#include "encoder/encoder_probe.h"
#include "build_info.h"

#include <d3d11_1.h>
#include <dxgi1_4.h>
#include <mfapi.h>
#include <psapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {
constexpr double kMiB = 1024.0 * 1024.0;

struct Runtime {
    HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT mf = SUCCEEDED(com) ? MFStartup(MF_VERSION) : E_FAIL;
    ~Runtime() {
        if (SUCCEEDED(mf)) MFShutdown();
        if (SUCCEEDED(com)) CoUninitialize();
    }
    bool ok() const { return SUCCEEDED(com) && SUCCEEDED(mf); }
};

struct MemorySnapshot {
    SIZE_T private_bytes = 0;
    SIZE_T working_set = 0;
    ULONGLONG local_usage = 0;
    ULONGLONG nonlocal_usage = 0;
    HRESULT local_hr = E_NOINTERFACE;
    HRESULT nonlocal_hr = E_NOINTERFACE;
};

MemorySnapshot snapshot_memory(IDXGIAdapter* adapter) {
    MemorySnapshot out{};
    PROCESS_MEMORY_COUNTERS_EX process{};
    process.cb = sizeof(process);
    if (GetProcessMemoryInfo(GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&process), sizeof(process))) {
        out.private_bytes = process.PrivateUsage;
        out.working_set = process.WorkingSetSize;
    }
    ComPtr<IDXGIAdapter3> adapter3;
    if (adapter && SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(&adapter3)))) {
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        out.local_hr = adapter3->QueryVideoMemoryInfo(
            0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
        if (SUCCEEDED(out.local_hr)) out.local_usage = info.CurrentUsage;
        info = {};
        out.nonlocal_hr = adapter3->QueryVideoMemoryInfo(
            0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &info);
        if (SUCCEEDED(out.nonlocal_hr)) out.nonlocal_usage = info.CurrentUsage;
    }
    return out;
}

void print_memory(const char* event, const char* label, const MemorySnapshot& m) {
    std::printf("event=%s label=%s private_mib=%.3f working_set_mib=%.3f local_dxgi_mib=%.3f local_hr=0x%08X nonlocal_dxgi_mib=%.3f nonlocal_hr=0x%08X\n",
        event, label, m.private_bytes / kMiB, m.working_set / kMiB,
        m.local_usage / kMiB, static_cast<unsigned>(m.local_hr),
        m.nonlocal_usage / kMiB, static_cast<unsigned>(m.nonlocal_hr));
}

struct Surface {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11VideoProcessorOutputView> view;
};

struct Timing {
    uint64_t texture_total_us = 0;
    uint64_t view_total_us = 0;
    uint64_t texture_max_us = 0;
    uint64_t view_max_us = 0;
    size_t texture_count = 0;
    size_t view_count = 0;
};

HRESULT add_textures(ID3D11Device* device, uint32_t width, uint32_t height,
                     size_t count, std::vector<Surface>& surfaces, Timing& timing) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
    for (size_t i = 0; i < count; ++i) {
        Surface surface;
        auto start = std::chrono::steady_clock::now();
        HRESULT hr = device->CreateTexture2D(&td, nullptr, &surface.texture);
        auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start).count();
        if (FAILED(hr)) return hr;
        ++timing.texture_count;
        timing.texture_total_us += static_cast<uint64_t>(elapsed);
        timing.texture_max_us = (std::max)(timing.texture_max_us, static_cast<uint64_t>(elapsed));

        surfaces.push_back(std::move(surface));
    }
    return S_OK;
}

HRESULT add_views(ID3D11VideoDevice* video_device,
                  ID3D11VideoProcessorEnumerator* enumerator,
                  size_t begin, std::vector<Surface>& surfaces, Timing& timing) {
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC vd{};
    vd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    for (size_t i = begin; i < surfaces.size(); ++i) {
        const auto start = std::chrono::steady_clock::now();
        const HRESULT hr = video_device->CreateVideoProcessorOutputView(
            surfaces[i].texture.Get(), enumerator, &vd, &surfaces[i].view);
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start).count();
        if (FAILED(hr)) return hr;
        ++timing.view_count;
        timing.view_total_us += static_cast<uint64_t>(elapsed);
        timing.view_max_us = (std::max)(timing.view_max_us, static_cast<uint64_t>(elapsed));
    }
    return S_OK;
}

HRESULT create_video_processor(ID3D11Device* device, uint32_t width, uint32_t height,
    ComPtr<ID3D11VideoDevice>& video_device,
    ComPtr<ID3D11VideoContext>& video_context,
    ComPtr<ID3D11VideoProcessorEnumerator>& enumerator,
    ComPtr<ID3D11VideoProcessor>& processor,
    ComPtr<ID3D11DeviceContext>& context) {
    HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&video_device));
    if (FAILED(hr)) return hr;
    device->GetImmediateContext(&context);
    if (!context) return E_FAIL;
    hr = context->QueryInterface(IID_PPV_ARGS(&video_context));
    if (FAILED(hr)) return hr;
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = width;
    desc.InputHeight = height;
    desc.OutputWidth = width;
    desc.OutputHeight = height;
    desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    hr = video_device->CreateVideoProcessorEnumerator(&desc, &enumerator);
    if (FAILED(hr)) return hr;
    return video_device->CreateVideoProcessor(enumerator.Get(), 0, &processor);
}

HRESULT touch_surfaces(ID3D11Device* device, ID3D11DeviceContext* context,
    ID3D11VideoDevice* video_device, ID3D11VideoContext* video_context,
    ID3D11VideoProcessor* processor, ID3D11VideoProcessorEnumerator* enumerator,
    uint32_t width, uint32_t height, std::vector<Surface>& surfaces,
    size_t begin, uint64_t& conversion_us) {
    if (begin >= surfaces.size()) return S_OK;
    D3D11_TEXTURE2D_DESC input_desc{};
    input_desc.Width = width;
    input_desc.Height = height;
    input_desc.MipLevels = 1;
    input_desc.ArraySize = 1;
    input_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    input_desc.SampleDesc.Count = 1;
    input_desc.Usage = D3D11_USAGE_DEFAULT;
    // D3D11 permits DEFAULT-usage video-processor inputs with BindFlags=0;
    // this avoids requesting shader access that the capture path does not use.
    input_desc.BindFlags = 0;
    ComPtr<ID3D11Texture2D> input;
    HRESULT hr = device->CreateTexture2D(&input_desc, nullptr, &input);
    if (FAILED(hr)) {
        std::printf("event=surface_touch_failed stage=create_input_texture hr=0x%08X\n", static_cast<unsigned>(hr));
        return hr;
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC input_view_desc{};
    input_view_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorInputView> input_view;
    hr = video_device->CreateVideoProcessorInputView(
        input.Get(), enumerator, &input_view_desc, &input_view);
    if (FAILED(hr)) {
        std::printf("event=surface_touch_failed stage=create_input_view hr=0x%08X\n", static_cast<unsigned>(hr));
        return hr;
    }
    D3D11_QUERY_DESC query_desc{ D3D11_QUERY_EVENT, 0 };
    ComPtr<ID3D11Query> query;
    hr = device->CreateQuery(&query_desc, &query);
    if (FAILED(hr)) {
        std::printf("event=surface_touch_failed stage=create_event_query hr=0x%08X\n", static_cast<unsigned>(hr));
        return hr;
    }

    const auto start = std::chrono::steady_clock::now();
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = input_view.Get();
    for (size_t i = begin; i < surfaces.size(); ++i) {
        hr = video_context->VideoProcessorBlt(processor, surfaces[i].view.Get(), 0, 1, &stream);
        if (FAILED(hr)) {
            std::printf("event=surface_touch_failed stage=video_processor_blt index=%zu hr=0x%08X\n",
                i, static_cast<unsigned>(hr));
            return hr;
        }
    }
    context->End(query.Get());
    context->Flush();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    BOOL complete = FALSE;
    while ((hr = context->GetData(query.Get(), &complete, sizeof(complete),
                                  D3D11_ASYNC_GETDATA_DONOTFLUSH)) == S_FALSE) {
        if (std::chrono::steady_clock::now() >= deadline) return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (FAILED(hr) || !complete) return FAILED(hr) ? hr : E_FAIL;
    conversion_us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start).count());
    return S_OK;
}

bool run_resolution(ID3D11Device* device, IDXGIAdapter* adapter,
                    uint32_t width, uint32_t height, size_t capacity, bool staged_growth) {
    ComPtr<ID3D11VideoDevice> video_device;
    ComPtr<ID3D11VideoContext> video_context;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11DeviceContext> context;
    HRESULT hr = create_video_processor(device, width, height, video_device,
        video_context, enumerator, processor, context);
    if (FAILED(hr)) {
        std::printf("event=resolution_failed width=%u height=%u hr=0x%08X\n",
                    width, height, static_cast<unsigned>(hr));
        return false;
    }
    std::printf("event=resolution_begin width=%u height=%u unpadded_nv12_mib=%.3f\n",
                width, height, static_cast<double>(width) * height * 1.5 / kMiB);
    print_memory("memory", "baseline", snapshot_memory(adapter));

    std::vector<Surface> growable;
    growable.reserve(18);
    Timing texture_timing{}, view_timing{};
    const auto allocation_started = std::chrono::steady_clock::now();
    if (staged_growth) {
        for (const size_t batch : {8u, 4u, 6u}) {
            if (growable.size() >= capacity) break;
            const size_t add = (std::min)(batch, capacity - growable.size());
            const size_t view_begin = growable.size();
            hr = add_textures(device, width, height, add, growable, texture_timing);
            if (FAILED(hr)) break;
            char label[32]{};
            std::snprintf(label, sizeof(label), "textures_after_%zu", growable.size());
            print_memory("memory", label, snapshot_memory(adapter));
            hr = add_views(video_device.Get(), enumerator.Get(), view_begin, growable, view_timing);
            if (FAILED(hr)) break;
            std::snprintf(label, sizeof(label), "views_after_%zu", growable.size());
            print_memory("memory", label, snapshot_memory(adapter));
            uint64_t gpu_conversion_us = 0;
            hr = touch_surfaces(device, context.Get(), video_device.Get(), video_context.Get(),
                processor.Get(), enumerator.Get(), width, height, growable, view_begin,
                gpu_conversion_us);
            if (FAILED(hr)) break;
            std::snprintf(label, sizeof(label), "gpu_touched_%zu", growable.size());
            print_memory("memory", label, snapshot_memory(adapter));
            std::printf("event=surface_touch count=%zu gpu_conversion_and_wait_us=%llu\n",
                growable.size() - view_begin, static_cast<unsigned long long>(gpu_conversion_us));
        }
    } else {
        hr = add_textures(device, width, height, capacity, growable, texture_timing);
        if (SUCCEEDED(hr)) {
            print_memory("memory", "after_textures", snapshot_memory(adapter));
            hr = add_views(video_device.Get(), enumerator.Get(), 0, growable, view_timing);
        }
        if (SUCCEEDED(hr)) {
            print_memory("memory", "after_views", snapshot_memory(adapter));
            uint64_t gpu_conversion_us = 0;
            hr = touch_surfaces(device, context.Get(), video_device.Get(), video_context.Get(),
                processor.Get(), enumerator.Get(), width, height, growable, 0, gpu_conversion_us);
            if (SUCCEEDED(hr)) {
                print_memory("memory", "after_gpu_touch", snapshot_memory(adapter));
                std::printf("event=surface_touch count=%zu gpu_conversion_and_wait_us=%llu\n",
                    growable.size(), static_cast<unsigned long long>(gpu_conversion_us));
            }
        }
    }
    if (FAILED(hr)) {
        std::printf("event=allocation_failed hr=0x%08X created=%zu\n",
                    static_cast<unsigned>(hr), growable.size());
        return false;
    }
    const auto total_elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - allocation_started).count();
    std::printf("event=allocation_timing mode=%s capacity=%zu created=%zu texture_total_us=%llu texture_avg_us=%.3f texture_max_us=%llu view_total_us=%llu view_avg_us=%.3f view_max_us=%llu total_wall_us=%lld theoretical_payload_mib=%.3f\n",
        staged_growth ? "growable_staged_8_12_18" : "fixed", capacity, growable.size(),
        static_cast<unsigned long long>(texture_timing.texture_total_us),
        texture_timing.texture_count ? static_cast<double>(texture_timing.texture_total_us) / texture_timing.texture_count : 0.0,
        static_cast<unsigned long long>(texture_timing.texture_max_us),
        static_cast<unsigned long long>(view_timing.view_total_us),
        view_timing.view_count ? static_cast<double>(view_timing.view_total_us) / view_timing.view_count : 0.0,
        static_cast<unsigned long long>(view_timing.view_max_us), static_cast<long long>(total_elapsed),
        static_cast<double>(width) * height * 1.5 * growable.size() / kMiB);
    growable.clear();
    context->Flush();
    print_memory("memory", "after_release_immediate", snapshot_memory(adapter));
    std::this_thread::sleep_for(std::chrono::seconds(2));
    print_memory("memory", "after_release_2s", snapshot_memory(adapter));
    return true;
}
}

int wmain(int argc, wchar_t** argv) {
    std::printf("event=build commit=%ls tree=%ls compiler=%ls configuration=%ls sdk=%ls arch=%ls\n",
        SR_BUILD_COMMIT, SR_BUILD_TREE_STATE, SR_BUILD_COMPILER_TOKEN,
        SR_BUILD_CONFIGURATION, SR_WINDOWS_SDK, SR_BUILD_ARCH);
    Runtime runtime;
    if (!runtime.ok()) {
        std::fprintf(stderr, "runtime initialization failed com=0x%08X mf=0x%08X\n",
            static_cast<unsigned>(runtime.com), static_cast<unsigned>(runtime.mf));
        return 2;
    }
    sr::ProbeResult probe;
    if (!sr::EncoderProbe::run(probe)) return 3;
    std::printf("event=adapter name=%ls\n", probe.adapter_name.c_str());
    uint32_t width = 1280, height = 720;
    size_t capacity = 18;
    bool staged_growth = false;
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], L"--width") == 0 && i + 1 < argc) width = wcstoul(argv[++i], nullptr, 10);
        else if (wcscmp(argv[i], L"--height") == 0 && i + 1 < argc) height = wcstoul(argv[++i], nullptr, 10);
        else if (wcscmp(argv[i], L"--capacity") == 0 && i + 1 < argc) capacity = wcstoul(argv[++i], nullptr, 10);
        else if (wcscmp(argv[i], L"--staged-growth") == 0) staged_growth = true;
    }
    if (!((width == 1280 && height == 720) || (width == 1920 && height == 1080)) ||
        capacity < 1 || capacity > 18) {
        std::fprintf(stderr, "usage: nv12_surface_pool_probe --width {1280|1920} --height {720|1080} --capacity {1..18} [--staged-growth]\n");
        return 2;
    }
    const bool ok = run_resolution(probe.d3d_device.Get(), probe.adapter.Get(),
                                   width, height, capacity, staged_growth);
    probe.d3d_context->Flush();
    probe.dxgi_device_manager.Reset();
    probe.d3d_context.Reset();
    probe.d3d_device.Reset();
    probe.adapter.Reset();
    return ok ? 0 : 4;
}

