#pragma once
// capture_engine.h — Windows Graphics Capture (WGC) + GPU BGRA->NV12 conversion
// T010/T011: Captured frames converted to NV12 and pushed to BoundedQueue
// T039: Device-lost callback for DXGI_ERROR_DEVICE_REMOVED recovery
// T043: WGC availability check + consent error reporting
// Uses PIMPL to keep WinRT types out of the header

#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <wrl/client.h>
#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include "utils/render_frame.h"
#include "utils/bounded_queue.h"
#include "utils/latency_histogram.h"
#include "capture/camera_frame_mailbox.h"

namespace sr {

class SyncManager;

using Microsoft::WRL::ComPtr;

// Short bounded backlog absorbs brief encoder scheduling stalls.
// At 30 fps, eight frames represent about 267 ms without unbounded latency.
using FrameQueue = BoundedQueue<RenderFrame, 8>;

// Forward declare the PIMPL impl class (defined in capture_engine.cpp)
struct CaptureEngineImpl;

// Callback fired on DXGI_ERROR_DEVICE_REMOVED or DXGI_ERROR_DEVICE_RESET.
// Invoked from the WGC frame-arrived callback thread — must be thread-safe.
using DeviceLostCallback = std::function<void()>;

class CaptureEngine {
    friend struct CaptureEngineImpl;  // allows PIMPL to access private counters
public:
    struct Nv12SurfacePoolSnapshot {
        size_t capacity = 0;
        size_t leased = 0;
        size_t leased_high_water = 0;
        bool active = false;
    };
    enum class FrameCallbackStage : uint32_t {
        Idle,
        GetFrame,
        ReadFrameMetadata,
        ReadSurface,
        ConvertGpu,
        QueueFrame
    };

    CaptureEngine();
    ~CaptureEngine();

    // T043: Check whether Windows Graphics Capture is supported on this machine.
    // Returns false on Windows < 10 build 1803 or when WGC components are missing.
    static bool is_wgc_supported();

    // Initialize:
    //   device/context — the D3D11 device to borrow for WGC interop and NV12 conversion
    //   queue          — output queue (owned by caller)
    bool initialize(ID3D11Device* device,
                    ID3D11DeviceContext* context,
                    FrameQueue* queue,
                    RecordingResolution max_resolution = kEfficiencyRecordingResolution,
                    uint32_t target_fps = 30,
                    bool shareable_nv12_surfaces_for_experiment = false);
    void set_camera_frame_mailbox(std::shared_ptr<CameraFrameMailbox> mailbox);
    // Experimental only: signals a shared D3D11/D3D12 fence after the NV12
    // video-processor work. The consuming D3D12 queue waits asynchronously.
    bool configure_experimental_d3d12_producer_fence(ID3D11Fence* fence);
    void set_target_fps(uint32_t fps);
    uint32_t target_fps() const { return target_fps_.load(std::memory_order_relaxed); }

    bool start();
    void stop();

    // Local adaptive-capture experiment only. Call after initialize and before
    // start; normal desktop capture never requests dirty-region metadata.
    bool configure_wgc_dirty_regions_report_only_for_experiment(bool enabled,
                                                                 bool skip_empty_frames = false);
    bool wgc_empty_dirty_region_skip_requested() const { return wgc_empty_dirty_region_skip_requested_.load(std::memory_order_relaxed); }
    uint64_t wgc_empty_dirty_region_frames_skipped() const { return wgc_empty_dirty_region_frames_skipped_.load(std::memory_order_relaxed); }
    uint64_t wgc_cursor_state_forced_conversions() const { return wgc_cursor_state_forced_conversions_.load(std::memory_order_relaxed); }
    uint64_t wgc_cursor_state_query_failures() const { return wgc_cursor_state_query_failures_.load(std::memory_order_relaxed); }

    // T039: Register a callback fired when the D3D11 device is lost.
    // The controller should stop capture and optionally attempt re-initialization.
    void set_device_lost_callback(DeviceLostCallback cb) { device_lost_cb_ = std::move(cb); }

