// capture_engine.cpp — Windows Graphics Capture + GPU BGRA->NV12 via D3D11 Video Processor
// T010/T011: WGC free-threaded frame pool, BGRA->NV12 conversion, push to BoundedQueue
// T034: Dynamic resolution change detection — GPU scaler maintains fixed 1920x1080 output
//        without resetting the encoder. VP is recreated on resolution change.

// WinRT / WGC includes (kept in .cpp to isolate from header via PIMPL)
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include "capture/capture_engine.h"
#include "capture/wgc_dirty_region_policy.h"
#include "encoder/async_mft_limits.h"
#include "sync/sync_manager.h"
#include "capture/capture_cadence.h"
#include "storage/probe_fault_injection.h"
#include "utils/logging.h"

#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <iterator>

namespace wgc  = winrt::Windows::Graphics::Capture;
namespace wdx  = winrt::Windows::Graphics::DirectX;
namespace wdx3 = winrt::Windows::Graphics::DirectX::Direct3D11;
using Microsoft::WRL::ComPtr;

namespace sr {

// ---------------------------------------------------------------------------
// PIMPL implementation struct: holds all WinRT/D3D objects
// ---------------------------------------------------------------------------
struct CaptureEngineImpl {
    struct PendingCameraLease {
        ComPtr<ID3D11Query> completion;
        ComPtr<IMFMediaBuffer> sample_lease;
    };
    // D3D objects (borrowed — not owned)
    ID3D11Device*        d3d_device  = nullptr;
    ID3D11DeviceContext* d3d_context = nullptr;

    // WinRT device wrapper
    wdx3::IDirect3DDevice winrt_device{ nullptr };

    // WGC objects
    wgc::GraphicsCaptureItem        item      { nullptr };
    wgc::Direct3D11CaptureFramePool frame_pool{ nullptr };
    wgc::GraphicsCaptureSession     session   { nullptr };
    winrt::event_token              frame_token{};

    // D3D11 Video Processor for BGRA->NV12
    winrt::com_ptr<ID3D11VideoDevice>              video_device;
    winrt::com_ptr<ID3D11VideoContext>             video_context;
    winrt::com_ptr<ID3D11VideoProcessorEnumerator> vp_enum;
    winrt::com_ptr<ID3D11VideoProcessor>           vp;
    ComPtr<ID3D11DeviceContext4> producer_context4;
    ComPtr<ID3D11Fence> producer_fence;
    std::shared_ptr<CameraFrameMailbox> camera_frame_mailbox;
    winrt::com_ptr<ID3D11Texture2D> cached_camera_tex;
    winrt::com_ptr<ID3D11VideoProcessorInputView> cached_camera_view;
    UINT max_input_streams = 1;
    UINT max_stream_states = 1;
    UINT camera_bgrx_support = 0;
    bool camera_composition_logged = false;
    bool camera_input_state_logged = false;
    std::deque<PendingCameraLease> pending_camera_leases;
    static constexpr size_t kMaxPendingCameraLeases = 8;
    uint64_t producer_fence_value = 0;
    // Independent surfaces keep WGC from overwriting frames queued for or
    // still being consumed by the asynchronous hardware encoder.
    // Bound every surface that can be leased simultaneously: queued capture
    // frames, the active frame, the retained duplicate frame, four prepared
    // encoder inputs and four inputs owned by the asynchronous MFT.
    static constexpr size_t kNv12TextureCount = FrameQueue::capacity() + 1 + 1 +
        kAsyncMftInputQueueCapacity + kAsyncMftMaxInFlightInputs;
    std::array<winrt::com_ptr<ID3D11Texture2D>, kNv12TextureCount> nv12_tex{};
    std::array<winrt::com_ptr<ID3D11VideoProcessorOutputView>, kNv12TextureCount> vp_out_view{};
    std::array<std::shared_ptr<TextureSurfaceSlot>, kNv12TextureCount> nv12_slots{};
    std::shared_ptr<Nv12SurfacePoolTelemetry> surface_pool_telemetry;
    bool shareable_nv12_surfaces_for_experiment = false;
    uint32_t write_idx_ = 0;

    // Cache VP input views for rotating frame-pool textures (usually 2).
    std::array<winrt::com_ptr<ID3D11Texture2D>, 2>                cached_in_tex{};
    std::array<winrt::com_ptr<ID3D11VideoProcessorInputView>, 2> cached_in_view{};
    uint32_t next_in_cache_slot_ = 0;

    uint32_t vp_width    = 0;  // current VP input width
    uint32_t vp_height   = 0;  // current VP input height
    uint32_t out_width_  = 0;  // fixed output width  (1920 or capture size)
    uint32_t out_height_ = 0;  // fixed output height (1080 or capture size)

