#include "encoder/encoder_probe.h"
#include "build_info.h"

#include <d3d11_1.h>
#include <mfapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <stdexcept>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace {
constexpr uint32_t kInputWidth = 1920;
constexpr uint32_t kInputHeight = 1080;
constexpr uint32_t kBatches = 5;
constexpr uint32_t kBlitsPerBatch = 200;
constexpr uint32_t kWarmupBlits = 32;

void check(HRESULT hr, const char* stage) {
    if (FAILED(hr)) throw std::runtime_error(std::string(stage) + " HRESULT=" +
                                            std::to_string(static_cast<uint32_t>(hr)));
}

struct Runtime {
    HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT mf = SUCCEEDED(com) ? MFStartup(MF_VERSION) : E_FAIL;
    ~Runtime() {
        if (SUCCEEDED(mf)) MFShutdown();
        if (SUCCEEDED(com)) CoUninitialize();
    }
};

struct Case {
    const char* name = "";
    uint32_t output_width = 0;
    uint32_t output_height = 0;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11VideoContext> video_context;
    ComPtr<ID3D11Texture2D> output_texture;
    ComPtr<ID3D11VideoProcessorOutputView> output_view;
    std::array<ComPtr<ID3D11Texture2D>, 2> input_textures;
    std::array<ComPtr<ID3D11VideoProcessorInputView>, 2> input_views;
    uint64_t input_view_creation_ns = 0;
};