    // Live counters (thread-safe reads)
    uint32_t frames_captured() const { return frames_captured_.load(std::memory_order_relaxed); }
    uint32_t frames_dropped()  const { return frames_dropped_.load(std::memory_order_relaxed); }
    uint32_t resize_failures() const { return resize_failures_.load(std::memory_order_relaxed); }
    uint32_t texture_acquisition_failures() const { return texture_acquisition_failures_.load(std::memory_order_relaxed); }
    uint32_t queue_drops()     const { return queue_drops_.load(std::memory_order_relaxed); }
    uint32_t cadence_rejections() const { return cadence_rejections_.load(std::memory_order_relaxed); }
    uint64_t system_relative_timestamp_frames() const { return system_relative_timestamp_frames_.load(std::memory_order_relaxed); }
    uint64_t qpc_timestamp_fallback_frames() const { return qpc_timestamp_fallback_frames_.load(std::memory_order_relaxed); }
    uint64_t system_relative_pause_rejections() const { return system_relative_pause_rejections_.load(std::memory_order_relaxed); }
    uint64_t system_relative_pre_session_rejections() const { return system_relative_pre_session_rejections_.load(std::memory_order_relaxed); }
    bool wgc_min_update_interval_supported() const { return wgc_min_update_interval_supported_.load(std::memory_order_relaxed); }
    bool wgc_min_update_interval_applied() const { return wgc_min_update_interval_applied_.load(std::memory_order_relaxed); }
    bool wgc_dirty_region_session_property_supported() const { return wgc_dirty_region_session_property_supported_.load(std::memory_order_relaxed); }
    bool wgc_dirty_region_frame_properties_supported() const { return wgc_dirty_region_frame_properties_supported_.load(std::memory_order_relaxed); }
    bool wgc_dirty_region_report_only_requested() const { return wgc_dirty_region_report_only_requested_.load(std::memory_order_relaxed); }
    bool wgc_dirty_region_report_only_applied() const { return wgc_dirty_region_report_only_applied_.load(std::memory_order_relaxed); }
    int32_t wgc_dirty_region_configuration_hresult() const { return wgc_dirty_region_configuration_hresult_.load(std::memory_order_relaxed); }
    uint64_t wgc_frame_arrived_callbacks() const { return wgc_frame_arrived_callbacks_.load(std::memory_order_relaxed); }
    uint64_t wgc_frames_acquired() const { return wgc_frames_acquired_.load(std::memory_order_relaxed); }
    uint64_t wgc_dirty_metadata_available_frames() const { return wgc_dirty_metadata_available_frames_.load(std::memory_order_relaxed); }
    uint64_t wgc_dirty_metadata_unavailable_frames() const { return wgc_dirty_metadata_unavailable_frames_.load(std::memory_order_relaxed); }
    uint64_t wgc_dirty_metadata_failure_frames() const { return wgc_dirty_metadata_failure_frames_.load(std::memory_order_relaxed); }
    uint64_t wgc_dirty_mode_mismatch_frames() const { return wgc_dirty_mode_mismatch_frames_.load(std::memory_order_relaxed); }
    uint64_t wgc_dirty_empty_region_frames() const { return wgc_dirty_empty_region_frames_.load(std::memory_order_relaxed); }
    uint64_t wgc_dirty_nonempty_region_frames() const { return wgc_dirty_nonempty_region_frames_.load(std::memory_order_relaxed); }
    uint64_t wgc_dirty_rectangles_total() const { return wgc_dirty_rectangles_total_.load(std::memory_order_relaxed); }
    uint64_t wgc_dirty_invalid_rectangles() const { return wgc_dirty_invalid_rectangles_.load(std::memory_order_relaxed); }
    uint64_t wgc_dirty_area_sum_pixels() const { return wgc_dirty_area_sum_pixels_.load(std::memory_order_relaxed); }
    uint64_t wgc_dirty_frame_area_sum_pixels() const { return wgc_dirty_frame_area_sum_pixels_.load(std::memory_order_relaxed); }
    uint64_t conversion_submission_samples() const { return conversion_submission_samples_.load(std::memory_order_relaxed); }
    uint64_t conversion_submission_total_us() const { return conversion_submission_total_us_.load(std::memory_order_relaxed); }
    uint64_t conversion_submission_max_us() const { return conversion_submission_max_us_.load(std::memory_order_relaxed); }
    LatencyHistogram::Snapshot conversion_submission_latency() const { return conversion_submission_latency_.snapshot(); }
    FrameCallbackStage frame_callback_stage() const {
        return frame_callback_stage_.load(std::memory_order_relaxed);
    }
    uint64_t frame_callback_age_ms() const {
        const uint64_t started = frame_callback_started_ms_.load(std::memory_order_relaxed);
        return started ? GetTickCount64() - started : 0;
    }
    void reset_counters() {
        frames_captured_.store(0, std::memory_order_relaxed);
        frames_dropped_.store(0, std::memory_order_relaxed);
        resize_failures_.store(0, std::memory_order_relaxed);
        texture_acquisition_failures_.store(0, std::memory_order_relaxed);
        queue_drops_.store(0, std::memory_order_relaxed);
        cadence_rejections_.store(0, std::memory_order_relaxed);
        system_relative_timestamp_frames_.store(0, std::memory_order_relaxed);
        qpc_timestamp_fallback_frames_.store(0, std::memory_order_relaxed);
        system_relative_pause_rejections_.store(0, std::memory_order_relaxed);
        system_relative_pre_session_rejections_.store(0, std::memory_order_relaxed);
        wgc_frame_arrived_callbacks_.store(0, std::memory_order_relaxed);
        wgc_frames_acquired_.store(0, std::memory_order_relaxed);
        wgc_dirty_metadata_available_frames_.store(0, std::memory_order_relaxed);
        wgc_dirty_metadata_unavailable_frames_.store(0, std::memory_order_relaxed);
        wgc_dirty_metadata_failure_frames_.store(0, std::memory_order_relaxed);
        wgc_dirty_mode_mismatch_frames_.store(0, std::memory_order_relaxed);
        wgc_dirty_empty_region_frames_.store(0, std::memory_order_relaxed);
        wgc_dirty_nonempty_region_frames_.store(0, std::memory_order_relaxed);
        wgc_dirty_rectangles_total_.store(0, std::memory_order_relaxed);
        wgc_dirty_invalid_rectangles_.store(0, std::memory_order_relaxed);
        wgc_dirty_area_sum_pixels_.store(0, std::memory_order_relaxed);
        wgc_dirty_frame_area_sum_pixels_.store(0, std::memory_order_relaxed);
        wgc_empty_dirty_region_frames_skipped_.store(0, std::memory_order_relaxed);
        wgc_cursor_state_forced_conversions_.store(0, std::memory_order_relaxed);
        wgc_cursor_state_query_failures_.store(0, std::memory_order_relaxed);
        conversion_submission_samples_.store(0, std::memory_order_relaxed);
        conversion_submission_total_us_.store(0, std::memory_order_relaxed);
        conversion_submission_max_us_.store(0, std::memory_order_relaxed);
        conversion_submission_latency_.reset();
    }