    // Back-pointer to parent
    CaptureEngine* parent          = nullptr;
    FrameQueue*    queue           = nullptr;
    int64_t        start_100ns     = 0;   // absolute 100ns at session start
    LARGE_INTEGER  qpc_freq        = {};
    std::atomic<int64_t> capture_interval_100ns{ 333'333 };
    std::atomic<uint32_t> requested_native_fps{ 30 };
    uint32_t applied_native_fps = 0; // WGC callback/session setup thread only.
    CaptureCadence capture_cadence;
    bool min_update_interval_checked = false;
    bool dirty_region_session_property_checked = false;
    bool dirty_region_frame_properties_checked = false;
    bool has_complete_converted_frame = false;
    bool dirty_change_pending = false;
    bool previous_cursor_info_valid = false;
    CURSORINFO previous_cursor_info{};
    int64_t last_converted_capture_pts_100ns = -1;

    void reap_completed_camera_leases() {
        while (!pending_camera_leases.empty()) {
            BOOL complete = FALSE;
            const HRESULT poll_hr = d3d_context->GetData(
                pending_camera_leases.front().completion.Get(), &complete,
                sizeof(complete), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (poll_hr == S_FALSE || (SUCCEEDED(poll_hr) && !complete)) break;
            if (FAILED(poll_hr)) {
                if (poll_hr == DXGI_ERROR_DEVICE_REMOVED ||
                    poll_hr == DXGI_ERROR_DEVICE_RESET) {
                    pending_camera_leases.clear();
                    signal_device_lost();
                }
                break;
            }
            pending_camera_leases.pop_front();
        }
    }

    void drain_camera_leases_for_shutdown() {
        if (pending_camera_leases.empty() || !d3d_context) return;
        d3d_context->Flush();
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::seconds(2);
        while (!pending_camera_leases.empty() &&
               std::chrono::steady_clock::now() < deadline) {
            reap_completed_camera_leases();
            if (pending_camera_leases.empty()) return;
            ComPtr<ID3D11Device> device;
            d3d_context->GetDevice(&device);
            if (!device || FAILED(device->GetDeviceRemovedReason())) {
                pending_camera_leases.clear();
                return;
            }
            Sleep(1);
        }
        if (!pending_camera_leases.empty()) {
            const size_t retained = pending_camera_leases.size();
            // Keep decoder sample leases alive for the process lifetime rather
            // than release a surface the GPU may still be reading. This path is
            // only reached after a two-second GPU drain timeout.
            static auto* quarantine_mutex = new std::mutex();
            static auto* quarantine = new std::vector<PendingCameraLease>();
            {
                std::lock_guard<std::mutex> lock(*quarantine_mutex);
                quarantine->insert(quarantine->end(),
                    std::make_move_iterator(pending_camera_leases.begin()),
                    std::make_move_iterator(pending_camera_leases.end()));
            }
            pending_camera_leases.clear();
            SR_LOG_ERROR(L"event=camera_gpu_lease_shutdown_drain_timeout retained_leases=%zu timeout_ms=2000",
                         retained);
        }
    }

    void apply_min_update_interval(uint32_t fps) {
        if (!session) return;
        fps = (std::max)(1u, fps);
        if (applied_native_fps == fps) return;
        try {
            if (!min_update_interval_checked) {
                const bool supported = winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"MinUpdateInterval");
                parent->wgc_min_update_interval_supported_.store(supported, std::memory_order_relaxed);
                min_update_interval_checked = true;
            }
            if (!parent->wgc_min_update_interval_supported_.load(std::memory_order_relaxed)) {
                parent->wgc_min_update_interval_applied_.store(false, std::memory_order_relaxed);
                applied_native_fps = fps;
                return;
            }
            session.MinUpdateInterval(winrt::Windows::Foundation::TimeSpan{
                10'000'000LL / static_cast<int64_t>(fps)});
            parent->wgc_min_update_interval_applied_.store(true, std::memory_order_relaxed);
            applied_native_fps = fps;
        } catch (const winrt::hresult_error& error) {
            parent->wgc_min_update_interval_applied_.store(false, std::memory_order_relaxed);
            applied_native_fps = fps;
            SR_LOG_WARN(L"WGC MinUpdateInterval unavailable at runtime: 0x%08X; software cadence remains active",
                        error.code().value);
        } catch (...) {
            parent->wgc_min_update_interval_applied_.store(false, std::memory_order_relaxed);
            applied_native_fps = fps;
            SR_LOG_WARN(L"WGC MinUpdateInterval could not be applied; software cadence remains active");
        }
    }

    bool configure_dirty_regions_report_only(bool enabled, bool skip_empty_frames) {
        parent->wgc_dirty_region_report_only_requested_.store(enabled, std::memory_order_relaxed);
        parent->wgc_empty_dirty_region_skip_requested_.store(enabled && skip_empty_frames,
                                                              std::memory_order_relaxed);
        if (!session) {
            parent->wgc_dirty_region_configuration_hresult_.store(E_UNEXPECTED, std::memory_order_relaxed);
            return false;
        }
        try {
            if (!dirty_region_session_property_checked) {
                const bool supported = winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"DirtyRegionMode");
                parent->wgc_dirty_region_session_property_supported_.store(supported, std::memory_order_relaxed);
                dirty_region_session_property_checked = true;
            }
            if (!dirty_region_frame_properties_checked) {
                const bool regions = winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.Direct3D11CaptureFrame", L"DirtyRegions");
                const bool mode = winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.Direct3D11CaptureFrame", L"DirtyRegionMode");
                parent->wgc_dirty_region_frame_properties_supported_.store(
                    regions && mode, std::memory_order_relaxed);
                dirty_region_frame_properties_checked = true;
            }
            if (!enabled) {
                parent->wgc_dirty_region_report_only_applied_.store(false, std::memory_order_relaxed);
                parent->wgc_dirty_region_configuration_hresult_.store(S_OK, std::memory_order_relaxed);
                return true;
            }
            if (!parent->wgc_dirty_region_session_property_supported_.load(std::memory_order_relaxed)) {
                parent->wgc_dirty_region_configuration_hresult_.store(E_NOTIMPL, std::memory_order_relaxed);
                return false;
            }
            session.DirtyRegionMode(wgc::GraphicsCaptureDirtyRegionMode::ReportOnly);
            const bool applied = session.DirtyRegionMode() == wgc::GraphicsCaptureDirtyRegionMode::ReportOnly;
            parent->wgc_dirty_region_report_only_applied_.store(applied, std::memory_order_relaxed);
            parent->wgc_dirty_region_configuration_hresult_.store(applied ? S_OK : E_FAIL,
                                                                   std::memory_order_relaxed);
            return applied;
        } catch (const winrt::hresult_error& error) {
            parent->wgc_dirty_region_report_only_applied_.store(false, std::memory_order_relaxed);
            parent->wgc_dirty_region_configuration_hresult_.store(error.code().value, std::memory_order_relaxed);
            SR_LOG_WARN(L"WGC dirty-region ReportOnly configuration failed: 0x%08X", error.code().value);
            return false;
        } catch (...) {
            parent->wgc_dirty_region_report_only_applied_.store(false, std::memory_order_relaxed);
            parent->wgc_dirty_region_configuration_hresult_.store(E_FAIL, std::memory_order_relaxed);
            return false;
        }
    }

    bool cursor_state_changed() {
        CURSORINFO current{};
        current.cbSize = sizeof(current);
        if (!GetCursorInfo(&current)) {
            parent->wgc_cursor_state_query_failures_.fetch_add(1, std::memory_order_relaxed);
            return true; // Unknown cursor state must conservatively force conversion.
        }
        const bool changed = !previous_cursor_info_valid ||
            current.ptScreenPos.x != previous_cursor_info.ptScreenPos.x ||
            current.ptScreenPos.y != previous_cursor_info.ptScreenPos.y ||
            current.flags != previous_cursor_info.flags || current.hCursor != previous_cursor_info.hCursor;
        previous_cursor_info = current;
        previous_cursor_info_valid = true;
        return changed;
    }