Case make_case(ID3D11Device* device, ID3D11DeviceContext* context,
               ID3D11VideoDevice* video_device, ID3D11VideoContext* video_context,
               uint32_t output_width, uint32_t output_height) {
    Case c;
    c.output_width = output_width;
    c.output_height = output_height;
    c.name = output_width == kInputWidth && output_height == kInputHeight
        ? "1080p_same_resolution" : "1080p_to_720p_scale";
    c.video_context = video_context;

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
    content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    content.InputWidth = kInputWidth;
    content.InputHeight = kInputHeight;
    content.InputFrameRate = {60, 1};
    content.OutputWidth = output_width;
    content.OutputHeight = output_height;
    content.OutputFrameRate = {60, 1};
    content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    check(video_device->CreateVideoProcessorEnumerator(&content, &c.enumerator),
          "CreateVideoProcessorEnumerator");
    check(video_device->CreateVideoProcessor(c.enumerator.Get(), 0, &c.processor),
          "CreateVideoProcessor");

    D3D11_TEXTURE2D_DESC input_desc{};
    input_desc.Width = kInputWidth;
    input_desc.Height = kInputHeight;
    input_desc.MipLevels = 1;
    input_desc.ArraySize = 1;
    input_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    input_desc.SampleDesc.Count = 1;
    input_desc.Usage = D3D11_USAGE_DEFAULT;
    for (size_t i = 0; i < c.input_textures.size(); ++i) {
        check(device->CreateTexture2D(&input_desc, nullptr, &c.input_textures[i]),
              "CreateTexture2D BGRA");
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view_desc{};
        view_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        const auto started = std::chrono::steady_clock::now();
        check(video_device->CreateVideoProcessorInputView(c.input_textures[i].Get(),
              c.enumerator.Get(), &view_desc, &c.input_views[i]),
              "CreateVideoProcessorInputView");
        c.input_view_creation_ns += static_cast<uint64_t>(std::chrono::duration_cast<
            std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
    }

    D3D11_TEXTURE2D_DESC output_desc{};
    output_desc.Width = output_width;
    output_desc.Height = output_height;
    output_desc.MipLevels = 1;
    output_desc.ArraySize = 1;
    output_desc.Format = DXGI_FORMAT_NV12;
    output_desc.SampleDesc.Count = 1;
    output_desc.Usage = D3D11_USAGE_DEFAULT;
    output_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
    check(device->CreateTexture2D(&output_desc, nullptr, &c.output_texture),
          "CreateTexture2D NV12");
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out_desc{};
    out_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    check(video_device->CreateVideoProcessorOutputView(c.output_texture.Get(),
          c.enumerator.Get(), &out_desc, &c.output_view),
          "CreateVideoProcessorOutputView");
    (void)context;
    return c;
}

__declspec(noinline) ID3D11VideoProcessorInputView* cached_view_lookup(
    ID3D11Texture2D* texture,
    const std::array<ComPtr<ID3D11Texture2D>, 2>& textures,
    const std::array<ComPtr<ID3D11VideoProcessorInputView>, 2>& views) noexcept {
    for (size_t i = 0; i < textures.size(); ++i) {
        if (textures[i].Get() == texture) return views[i].Get();
    }
    return nullptr;
}

void measure_cache_hits(const Case& c) {
    constexpr uint32_t kLookups = 500'000;
    uintptr_t checksum = 0;
    const auto started = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < kLookups; ++i) {
        auto* view = cached_view_lookup(c.input_textures[i & 1].Get(),
                                        c.input_textures, c.input_views);
        checksum ^= reinterpret_cast<uintptr_t>(view) + i;
    }
    const uint64_t elapsed_ns = static_cast<uint64_t>(std::chrono::duration_cast<
        std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
    std::printf("event=input_view_cache case=%s entries=2 hits=%u misses=0 lookups=%u total_ns=%llu ns_per_lookup=%.3f checksum=%llu input_view_create_total_ns=%llu\n",
        c.name, kLookups, kLookups, static_cast<unsigned long long>(elapsed_ns),
        static_cast<double>(elapsed_ns) / kLookups,
        static_cast<unsigned long long>(checksum),
        static_cast<unsigned long long>(c.input_view_creation_ns));
}

void measure_batch(Case& c, ID3D11DeviceContext* context, uint32_t batch_index) {
    std::vector<uint64_t> cpu_call_ns;
    cpu_call_ns.reserve(kBlitsPerBatch);
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    uint64_t submit_total_ns = 0;
    for (uint32_t i = 0; i < kBlitsPerBatch; ++i) {
        stream.pInputSurface = c.input_views[(i + batch_index) & 1].Get();
        const auto started = std::chrono::steady_clock::now();
        const HRESULT hr = c.video_context->VideoProcessorBlt(c.processor.Get(),
            c.output_view.Get(), 0, 1, &stream);
        const uint64_t elapsed = static_cast<uint64_t>(std::chrono::duration_cast<
            std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
        check(hr, "VideoProcessorBlt");
        cpu_call_ns.push_back(elapsed);
        submit_total_ns += elapsed;
    }
    context->Flush();
    std::sort(cpu_call_ns.begin(), cpu_call_ns.end());
    const uint64_t cpu_median_ns = cpu_call_ns[cpu_call_ns.size() / 2];
    const uint64_t cpu_p95_ns = cpu_call_ns[(cpu_call_ns.size() * 95) / 100];
    std::printf("event=video_processor_batch case=%s batch=%u blits=%u cpu_submit_total_ms=%.6f cpu_submit_avg_us=%.3f cpu_submit_median_us=%.3f cpu_submit_p95_us=%.3f gpu_execution_time=unmeasured\n",
        c.name, batch_index, kBlitsPerBatch,
        static_cast<double>(submit_total_ns) / 1'000'000.0,
        static_cast<double>(submit_total_ns) / kBlitsPerBatch / 1000.0,
        static_cast<double>(cpu_median_ns) / 1000.0,
        static_cast<double>(cpu_p95_ns) / 1000.0);
}

void run_case(Case& c, ID3D11DeviceContext* context) {
    measure_cache_hits(c);
    // Warm the processor and its resource path before collecting timed batches.
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = c.input_views[0].Get();
    for (uint32_t i = 0; i < kWarmupBlits; ++i) {
        check(c.video_context->VideoProcessorBlt(c.processor.Get(), c.output_view.Get(),
              0, 1, &stream), "VideoProcessorBlt warmup");
    }
    context->Flush();
    for (uint32_t batch = 0; batch < kBatches; ++batch) {
        measure_batch(c, context, batch);
    }
}
} // namespace

int wmain() {
    std::printf("event=build commit=%ls tree=%ls compiler=%ls configuration=%ls sdk=%ls arch=%ls\n",
        SR_BUILD_COMMIT, SR_BUILD_TREE_STATE, SR_BUILD_COMPILER_TOKEN,
        SR_BUILD_CONFIGURATION, SR_WINDOWS_SDK, SR_BUILD_ARCH);
    Runtime runtime;
    if (FAILED(runtime.com) || FAILED(runtime.mf)) {
        std::fprintf(stderr, "event=runtime_failed com=0x%08X mf=0x%08X\n",
            static_cast<unsigned>(runtime.com), static_cast<unsigned>(runtime.mf));
        return 2;
    }
    sr::ProbeResult probe;
    if (!sr::EncoderProbe::run(probe)) return 3;
    std::printf("event=adapter name=%ls\n", probe.adapter_name.c_str());
    ComPtr<ID3D11VideoDevice> video_device;
    ComPtr<ID3D11VideoContext> video_context;
    check(probe.d3d_device.As(&video_device), "QueryInterface video device");
    check(probe.d3d_context.As(&video_context), "QueryInterface video context");
    std::array<Case, 2> cases{
        make_case(probe.d3d_device.Get(), probe.d3d_context.Get(), video_device.Get(),
                  video_context.Get(), kInputWidth, kInputHeight),
        make_case(probe.d3d_device.Get(), probe.d3d_context.Get(), video_device.Get(),
                  video_context.Get(), 1280, 720)
    };
    try {
        for (auto& c : cases) run_case(c, probe.d3d_context.Get());
    } catch (const std::exception& e) {
        std::fprintf(stderr, "event=probe_failed reason=%s\n", e.what());
        return 4;
    }
    probe.d3d_context->Flush();
    return 0;
}