    // Set QPC-based PTS anchor (call between initialize and start)
    void set_sync_anchor_100ns(int64_t anchor) { pts_anchor_100ns_ = anchor; }
    void set_sync_manager(SyncManager* sync) { sync_manager_ = sync; }

    // Capture dimensions (valid after initialize)
    uint32_t width()  const { return capture_width_; }
    uint32_t height() const { return capture_height_; }

    // Lifetime-safe NV12 pool telemetry. Snapshot counters track actual slot
    // leases and remain readable after capture implementation teardown.
    Nv12SurfacePoolSnapshot nv12_surface_pool_snapshot() const;

private:
    bool initialize_impl(ID3D11Device* device,
                         ID3D11DeviceContext* context,
                         FrameQueue* queue,
                         RecordingResolution max_resolution,
                         uint32_t target_fps,
                         bool shareable_nv12_surfaces_for_experiment);
    void set_frame_callback_stage(FrameCallbackStage stage) {
        if (stage != FrameCallbackStage::Idle) {
            frame_callback_started_ms_.store(GetTickCount64(), std::memory_order_relaxed);
        } else {
            frame_callback_started_ms_.store(0, std::memory_order_relaxed);
        }
        frame_callback_stage_.store(stage, std::memory_order_relaxed);
    }

    std::unique_ptr<CaptureEngineImpl> impl_;
    std::shared_ptr<CameraFrameMailbox> camera_frame_mailbox_;
    mutable std::mutex surface_pool_telemetry_mutex_;
    std::shared_ptr<Nv12SurfacePoolTelemetry> surface_pool_telemetry_;