    // -----------------------------------------------------------------------
    // setup_video_processor — create D3D11 VP from in_w x in_h (BGRA) to
    // out_w x out_h (NV12). Handles aspect-ratio-preserving GPU scaling
    // when the source resolution differs from the target.
    bool setup_video_processor(uint32_t in_w, uint32_t in_h,
                               uint32_t out_w, uint32_t out_h) {
        // Release old GPU objects so they can be recreated
        for (auto& view : vp_out_view) { view = nullptr; }
        for (auto& tex  : nv12_tex)    { tex  = nullptr; }
        for (auto& slot : nv12_slots) slot = std::make_shared<TextureSurfaceSlot>(surface_pool_telemetry);
        for (auto& tex  : cached_in_tex)  { tex  = nullptr; }
        for (auto& view : cached_in_view) { view = nullptr; }
        cached_camera_tex = nullptr;
        cached_camera_view = nullptr;
        write_idx_ = 0;
        next_in_cache_slot_ = 0;
        vp.put();          vp          = nullptr;
        vp_enum.put();     vp_enum     = nullptr;

        HRESULT hr;
        if (!video_device) {
            hr = d3d_device->QueryInterface(IID_PPV_ARGS(video_device.put()));
            if (FAILED(hr)) { SR_LOG_ERROR(L"QueryInterface(ID3D11VideoDevice) failed: 0x%08X", hr); return false; }
            hr = d3d_context->QueryInterface(IID_PPV_ARGS(video_context.put()));
            if (FAILED(hr)) { SR_LOG_ERROR(L"QueryInterface(ID3D11VideoContext) failed: 0x%08X", hr); return false; }
        }

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC vpcd{};
        vpcd.InputFrameFormat  = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        vpcd.InputWidth        = in_w;
        vpcd.InputHeight       = in_h;
        vpcd.OutputWidth       = out_w;
        vpcd.OutputHeight      = out_h;
        vpcd.Usage             = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        const wchar_t* frame_rate_descriptor_source = L"zero_initialized";
#ifdef SR_LOCAL_RECORDING_PROBE
        // Diagnostic A/B switch only. Never changes the production recorder.
        // The D3D11 descriptor contains rational input/output rates.
        wchar_t set_rate_descriptor[2]{};
        if (GetEnvironmentVariableW(L"SR_PROBE_SET_VIDEO_PROCESSOR_RATE_DESCRIPTOR",
                                    set_rate_descriptor, _countof(set_rate_descriptor)) == 1 &&
            set_rate_descriptor[0] == L'1' && parent && parent->target_fps() > 0) {
            const UINT fps = parent->target_fps();
            vpcd.InputFrameRate = { fps, 1 };
            vpcd.OutputFrameRate = { fps, 1 };
            frame_rate_descriptor_source = L"probe_target_rate_experiment";
        }
#endif

        hr = video_device->CreateVideoProcessorEnumerator(&vpcd, vp_enum.put());
        if (FAILED(hr)) { SR_LOG_ERROR(L"CreateVideoProcessorEnumerator failed: 0x%08X", hr); return false; }

        hr = video_device->CreateVideoProcessor(vp_enum.get(), 0, vp.put());
        if (FAILED(hr)) { SR_LOG_ERROR(L"CreateVideoProcessor failed: 0x%08X", hr); return false; }

        D3D11_VIDEO_PROCESSOR_CAPS processor_caps{};
        const HRESULT caps_hr = vp_enum->GetVideoProcessorCaps(&processor_caps);
        max_input_streams = SUCCEEDED(caps_hr) ? processor_caps.MaxInputStreams : 1;
        max_stream_states = SUCCEEDED(caps_hr) ? processor_caps.MaxStreamStates : 1;
        UINT bgra_support = 0;
        UINT nv12_support = 0;
        (void)vp_enum->CheckVideoProcessorFormat(
            DXGI_FORMAT_B8G8R8X8_UNORM, &camera_bgrx_support);
        const HRESULT bgra_hr = vp_enum->CheckVideoProcessorFormat(
            DXGI_FORMAT_B8G8R8A8_UNORM, &bgra_support);
        const HRESULT nv12_hr = vp_enum->CheckVideoProcessorFormat(
            DXGI_FORMAT_NV12, &nv12_support);
        winrt::com_ptr<ID3D11VideoProcessorEnumerator1> vp_enum1;
        const HRESULT enum1_hr = vp_enum->QueryInterface(IID_PPV_ARGS(vp_enum1.put()));
        BOOL bgra_to_nv12_full_p709 = FALSE;
        HRESULT conversion_hr = E_NOINTERFACE;
        if (SUCCEEDED(enum1_hr)) {
            conversion_hr = vp_enum1->CheckVideoProcessorFormatConversion(
                DXGI_FORMAT_B8G8R8A8_UNORM,
                DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
                DXGI_FORMAT_NV12,
                DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709,
                &bgra_to_nv12_full_p709);
        }
        SR_LOG_INFO(L"event=hardware_video_processor input_width=%u input_height=%u output_width=%u output_height=%u input_fps_num=%u input_fps_den=%u output_fps_num=%u output_fps_den=%u frame_rate_descriptor_source=%s frame_format=progressive usage=playback_normal rate_conversion_index=0 caps_hr=0x%08X device_caps=0x%08X feature_caps=0x%08X filter_caps=0x%08X input_format_caps=0x%08X auto_stream_caps=0x%08X stereo_caps=0x%08X rate_conversion_caps_count=%u max_input_streams=%u max_stream_states=%u bgra_check_hr=0x%08X bgra_support=0x%08X nv12_check_hr=0x%08X nv12_support=0x%08X color_conversion_query_hr=0x%08X bgra_full_p709_to_nv12_studio_p709_supported=%u color_space_configuration=driver_default_not_explicitly_set",
            in_w, in_h, out_w, out_h,
            vpcd.InputFrameRate.Numerator, vpcd.InputFrameRate.Denominator,
            vpcd.OutputFrameRate.Numerator, vpcd.OutputFrameRate.Denominator,
            frame_rate_descriptor_source,
            static_cast<unsigned>(caps_hr),
            SUCCEEDED(caps_hr) ? processor_caps.DeviceCaps : 0u,
            SUCCEEDED(caps_hr) ? processor_caps.FeatureCaps : 0u,
            SUCCEEDED(caps_hr) ? processor_caps.FilterCaps : 0u,
            SUCCEEDED(caps_hr) ? processor_caps.InputFormatCaps : 0u,
            SUCCEEDED(caps_hr) ? processor_caps.AutoStreamCaps : 0u,
            SUCCEEDED(caps_hr) ? processor_caps.StereoCaps : 0u,
            SUCCEEDED(caps_hr) ? processor_caps.RateConversionCapsCount : 0u,
            SUCCEEDED(caps_hr) ? processor_caps.MaxInputStreams : 0u,
            SUCCEEDED(caps_hr) ? processor_caps.MaxStreamStates : 0u,
            static_cast<unsigned>(bgra_hr), SUCCEEDED(bgra_hr) ? bgra_support : 0u,
            static_cast<unsigned>(nv12_hr), SUCCEEDED(nv12_hr) ? nv12_support : 0u,
            static_cast<unsigned>(conversion_hr),
            SUCCEEDED(conversion_hr) ? static_cast<unsigned>(bgra_to_nv12_full_p709) : 0u);

        // NV12 output texture — always at fixed output resolution
        D3D11_TEXTURE2D_DESC td{};
        td.Width            = out_w;
        td.Height           = out_h;
        td.MipLevels        = 1;
        td.ArraySize        = 1;
        td.Format           = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
        if (shareable_nv12_surfaces_for_experiment) {
            td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        }

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        for (size_t i = 0; i < nv12_tex.size(); ++i) {
            hr = d3d_device->CreateTexture2D(&td, nullptr, nv12_tex[i].put());
            if (FAILED(hr)) {
                SR_LOG_ERROR(L"CreateTexture2D(NV12[%zu]) failed: 0x%08X", i, hr);
                return false;
            }

            hr = video_device->CreateVideoProcessorOutputView(
                nv12_tex[i].get(), vp_enum.get(), &ovd, vp_out_view[i].put());
            if (FAILED(hr)) {
                SR_LOG_ERROR(L"CreateVideoProcessorOutputView[%zu] failed: 0x%08X", i, hr);
                return false;
            }

        }

        vp_width   = in_w;
        vp_height  = in_h;
        out_width_ = out_w;
        out_height_= out_h;
        SR_LOG_INFO(L"D3D11 Video Processor ready: %ux%u -> %ux%u BGRA->NV12 (%zu surfaces)",
                    in_w, in_h, out_w, out_h, kNv12TextureCount);
        return true;
    }

    // -----------------------------------------------------------------------
    winrt::com_ptr<ID3D11VideoProcessorInputView> get_or_create_input_view(ID3D11Texture2D* bgra_tex) {
        if (!bgra_tex) return {};

        for (size_t i = 0; i < cached_in_tex.size(); ++i) {
            if (cached_in_tex[i].get() == bgra_tex && cached_in_view[i]) {
                return cached_in_view[i];
            }
        }

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        winrt::com_ptr<ID3D11VideoProcessorInputView> in_view;
        const HRESULT hr = video_device->CreateVideoProcessorInputView(
            bgra_tex, vp_enum.get(), &ivd, in_view.put());
        if (FAILED(hr)) {
            if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
                SR_LOG_ERROR(L"[T039] D3D11 device lost (CreateInputView): 0x%08X — signalling recovery", hr);
                signal_device_lost();
            } else {
                SR_LOG_ERROR(L"CreateVideoProcessorInputView failed: 0x%08X", hr);
            }
            return {};
        }