    std::atomic<bool>     running_          { false };
    std::atomic<bool>     device_lost_      { false }; // T039: set when DXGI device removed
    std::atomic<uint32_t> frames_captured_  { 0 };
    std::atomic<uint32_t> frames_dropped_   { 0 };
    std::atomic<uint32_t> resize_failures_{ 0 };
    std::atomic<uint32_t> texture_acquisition_failures_{ 0 };
    std::atomic<uint32_t> queue_drops_      { 0 };
    std::atomic<uint32_t> cadence_rejections_{ 0 };
    std::atomic<uint64_t> system_relative_timestamp_frames_{ 0 };
    std::atomic<uint64_t> qpc_timestamp_fallback_frames_{ 0 };
    std::atomic<uint64_t> system_relative_pause_rejections_{ 0 };
    std::atomic<uint64_t> system_relative_pre_session_rejections_{ 0 };
    std::atomic<bool> wgc_min_update_interval_supported_{ false };
    std::atomic<bool> wgc_min_update_interval_applied_{ false };
    std::atomic<bool> wgc_dirty_region_session_property_supported_{ false };
    std::atomic<bool> wgc_dirty_region_frame_properties_supported_{ false };
    std::atomic<bool> wgc_dirty_region_report_only_requested_{ false };
    std::atomic<bool> wgc_dirty_region_report_only_applied_{ false };
    std::atomic<int32_t> wgc_dirty_region_configuration_hresult_{ 0 };
    std::atomic<bool> wgc_empty_dirty_region_skip_requested_{ false };
    std::atomic<uint64_t> wgc_empty_dirty_region_frames_skipped_{ 0 };
    std::atomic<uint64_t> wgc_cursor_state_forced_conversions_{ 0 };
    std::atomic<uint64_t> wgc_cursor_state_query_failures_{ 0 };
    std::atomic<uint64_t> wgc_frame_arrived_callbacks_{ 0 };
    std::atomic<uint64_t> wgc_frames_acquired_{ 0 };
    std::atomic<uint64_t> wgc_dirty_metadata_available_frames_{ 0 };
    std::atomic<uint64_t> wgc_dirty_metadata_unavailable_frames_{ 0 };
    std::atomic<uint64_t> wgc_dirty_metadata_failure_frames_{ 0 };
    std::atomic<uint64_t> wgc_dirty_mode_mismatch_frames_{ 0 };
    std::atomic<uint64_t> wgc_dirty_empty_region_frames_{ 0 };
    std::atomic<uint64_t> wgc_dirty_nonempty_region_frames_{ 0 };
    std::atomic<uint64_t> wgc_dirty_rectangles_total_{ 0 };
    std::atomic<uint64_t> wgc_dirty_invalid_rectangles_{ 0 };
    std::atomic<uint64_t> wgc_dirty_area_sum_pixels_{ 0 };
    std::atomic<uint64_t> wgc_dirty_frame_area_sum_pixels_{ 0 };
    std::atomic<uint64_t> conversion_submission_samples_{ 0 };
    std::atomic<uint64_t> conversion_submission_total_us_{ 0 };
    std::atomic<uint64_t> conversion_submission_max_us_{ 0 };
    LatencyHistogram conversion_submission_latency_;
    std::atomic<FrameCallbackStage> frame_callback_stage_{ FrameCallbackStage::Idle };
    std::atomic<uint64_t> frame_callback_started_ms_{ 0 };
    std::atomic<uint32_t> target_fps_       { 30 };
    int64_t               pts_anchor_100ns_ = 0;
    SyncManager*          sync_manager_ = nullptr; // Owned by SessionController.
    uint32_t              capture_width_    = 0;
    uint32_t              capture_height_   = 0;
    DeviceLostCallback    device_lost_cb_;  // T039
};

} // namespace sr