        const size_t slot = next_in_cache_slot_ % cached_in_tex.size();
        cached_in_tex[slot].copy_from(bgra_tex);
        cached_in_view[slot] = in_view;
        ++next_in_cache_slot_;
        return in_view;
    }

    bool convert_bgra_to_nv12(ID3D11Texture2D* bgra_tex, uint32_t& out_idx,
                              std::shared_ptr<TextureSurfaceLease>& out_lease) {
        // The camera Source Reader may recycle a DXGI surface as soon as its
        // sample lease is released. Keep that lease until the video processor
        // signals that its queued read of the camera texture has completed.
        reap_completed_camera_leases();
        auto in_view = get_or_create_input_view(bgra_tex);
        if (!in_view) return false;

        bool found_free_surface = false;
        for (size_t attempt = 0; attempt < nv12_tex.size(); ++attempt) {
            const size_t idx = (write_idx_ + attempt) % nv12_tex.size();
            if (nv12_slots[idx]->try_acquire()) {
                out_idx = static_cast<uint32_t>(idx);
                write_idx_ = static_cast<uint32_t>((idx + 1) % nv12_tex.size());
                found_free_surface = true;
                break;
            }
        }
        if (!found_free_surface) return false;
        auto out_view = vp_out_view[out_idx];
        if (!out_view) {
            nv12_slots[out_idx]->release();
            return false;
        }

        D3D11_VIDEO_PROCESSOR_STREAM streams[2]{};
        streams[0].Enable = TRUE;
        streams[0].pInputSurface = in_view.get();
        UINT stream_count = 1;
        const auto camera = camera_frame_mailbox ? camera_frame_mailbox->snapshot()
                                                 : CameraFrameMailbox::Snapshot{};
        ComPtr<ID3D11Query> camera_completion;
        const bool camera_lease_capacity_available =
            pending_camera_leases.size() < kMaxPendingCameraLeases;
        if (camera_lease_capacity_available && max_input_streams >= 2 &&
            max_stream_states >= 2 && camera.texture && camera.sample_lease &&
            camera.texture.Get() != bgra_tex &&
            camera.width > 0 && camera.height > 0) {
            D3D11_TEXTURE2D_DESC camera_desc{};
            camera.texture->GetDesc(&camera_desc);
            ComPtr<ID3D11Device> camera_device;
            camera.texture->GetDevice(&camera_device);
            ComPtr<ID3D11Device> recorder_device;
            d3d_device->QueryInterface(IID_PPV_ARGS(&recorder_device));
            const bool camera_format_supported =
                camera.format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                (camera.format == DXGI_FORMAT_B8G8R8X8_UNORM &&
                 (camera_bgrx_support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) != 0);
            if (camera_device.Get() == recorder_device.Get() &&
                camera_desc.Format == camera.format && camera_format_supported &&
                camera_desc.SampleDesc.Count == 1) {
                if (!cached_camera_view || cached_camera_tex.get() != camera.texture.Get()) {
                    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC camera_ivd{};
                    camera_ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                    camera_ivd.Texture2D.MipSlice = camera_desc.MipLevels
                        ? camera.subresource % camera_desc.MipLevels : 0;
                    camera_ivd.Texture2D.ArraySlice = camera_desc.MipLevels
                        ? camera.subresource / camera_desc.MipLevels : 0;
                    cached_camera_view = nullptr;
                    cached_camera_tex = nullptr;
                    const HRESULT view_hr = video_device->CreateVideoProcessorInputView(
                        camera.texture.Get(), vp_enum.get(), &camera_ivd,
                        cached_camera_view.put());
                    if (SUCCEEDED(view_hr)) {
                        cached_camera_tex.copy_from(camera.texture.Get());
                    } else if (!camera_input_state_logged) {
                        SR_LOG_WARN(L"event=camera_gpu_composition active=0 reason=create_input_view_failed hr=0x%08X texture_format=0x%08X size=%ux%u subresource=%u max_input_streams=%u max_stream_states=%u",
                            static_cast<unsigned>(view_hr),
                            static_cast<unsigned>(camera_desc.Format),
                            camera_desc.Width, camera_desc.Height, camera.subresource,
                            max_input_streams, max_stream_states);
                        camera_input_state_logged = true;
                    }
                }
                if (cached_camera_view) {
                    D3D11_QUERY_DESC completion_desc{};
                    completion_desc.Query = D3D11_QUERY_EVENT;
                    const HRESULT query_hr = d3d_device->CreateQuery(
                        &completion_desc, &camera_completion);
                    if (FAILED(query_hr)) {
                        camera_completion.Reset();
                        if (!camera_input_state_logged) {
                            SR_LOG_WARN(L"event=camera_gpu_composition active=0 reason=completion_query_create_failed hr=0x%08X",
                                static_cast<unsigned>(query_hr));
                            camera_input_state_logged = true;
                        }
                    }
                    if (!camera_completion) {
                        // Keep the floating preview in the desktop capture
                        // rather than sampling a decoder surface without a
                        // completion-tracked lease.
                        cached_camera_view = nullptr;
                        cached_camera_tex = nullptr;
                    }
                }
                if (cached_camera_view && camera_completion) {
                    auto& overlay = streams[1];
                    overlay.Enable = TRUE;
                    overlay.pInputSurface = cached_camera_view.get();
                    RECT source{ 0, 0, static_cast<LONG>(camera.width),
                                 static_cast<LONG>(camera.height) };
                    RECT destination{
                        static_cast<LONG>(out_width_ * 0.72f),
                        static_cast<LONG>(out_height_ * 0.70f),
                        static_cast<LONG>(out_width_ * 0.96f),
                        static_cast<LONG>(out_height_ * 0.96f) };
                    video_context->VideoProcessorSetStreamSourceRect(vp.get(), 1, TRUE, &source);
                    video_context->VideoProcessorSetStreamDestRect(vp.get(), 1, TRUE, &destination);
                    stream_count = 2;
                }
            }
        }

        if (camera_frame_mailbox) {
            const bool active = stream_count == 2;
            const auto current = camera_frame_mailbox->snapshot();
            if (!current.gpu_composition_active && !active && current.texture &&
                !camera_input_state_logged) {
                SR_LOG_INFO(L"event=camera_gpu_composition active=0 reason=no_usable_secondary_stream format=0x%08X size=%ux%u max_input_streams=%u max_stream_states=%u",
                    static_cast<unsigned>(DXGI_FORMAT_B8G8R8A8_UNORM),
                    current.width, current.height, max_input_streams, max_stream_states);
                camera_input_state_logged = true;
            }
        }

        HRESULT hr = video_context->VideoProcessorBlt(
            vp.get(), out_view.get(), 0, stream_count, streams);
        if (FAILED(hr) && stream_count == 2) {
            SR_LOG_WARN(L"event=camera_gpu_composition active=0 reason=video_processor_blt_failed hr=0x%08X; retrying screen-only conversion",
                        static_cast<unsigned>(hr));
            if (camera_frame_mailbox) camera_frame_mailbox->set_gpu_composition_active(false);
            streams[1] = {};
            stream_count = 1;
            hr = video_context->VideoProcessorBlt(vp.get(), out_view.get(), 0,
                                                   stream_count, streams);
        } else if (SUCCEEDED(hr) && camera_frame_mailbox) {
            camera_frame_mailbox->set_gpu_composition_active(stream_count == 2);
        } else if (camera_frame_mailbox && camera_frame_mailbox->snapshot().texture) {
            camera_frame_mailbox->set_gpu_composition_active(false);
        }
        if (FAILED(hr)) {
            // T039: device-lost detection on VideoProcessorBlt
            if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
                SR_LOG_ERROR(L"[T039] D3D11 device lost (VideoProcessorBlt): 0x%08X — signalling recovery", hr);
                signal_device_lost();
            } else {
                SR_LOG_ERROR(L"VideoProcessorBlt failed: 0x%08X", hr);
            }
            nv12_slots[out_idx]->release();
            return false;
        }
        if (stream_count == 2 && camera_completion && camera.sample_lease) {
            d3d_context->End(camera_completion.Get());
            pending_camera_leases.push_back(
                PendingCameraLease{ std::move(camera_completion), camera.sample_lease });
            if (!camera_composition_logged) {
                SR_LOG_INFO(L"event=camera_gpu_composition active=1 source=shared_dxgi_texture texture_format=0x%08X source_width=%u source_height=%u subresource=%u vp_stream=1 output_rect=%ld,%ld,%ld,%ld lease_tracking=event_query",
                    static_cast<unsigned>(camera.format), camera.width,
                    camera.height, camera.subresource,
                    static_cast<LONG>(out_width_ * 0.72f),
                    static_cast<LONG>(out_height_ * 0.70f),
                    static_cast<LONG>(out_width_ * 0.96f),
                    static_cast<LONG>(out_height_ * 0.96f));
                camera_composition_logged = true;
            }
        }
        out_lease = make_texture_surface_lease(nv12_slots[out_idx]);
        if (!out_lease) return false;
        return true;
    }

    // T039: Fire the device-lost callback once (idempotent via atomic flag)
    void signal_device_lost() {
        bool already = parent->device_lost_.exchange(true, std::memory_order_acq_rel);
        if (!already && parent->device_lost_cb_) {
            parent->device_lost_cb_();
        }
    }

    // -----------------------------------------------------------------------
    void on_frame_arrived(wgc::Direct3D11CaptureFramePool const& pool,
                          winrt::Windows::Foundation::IInspectable const&)
    {
        parent->wgc_frame_arrived_callbacks_.fetch_add(1, std::memory_order_relaxed);
        parent->set_frame_callback_stage(CaptureEngine::FrameCallbackStage::GetFrame);
        auto reset_callback_stage = std::unique_ptr<void, std::function<void(void*)>>(
            reinterpret_cast<void*>(1), [this](void*) {
                parent->set_frame_callback_stage(CaptureEngine::FrameCallbackStage::Idle);
            });

        auto frame = pool.TryGetNextFrame();
        if (!frame) return;
        parent->wgc_frames_acquired_.fetch_add(1, std::memory_order_relaxed);
        auto dirty_state = WgcDirtyRegionMetadataState::NotRequested;
        // Probe-only fault injection: consume each WGC callback promptly but
        // suppress usable-frame delivery so the controller's missing-origin
        // watchdog can be tested independently of a blocked callback.
        if (try_suppress_probe_capture_frame()) return;
        apply_min_update_interval(requested_native_fps.load(std::memory_order_relaxed));

        if (parent->sync_manager_ && parent->sync_manager_->is_paused()) {
            dirty_change_pending = true;
            return;
        }

        // T034: Detect resolution change — compare WGC content size to VP input
        parent->set_frame_callback_stage(CaptureEngine::FrameCallbackStage::ReadFrameMetadata);
        auto content_size = frame.ContentSize();
        uint32_t frame_w = static_cast<uint32_t>(content_size.Width);
        uint32_t frame_h = static_cast<uint32_t>(content_size.Height);

        // ReportOnly is requested only by the local adaptive probe. Metadata is
        // observational here; normal capture still converts every usable frame.
        // Empty regions are counted as candidates, never treated as unchanged by
        // the production path without a separately enabled/validated filter.
        if (parent->wgc_dirty_region_report_only_requested_.load(std::memory_order_relaxed)) {
            if (!parent->wgc_dirty_region_frame_properties_supported_.load(std::memory_order_relaxed)) {
                parent->wgc_dirty_metadata_unavailable_frames_.fetch_add(1, std::memory_order_relaxed);
                dirty_state = WgcDirtyRegionMetadataState::Unsupported;
            } else {
                try {
                    auto frame2 = frame.try_as<wgc::IDirect3D11CaptureFrame2>();
                    if (!frame2) {
                        parent->wgc_dirty_metadata_unavailable_frames_.fetch_add(1, std::memory_order_relaxed);
                        dirty_state = WgcDirtyRegionMetadataState::Unavailable;
                    } else if (frame2.DirtyRegionMode() != wgc::GraphicsCaptureDirtyRegionMode::ReportOnly) {
                        parent->wgc_dirty_mode_mismatch_frames_.fetch_add(1, std::memory_order_relaxed);
                        dirty_state = WgcDirtyRegionMetadataState::ModeMismatch;
                    } else {
                        const auto regions = frame2.DirtyRegions();
                        const uint32_t count = regions.Size();
                        bool valid_regions = frame_w > 0 && frame_h > 0;
                        parent->wgc_dirty_metadata_available_frames_.fetch_add(1, std::memory_order_relaxed);
                        parent->wgc_dirty_rectangles_total_.fetch_add(count, std::memory_order_relaxed);
                        uint64_t area_sum = 0;
                        for (const auto& rect : regions) {
                            const int64_t right = static_cast<int64_t>(rect.X) + rect.Width;
                            const int64_t bottom = static_cast<int64_t>(rect.Y) + rect.Height;
                            if (rect.Width <= 0 || rect.Height <= 0 || rect.X < 0 || rect.Y < 0 ||
                                right > frame_w || bottom > frame_h) {
                                parent->wgc_dirty_invalid_rectangles_.fetch_add(1, std::memory_order_relaxed);
                                valid_regions = false;
                                continue;
                            }
                            const uint64_t area = static_cast<uint64_t>(rect.Width) *
                                                  static_cast<uint64_t>(rect.Height);
                            area_sum = area > UINT64_MAX - area_sum ? UINT64_MAX : area_sum + area;
                        }
                        parent->wgc_dirty_area_sum_pixels_.fetch_add(area_sum, std::memory_order_relaxed);
                        const uint64_t frame_area = static_cast<uint64_t>(frame_w) * frame_h;
                        parent->wgc_dirty_frame_area_sum_pixels_.fetch_add(frame_area, std::memory_order_relaxed);
                        if (!valid_regions) {
                            dirty_state = WgcDirtyRegionMetadataState::InvalidRegions;
                        } else if (count == 0) {
                            parent->wgc_dirty_empty_region_frames_.fetch_add(1, std::memory_order_relaxed);
                            dirty_state = WgcDirtyRegionMetadataState::Empty;
                        } else {
                            parent->wgc_dirty_nonempty_region_frames_.fetch_add(1, std::memory_order_relaxed);
                            dirty_state = WgcDirtyRegionMetadataState::NonEmpty;
                        }
                    }
                } catch (const winrt::hresult_error& error) {
                    if (error.code() == E_NOINTERFACE || error.code() == REGDB_E_CLASSNOTREG) {
                        parent->wgc_dirty_metadata_unavailable_frames_.fetch_add(1, std::memory_order_relaxed);
                        dirty_state = WgcDirtyRegionMetadataState::Unavailable;
                    } else {
                        parent->wgc_dirty_metadata_failure_frames_.fetch_add(1, std::memory_order_relaxed);
                        dirty_state = WgcDirtyRegionMetadataState::ApiFailure;
                    }
                } catch (...) {
                    parent->wgc_dirty_metadata_failure_frames_.fetch_add(1, std::memory_order_relaxed);
                    dirty_state = WgcDirtyRegionMetadataState::ApiFailure;
                }
            }
            if (dirty_state != WgcDirtyRegionMetadataState::Empty) dirty_change_pending = true;
        }

        int64_t capture_pts = 0;
        int64_t absolute_qpc_100ns = 0;
        bool system_relative_available = false;
        try {
            const auto system_relative_time = frame.SystemRelativeTime();
            absolute_qpc_100ns = system_relative_time.count();
            system_relative_available = absolute_qpc_100ns > 0;
        } catch (...) {
            // Older runtimes or transient WGC metadata failures use callback QPC.
        }
        if (system_relative_available && parent->sync_manager_) {
            const auto mapping = parent->sync_manager_->map_qpc_100ns(
                absolute_qpc_100ns, 0, capture_pts);
            if (mapping != TimestampMappingStatus::Mapped) {
                dirty_change_pending = true;
                if (mapping == TimestampMappingStatus::OverlapsPause) {
                    parent->system_relative_pause_rejections_.fetch_add(1, std::memory_order_relaxed);
                } else {
                    parent->system_relative_pre_session_rejections_.fetch_add(1, std::memory_order_relaxed);
                }
                // A valid compositor timestamp that belongs to an excluded
                // pause or predates this session is not missing metadata.
                // Never retimestamp it using callback time.
                return;
            }
            parent->system_relative_timestamp_frames_.fetch_add(1, std::memory_order_relaxed);
        } else if (system_relative_available) {
            capture_pts = absolute_qpc_100ns - start_100ns;
            parent->system_relative_timestamp_frames_.fetch_add(1, std::memory_order_relaxed);
        } else {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            if (parent->sync_manager_) {
                if (!parent->sync_manager_->try_map_qpc_ticks(now.QuadPart, capture_pts)) return;
            } else {
                capture_pts = static_cast<int64_t>(
                    static_cast<double>(now.QuadPart) * 10'000'000.0 /
                    static_cast<double>(qpc_freq.QuadPart)) - start_100ns;
            }
            parent->qpc_timestamp_fallback_frames_.fetch_add(1, std::memory_order_relaxed);
        }
        if (!capture_cadence.accept(
                capture_pts, capture_interval_100ns.load(std::memory_order_relaxed))) {
            parent->cadence_rejections_.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        bool resized_or_recreated = false;
        if (frame_w != vp_width || frame_h != vp_height) {
            SR_LOG_INFO(L"WGC resolution changed: %ux%u -> %ux%u — recreating VP",
                        vp_width, vp_height, frame_w, frame_h);
            // Keep fixed output dimensions; only input changes
            if (!setup_video_processor(frame_w, frame_h, out_width_, out_height_)) {
                SR_LOG_ERROR(L"VP resize failed — dropping frame");
                parent->resize_failures_.fetch_add(1, std::memory_order_relaxed);
                parent->frames_dropped_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            has_complete_converted_frame = false;
            dirty_change_pending = true;
            resized_or_recreated = true;
        }

        // Experimental only: an empty, valid ReportOnly region list may avoid
        // acquiring an NV12 output surface and submitting VideoProcessorBlt.
        // Force a full conversion before the opening image and after resize.
        const bool skip_requested =
            parent->wgc_empty_dirty_region_skip_requested_.load(std::memory_order_relaxed) &&
            parent->wgc_dirty_region_report_only_applied_.load(std::memory_order_relaxed);
        const bool cursor_check_needed = skip_requested &&
            dirty_state == WgcDirtyRegionMetadataState::Empty &&
            has_complete_converted_frame && !dirty_change_pending;
        const bool cursor_changed = cursor_check_needed && cursor_state_changed();
        if (cursor_changed) {
            parent->wgc_cursor_state_forced_conversions_.fetch_add(1, std::memory_order_relaxed);
            dirty_change_pending = true;
        }
        constexpr int64_t kDirtyFilterHeartbeat100ns = 500LL * 10'000;
        const bool heartbeat_due = last_converted_capture_pts_100ns < 0 ||
            capture_pts - last_converted_capture_pts_100ns >= kDirtyFilterHeartbeat100ns;
        if (should_skip_wgc_empty_dirty_region_frame(skip_requested, dirty_state,
                has_complete_converted_frame, resized_or_recreated, dirty_change_pending,
                cursor_changed, heartbeat_due)) {
            parent->wgc_empty_dirty_region_frames_skipped_.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        parent->set_frame_callback_stage(CaptureEngine::FrameCallbackStage::ReadSurface);
        winrt::com_ptr<ID3D11Texture2D> bgra_tex;
        HRESULT hr = E_FAIL;
        try {
            auto surface = frame.Surface();
            auto access = surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            hr = access->GetInterface(IID_PPV_ARGS(bgra_tex.put()));
        } catch (const winrt::hresult_error& error) {
            hr = error.code();
        } catch (...) {
            hr = E_UNEXPECTED;
        }
        if (FAILED(hr)) {
            SR_LOG_ERROR(L"GetInterface(ID3D11Texture2D) failed: 0x%08X", hr);
            parent->texture_acquisition_failures_.fetch_add(1, std::memory_order_relaxed);
            parent->frames_dropped_.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        uint32_t out_idx = 0;
        std::shared_ptr<TextureSurfaceLease> surface_lease;
        parent->set_frame_callback_stage(CaptureEngine::FrameCallbackStage::ConvertGpu);
        const auto conversion_started = std::chrono::steady_clock::now();
        uint32_t probe_startup_delay_ms = 0;
        if (try_trigger_probe_startup_conversion_delay(probe_startup_delay_ms)) {
            SR_LOG_WARN(L"[ProbeFault] Delaying first video conversion by %u ms",
                        probe_startup_delay_ms);
            Sleep(probe_startup_delay_ms);
        }
        if (!convert_bgra_to_nv12(bgra_tex.get(), out_idx, surface_lease)) {
            const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - conversion_started).count();
            const uint64_t duration_us = static_cast<uint64_t>((std::max)(0LL, elapsed_us));
            parent->conversion_submission_samples_.fetch_add(1, std::memory_order_relaxed);
            parent->conversion_submission_total_us_.fetch_add(duration_us, std::memory_order_relaxed);
            parent->conversion_submission_latency_.record(duration_us);
            uint64_t current_max = parent->conversion_submission_max_us_.load(std::memory_order_relaxed);
            while (duration_us > current_max &&
                   !parent->conversion_submission_max_us_.compare_exchange_weak(
                       current_max, duration_us, std::memory_order_relaxed)) {}
            parent->frames_dropped_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        has_complete_converted_frame = true;
        dirty_change_pending = false;
        last_converted_capture_pts_100ns = capture_pts;
        const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - conversion_started).count();
        const uint64_t duration_us = static_cast<uint64_t>((std::max)(0LL, elapsed_us));
        parent->conversion_submission_samples_.fetch_add(1, std::memory_order_relaxed);
        parent->conversion_submission_total_us_.fetch_add(duration_us, std::memory_order_relaxed);
        parent->conversion_submission_latency_.record(duration_us);
        uint64_t current_max = parent->conversion_submission_max_us_.load(std::memory_order_relaxed);
        while (duration_us > current_max &&
               !parent->conversion_submission_max_us_.compare_exchange_weak(
                   current_max, duration_us, std::memory_order_relaxed)) {}

        // Build RenderFrame
        RenderFrame rf;
        rf.texture = nv12_tex[out_idx].get();
        if (producer_fence && producer_context4) {
            const uint64_t value = ++producer_fence_value;
            const HRESULT signal_hr = producer_context4->Signal(producer_fence.Get(), value);
            if (FAILED(signal_hr)) {
                SR_LOG_ERROR(L"D3D11 producer fence signal failed: 0x%08X", signal_hr);
                parent->frames_dropped_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            rf.producer_fence_value = value;
        }
        rf.surface_lease = std::move(surface_lease);
        rf.width   = out_width_;   // T034: always report fixed output dimensions
        rf.height  = out_height_;

        // PTS: relative to session start in 100ns units
        rf.pts = capture_pts;
        if (rf.pts < 0) rf.pts = 0;

        parent->set_frame_callback_stage(CaptureEngine::FrameCallbackStage::QueueFrame);
        parent->frames_captured_.fetch_add(1, std::memory_order_relaxed);

        if (queue) {
            bool dropped_oldest = false;
            queue->try_push_latest(std::move(rf), &dropped_oldest);
            if (dropped_oldest) {
                parent->frames_dropped_.fetch_add(1, std::memory_order_relaxed);
                const uint32_t drops = parent->queue_drops_.fetch_add(1, std::memory_order_relaxed) + 1;
                if (drops == 1 || (drops % 120) == 0) {
                    SR_LOG_WARN(L"Capture backlog full (%zu frames); discarding stale frame (total=%u)",
                                FrameQueue::capacity(), drops);
                }
            }
        }
    }
};

// ---------------------------------------------------------------------------
// CaptureEngine methods
// ---------------------------------------------------------------------------

// T043: Check WGC availability before attempting capture
bool CaptureEngine::is_wgc_supported() {
    // Ensure WinRT apartment is initialized (safe to call multiple times)
    try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}
    // GraphicsCaptureSession::IsSupported() is available on Win10 1903+
    // and returns false on older builds or when WGC components are missing.
    try {
        return wgc::GraphicsCaptureSession::IsSupported();
    } catch (...) {
        return false;
    }
}

CaptureEngine::CaptureEngine()  = default;
CaptureEngine::~CaptureEngine() { stop(); }

bool CaptureEngine::configure_wgc_dirty_regions_report_only_for_experiment(bool enabled,
                                                                            bool skip_empty_frames) {
    if (!impl_) return false;
    return impl_->configure_dirty_regions_report_only(enabled, skip_empty_frames);
}

CaptureEngine::Nv12SurfacePoolSnapshot CaptureEngine::nv12_surface_pool_snapshot() const {
    std::shared_ptr<Nv12SurfacePoolTelemetry> telemetry;
    {
        std::lock_guard<std::mutex> lock(surface_pool_telemetry_mutex_);
        telemetry = surface_pool_telemetry_;
    }
    if (!telemetry) return {};
    return {
        telemetry->capacity.load(std::memory_order_acquire),
        telemetry->leased.load(std::memory_order_acquire),
        telemetry->leased_high_water.load(std::memory_order_acquire),
        telemetry->active.load(std::memory_order_acquire)
    };
}

bool CaptureEngine::initialize(ID3D11Device* device,
                                ID3D11DeviceContext* context,
                                FrameQueue* queue,
                                RecordingResolution max_resolution,
                               uint32_t target_fps,
                               bool shareable_nv12_surfaces_for_experiment)
{
    stop();
    try {
        if (initialize_impl(device, context, queue, max_resolution, target_fps,
                            shareable_nv12_surfaces_for_experiment)) return true;
    } catch (const winrt::hresult_error& e) {
        SR_LOG_ERROR(L"Capture engine initialization threw HRESULT 0x%08X", e.code().value);
    } catch (...) {
        SR_LOG_ERROR(L"Capture engine initialization threw an unknown exception");
    }
    stop();
    return false;
}

bool CaptureEngine::initialize_impl(ID3D11Device* device,
                                    ID3D11DeviceContext* context,
                                    FrameQueue* queue,
                                    RecordingResolution max_resolution,
                                    uint32_t target_fps,
                                    bool shareable_nv12_surfaces_for_experiment)
{
    // WinRT apartment: multi-threaded (matches COM init in wWinMain)
    try { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
    catch (...) {}  // already initialised is fine

    // T039: reset device-lost flag for fresh session
    device_lost_.store(false, std::memory_order_relaxed);

    impl_ = std::make_unique<CaptureEngineImpl>();
    impl_->surface_pool_telemetry = std::make_shared<Nv12SurfacePoolTelemetry>();
    impl_->surface_pool_telemetry->capacity.store(impl_->nv12_slots.size(), std::memory_order_release);
    impl_->surface_pool_telemetry->active.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(surface_pool_telemetry_mutex_);
        surface_pool_telemetry_ = impl_->surface_pool_telemetry;
    }
    impl_->d3d_device  = device;
    impl_->d3d_context = context;
    impl_->camera_frame_mailbox = camera_frame_mailbox_;
    if (camera_frame_mailbox_) {
        const auto camera = camera_frame_mailbox_->snapshot();
        SR_LOG_INFO(L"event=camera_mailbox_at_capture_start texture_available=%u texture_format=0x%08X size=%ux%u subresource=%u sequence=%llu source_buffer_lease=%u",
            camera.texture ? 1u : 0u, static_cast<unsigned>(camera.format),
            camera.width, camera.height, camera.subresource,
            static_cast<unsigned long long>(camera.sequence),
            camera.sample_lease ? 1u : 0u);
    }
    impl_->shareable_nv12_surfaces_for_experiment = shareable_nv12_surfaces_for_experiment;
    impl_->queue       = queue;
    impl_->parent      = this;
    target_fps = (std::max)(1u, target_fps);
    target_fps_.store(target_fps, std::memory_order_relaxed);
    impl_->capture_interval_100ns.store(
        10'000'000LL / static_cast<int64_t>(target_fps),
        std::memory_order_relaxed);
    QueryPerformanceFrequency(&impl_->qpc_freq);

    // --- Build WinRT IDirect3DDevice wrapper from DXGI device ---
    ComPtr<IDXGIDevice> dxgi_dev;
    device->QueryInterface(IID_PPV_ARGS(&dxgi_dev));

    winrt::com_ptr<::IInspectable> insp;
    HRESULT hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi_dev.Get(), insp.put());
    if (FAILED(hr)) {
        SR_LOG_ERROR(L"CreateDirect3D11DeviceFromDXGIDevice failed: 0x%08X", hr);
        return false;
    }
    impl_->winrt_device = insp.as<wdx3::IDirect3DDevice>();

    // --- Primary monitor -> GraphicsCaptureItem ---
    HMONITOR hmon = MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    auto factory = winrt::get_activation_factory<
        wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();

    hr = factory->CreateForMonitor(
        hmon,
        winrt::guid_of<wgc::GraphicsCaptureItem>(),
        winrt::put_abi(impl_->item)
    );
    if (FAILED(hr)) {
        // T043: Distinguish consent / permission denial from other WGC errors.
        // E_ACCESSDENIED means the user or policy blocked screen capture.
        if (hr == E_ACCESSDENIED) {
            SR_LOG_ERROR(L"[T043] WGC screen capture permission denied (E_ACCESSDENIED). "
                         L"Check Privacy Settings > Screen capture.");
        } else {
            SR_LOG_ERROR(L"[T043] WGC CreateForMonitor failed: 0x%08X. "
                         L"Ensure Windows 10 1903+ and screen capture is permitted.", hr);
        }
        return false;
    }

    auto size = impl_->item.Size();
    const uint32_t source_width  = static_cast<uint32_t>(size.Width);
    const uint32_t source_height = static_cast<uint32_t>(size.Height);
    capture_width_  = source_width;
    capture_height_ = source_height;
    SR_LOG_INFO(L"WGC item: %ux%u", capture_width_, capture_height_);

    // T034: fix output resolution so encoder is never reset on runtime changes.
    // The controller passes the effective profile:
    // efficiency/default stays 848x480; HQ can request up to 1920x1080.
    const auto output_resolution =
        clamp_recording_resolution(source_width, source_height, max_resolution);
    impl_->out_width_ = output_resolution.width;
    impl_->out_height_ = output_resolution.height;
    SR_LOG_INFO(L"Recording output profile: source=%ux%u cap=%ux%u selected=%ux%u",
                source_width, source_height,
                max_resolution.width, max_resolution.height,
                impl_->out_width_, impl_->out_height_);

    // Expose actual encoder-feed dimensions (post-cap) to controller/profile setup.
    capture_width_ = impl_->out_width_;
    capture_height_ = impl_->out_height_;

    // --- BGRA -> NV12 Video Processor ---
    if (!impl_->setup_video_processor(source_width, source_height,
                                      impl_->out_width_, impl_->out_height_)) {
        return false;
    }

    // --- Free-threaded WGC frame pool ---
    impl_->frame_pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
        impl_->winrt_device,
        wdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
        2,
        size
    );

    impl_->session = impl_->frame_pool.CreateCaptureSession(impl_->item);
    impl_->requested_native_fps.store(target_fps, std::memory_order_relaxed);

    // Disable yellow border (Win11 22H2+, non-fatal if unavailable)
    try { impl_->session.IsBorderRequired(false); } catch (...) {}
    impl_->apply_min_update_interval(target_fps);

    // Subscribe to frame-arrived events
    impl_->frame_token = impl_->frame_pool.FrameArrived(
        [this](wgc::Direct3D11CaptureFramePool const& pool,
               winrt::Windows::Foundation::IInspectable const& arg) {
            if (running_.load(std::memory_order_relaxed)) {
                impl_->on_frame_arrived(pool, arg);
            }
        }
    );

    return true;
}

void CaptureEngine::set_camera_frame_mailbox(std::shared_ptr<CameraFrameMailbox> mailbox) {
    camera_frame_mailbox_ = std::move(mailbox);
    if (impl_) impl_->camera_frame_mailbox = camera_frame_mailbox_;
}

bool CaptureEngine::configure_experimental_d3d12_producer_fence(ID3D11Fence* fence) {
    if (!impl_ || running_.load(std::memory_order_acquire) ||
        !impl_->shareable_nv12_surfaces_for_experiment || !fence) return false;
    ComPtr<ID3D11DeviceContext4> context4;
    if (FAILED(impl_->d3d_context->QueryInterface(IID_PPV_ARGS(&context4)))) return false;
    impl_->producer_context4 = std::move(context4);
    impl_->producer_fence = fence;
    impl_->producer_fence_value = 0;
    return true;
}

void CaptureEngine::set_target_fps(uint32_t fps) {
    fps = (std::max)(1u, fps);
    target_fps_.store(fps, std::memory_order_relaxed);
    if (impl_) {
        impl_->capture_interval_100ns.store(
            10'000'000LL / static_cast<int64_t>(fps),
            std::memory_order_relaxed);
        impl_->requested_native_fps.store(fps, std::memory_order_relaxed);
    }
}

bool CaptureEngine::start() {
    if (!impl_) return false;

    // Record absolute start time for PTS calculation
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    impl_->start_100ns = pts_anchor_100ns_ > 0
        ? pts_anchor_100ns_
        : static_cast<int64_t>(
              static_cast<double>(now.QuadPart) * 10'000'000.0 /
              static_cast<double>(impl_->qpc_freq.QuadPart));
    impl_->capture_cadence.reset();

    running_.store(true, std::memory_order_release);
    try {
        impl_->session.StartCapture();
    } catch (const winrt::hresult_error& e) {
        running_.store(false, std::memory_order_release);
        SR_LOG_ERROR(L"WGC StartCapture failed: 0x%08X", e.code().value);
        return false;
    } catch (...) {
        running_.store(false, std::memory_order_release);
        SR_LOG_ERROR(L"WGC StartCapture failed with an unknown exception");
        return false;
    }
    SR_LOG_INFO(L"WGC capture started");
    return true;
}

void CaptureEngine::stop() {
    if (!impl_) return;
    running_.store(false, std::memory_order_release);

    SR_LOG_INFO(L"WGC stop: revoking FrameArrived handler");
    try {
        impl_->frame_pool.FrameArrived(impl_->frame_token);
        SR_LOG_INFO(L"WGC stop: FrameArrived handler revoked");
    } catch (const winrt::hresult_error& e) {
        SR_LOG_ERROR(L"WGC stop: FrameArrived revoke failed: 0x%08X", e.code().value);
    } catch (...) {
        SR_LOG_ERROR(L"WGC stop: FrameArrived revoke failed with unknown exception");
    }

    // Close the frame pool before closing the session, matching OBS's WGC
    // teardown order. Closing the pool first prevents new frame callbacks from
    // entering while the session is shutting down.
    SR_LOG_INFO(L"WGC stop: closing frame pool");
    try {
        impl_->frame_pool.Close();
        SR_LOG_INFO(L"WGC stop: frame pool closed");
    } catch (const winrt::hresult_error& e) {
        SR_LOG_ERROR(L"WGC stop: frame pool close failed: 0x%08X", e.code().value);
    } catch (...) {
        SR_LOG_ERROR(L"WGC stop: frame pool close failed with unknown exception");
    }

    SR_LOG_INFO(L"WGC stop: closing capture session");
    try {
        impl_->session.Close();
        SR_LOG_INFO(L"WGC stop: capture session closed");
    } catch (const winrt::hresult_error& e) {
        SR_LOG_ERROR(L"WGC stop: capture session close failed: 0x%08X", e.code().value);
    } catch (...) {
        SR_LOG_ERROR(L"WGC stop: capture session close failed with unknown exception");
    }

    impl_->drain_camera_leases_for_shutdown();

    SR_LOG_INFO(L"WGC stop: releasing capture resources");
    if (impl_->surface_pool_telemetry) {
        impl_->surface_pool_telemetry->active.store(false, std::memory_order_release);
    }
    impl_.reset();
    SR_LOG_INFO(L"WGC capture stopped");
}

} // namespace sr
