#pragma once

#include <windows.h>
#include <d3d11.h>
#include <mfobjects.h>
#include <wrl/client.h>
#include <atomic>
#include <thread>
#include <mutex>
#include <vector>
#include <cstdint>
#include "capture/camera_frame_mailbox.h"

struct IMFSourceReader;
struct IMFSample;

namespace sr {

inline constexpr UINT kCameraShutdownCompleteMessage = WM_APP + 19;

struct CameraOverlaySizing {
    // Keep the minimum compact but large enough to show the title-bar controls.
    // The initial 280x210 client area uses the same 4:3 preview ratio.
    static constexpr int kMinimumWidthDip = 144;
    static constexpr int kMinimumHeightDip = 108;
    static constexpr int kMaximumWidthDip = 960;
    static constexpr int kMaximumHeightDip = 720;

    static constexpr int client_width_px(int width_dip, UINT dpi) noexcept {
        return MulDiv(width_dip, static_cast<int>(dpi ? dpi : 96), 96);
    }
    static int track_size_px(int width_dip, int height_dip, UINT dpi, bool width) noexcept {
        const UINT effective_dpi = dpi ? dpi : 96;
        RECT bounds{0, 0,
                    MulDiv(width_dip, static_cast<int>(effective_dpi), 96),
                    MulDiv(height_dip, static_cast<int>(effective_dpi), 96)};
        AdjustWindowRectExForDpi(&bounds, WS_POPUP | WS_THICKFRAME, FALSE,
                                 WS_EX_TOPMOST | WS_EX_TOOLWINDOW, effective_dpi);
        return width ? bounds.right - bounds.left : bounds.bottom - bounds.top;
    }
    static int minimum_width_px(UINT dpi) noexcept {
        return track_size_px(kMinimumWidthDip, kMinimumHeightDip, dpi, true);
    }
    static int minimum_height_px(UINT dpi) noexcept {
        return track_size_px(kMinimumWidthDip, kMinimumHeightDip, dpi, false);
    }
    static int maximum_width_px(UINT dpi) noexcept {
        return track_size_px(kMaximumWidthDip, kMaximumHeightDip, dpi, true);
    }
    static int maximum_height_px(UINT dpi) noexcept {
        return track_size_px(kMaximumWidthDip, kMaximumHeightDip, dpi, false);
    }
    static constexpr LRESULT border_hit(int x, int y, int width, int height,
                                        int border) noexcept {
        const bool left = x < border;
        const bool right = x >= width - border;
        const bool top = y < border;
        const bool bottom = y >= height - border;
        if (top && left) return HTTOPLEFT;
        if (top && right) return HTTOPRIGHT;
        if (bottom && left) return HTBOTTOMLEFT;
        if (bottom && right) return HTBOTTOMRIGHT;
        if (top) return HTTOP;
        if (bottom) return HTBOTTOM;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
        return HTCLIENT;
    }
};

// UI intent is separate from the worker's actual capture lifecycle. This small
// state machine is also exercised by tests so restoring a minimized overlay
// cannot accidentally turn the camera on.
struct CameraOverlayUiState {
    enum class MainAction { ToggleCamera, Restore, OpenAndEnable };

    bool visible = false;
    bool camera_enabled = false;
    bool minimized = false;

    void shown() noexcept { visible = true; minimized = false; }
    void minimize() noexcept { visible = false; minimized = true; }
    void close() noexcept { visible = false; minimized = false; camera_enabled = false; }
    MainAction main_action() const noexcept {
        if (visible) return MainAction::ToggleCamera;
        return minimized ? MainAction::Restore : MainAction::OpenAndEnable;
    }
};

class CameraCaptureLifecycle {
public:
    struct Snapshot {
        bool requested = false;
        bool worker_active = false;
        bool failed = false;
        bool shutting_down = false;
        bool device_open = false;
        uint64_t generation = 0;
    };

    Snapshot snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_;
    }
    bool request_start() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_.shutting_down) return false;
        if (!state_.requested) {
            state_.requested = true;
            ++state_.generation;
        }
        state_.failed = false;
        if (state_.worker_active) return false;
        state_.worker_active = true;
        return true;
    }
    void request_stop() {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.requested = false;
        ++state_.generation;
    }
    void restart_requested() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_.requested && !state_.shutting_down) ++state_.generation;
    }
    bool publish_failure(uint64_t generation) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_.generation != generation || !state_.requested || state_.shutting_down)
            return false;
        state_.failed = true;
        state_.requested = false;
        return true;
    }
    void worker_launch_failed() {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.worker_active = false;
        state_.requested = false;
        state_.failed = true;
    }
    bool worker_finished() {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.worker_active = false;
        return state_.requested && !state_.failed && !state_.shutting_down;
    }
    void set_device_open(bool open) {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.device_open = open;
    }
    void shutdown() {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.shutting_down = true;
        state_.requested = false;
        ++state_.generation;
    }
    bool shutdown_complete() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_.shutting_down && !state_.worker_active && !state_.device_open;
    }

private:
    mutable std::mutex mutex_;
    Snapshot state_;
};

class CameraCaptureWaitEvents {
public:
    enum class Result { Complete, StopRequested, Timeout, Failed };

    CameraCaptureWaitEvents()
        : read_done_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
          flush_done_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
          stop_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~CameraCaptureWaitEvents() {
        if (read_done_) CloseHandle(read_done_);
        if (flush_done_) CloseHandle(flush_done_);
        if (stop_) CloseHandle(stop_);
    }
    CameraCaptureWaitEvents(const CameraCaptureWaitEvents&) = delete;
    CameraCaptureWaitEvents& operator=(const CameraCaptureWaitEvents&) = delete;

    bool valid() const noexcept { return read_done_ && flush_done_ && stop_; }
    void signal_read_complete() const noexcept { if (read_done_) SetEvent(read_done_); }
    void reset_read_complete() const noexcept { if (read_done_) ResetEvent(read_done_); }
    void signal_flush_complete() const noexcept {
        signal_read_complete();
        if (flush_done_) SetEvent(flush_done_);
    }
    void signal_stop() const noexcept { if (stop_) SetEvent(stop_); }
    Result wait_for_completion_or_stop(DWORD timeout_ms) const noexcept {
        if (!valid()) return Result::Failed;
        HANDLE events[] = { read_done_, stop_ };
        const DWORD result = WaitForMultipleObjects(2, events, FALSE, timeout_ms);
        if (result == WAIT_OBJECT_0) return Result::Complete;
        if (result == WAIT_OBJECT_0 + 1) return Result::StopRequested;
        return result == WAIT_TIMEOUT ? Result::Timeout : Result::Failed;
    }
    Result wait_for_completion(DWORD timeout_ms) const noexcept {
        if (!read_done_) return Result::Failed;
        const DWORD result = WaitForSingleObject(read_done_, timeout_ms);
        return result == WAIT_OBJECT_0 ? Result::Complete :
               result == WAIT_TIMEOUT ? Result::Timeout : Result::Failed;
    }
    Result wait_for_flush(DWORD timeout_ms) const noexcept {
        if (!flush_done_) return Result::Failed;
        const DWORD result = WaitForSingleObject(flush_done_, timeout_ms);
        return result == WAIT_OBJECT_0 ? Result::Complete :
               result == WAIT_TIMEOUT ? Result::Timeout : Result::Failed;
    }

private:
    HANDLE read_done_ = nullptr;
    HANDLE flush_done_ = nullptr;
    HANDLE stop_ = nullptr;
};

class CameraOverlay {
public:
    CameraOverlay() = default;
    ~CameraOverlay();

    bool start(HWND owner);
    void show(HWND owner);
    void set_camera_enabled(bool enabled);
    void handle_main_camera_button(HWND owner);
    void minimize_overlay();
    void close_overlay();
    void stop();
    bool begin_shutdown();
    void refresh_power_profile();
    void set_high_quality(bool enabled);
    bool set_shared_d3d_resources(ID3D11Device* device,
                                  ID3D11DeviceContext* context,
                                  IMFDXGIDeviceManager* manager);
    void set_camera_frame_mailbox(std::shared_ptr<CameraFrameMailbox> mailbox);
    void set_recording_composition_enabled(bool enabled);

    bool is_running() const { return ui_state_.camera_enabled; }
    bool is_visible() const { return ui_state_.visible; }
    bool camera_enabled() const { return ui_state_.camera_enabled; }
    bool capture_failed() const { return capture_lifecycle_.snapshot().failed; }
    bool capture_stopping() const {
        const auto state = capture_lifecycle_.snapshot();
        return !state.requested && (state.worker_active || state.device_open);
    }
    static constexpr bool should_capture(bool overlay_visible, bool camera_enabled,
                                         bool recording_composition = false) noexcept {
        return camera_enabled && (overlay_visible || recording_composition);
    }
    static constexpr bool should_reveal_controls(bool pointer_inside,
                                                bool control_focused) noexcept {
        return pointer_inside || control_focused;
    }
    static constexpr bool should_publish_sample(bool capture_requested,
                                                uint64_t sample_generation,
                                                uint64_t current_generation) noexcept {
        return capture_requested && sample_generation == current_generation;
    }

    static constexpr UINT32 kEfficiencyPreviewMaxWidth = 640;
    static constexpr UINT32 kEfficiencyPreviewMaxHeight = 480;
    static constexpr UINT32 kEfficiencyPreviewPreferredWidth = 640;
    static constexpr UINT32 kEfficiencyPreviewPreferredHeight = 360;
    static constexpr UINT32 kHighQualityPreviewMaxWidth = 1280;
    static constexpr UINT32 kHighQualityPreviewMaxHeight = 720;
    static constexpr UINT32 kHighQualityPreviewPreferredWidth = 1280;
    static constexpr UINT32 kHighQualityPreviewPreferredHeight = 720;
    static int preview_interval_ms_for_power(bool on_battery) {
        return preview_interval_ms_for_profile(on_battery, false);
    }
    static bool use_high_quality_preview(bool on_battery, bool high_quality) {
        (void)on_battery;
        return high_quality;
    }
    static int preview_interval_ms_for_profile(bool on_battery, bool high_quality) {
        (void)on_battery;
        if (high_quality) return 33; // ~30 fps HQ on AC or battery
        return 50; // default: ~20 fps, still capped at efficient preview resolution
    }
    static UINT32 preview_max_width_for_profile(bool on_battery, bool high_quality) {
        return use_high_quality_preview(on_battery, high_quality)
            ? kHighQualityPreviewMaxWidth
            : kEfficiencyPreviewMaxWidth;
    }
    static UINT32 preview_max_height_for_profile(bool on_battery, bool high_quality) {
        return use_high_quality_preview(on_battery, high_quality)
            ? kHighQualityPreviewMaxHeight
            : kEfficiencyPreviewMaxHeight;
    }
    static UINT32 preview_preferred_width_for_profile(bool on_battery, bool high_quality) {
        return use_high_quality_preview(on_battery, high_quality)
            ? kHighQualityPreviewPreferredWidth
            : kEfficiencyPreviewPreferredWidth;
    }
    static UINT32 preview_preferred_height_for_profile(bool on_battery, bool high_quality) {
        return use_high_quality_preview(on_battery, high_quality)
            ? kHighQualityPreviewPreferredHeight
            : kEfficiencyPreviewPreferredHeight;
    }
    static bool should_process_preview_frame(unsigned long long now_ms,
                                             unsigned long long last_processed_ms,
                                             int interval_ms) {
        return interval_ms <= 0 ||
               last_processed_ms == 0 ||
               now_ms - last_processed_ms >= static_cast<unsigned long long>(interval_ms);
    }
    static constexpr bool preview_readback_is_busy(HRESULT result) noexcept {
        return result == DXGI_ERROR_WAS_STILL_DRAWING;
    }
    static bool should_reapply_preview_tuning(bool already_applied,
                                              bool previous_on_battery,
                                              bool previous_high_quality,
                                              bool current_on_battery,
                                              bool current_high_quality) {
        if (!already_applied) return true;

        return preview_interval_ms_for_profile(previous_on_battery, previous_high_quality) !=
                   preview_interval_ms_for_profile(current_on_battery, current_high_quality) ||
               preview_max_width_for_profile(previous_on_battery, previous_high_quality) !=
                   preview_max_width_for_profile(current_on_battery, current_high_quality) ||
               preview_max_height_for_profile(previous_on_battery, previous_high_quality) !=
                   preview_max_height_for_profile(current_on_battery, current_high_quality) ||
               preview_preferred_width_for_profile(previous_on_battery, previous_high_quality) !=
                   preview_preferred_width_for_profile(current_on_battery, current_high_quality) ||
               preview_preferred_height_for_profile(previous_on_battery, previous_high_quality) !=
                   preview_preferred_height_for_profile(current_on_battery, current_high_quality);
    }
    static constexpr UINT32 kMaxReadFailuresBeforeStop = 50;
    static UINT32 read_failure_backoff_ms(UINT32 consecutive_failures) {
        if (consecutive_failures == 0) return 0;
        const UINT32 backoff = consecutive_failures * 25u;
        return backoff > 250u ? 250u : backoff;
    }
    static bool should_stop_after_read_failures(UINT32 consecutive_failures) {
        return consecutive_failures >= kMaxReadFailuresBeforeStop;
    }

private:
    friend class CameraReadCallback;
    static LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void capture_loop();
    void process_camera_sample(IMFSample* sample,
                               IMFSourceReader* reader,
                               uint64_t generation,
                               UINT32 width,
                               UINT32 height,
                               LONG default_stride,
                               ID3D11DeviceContext* d3d_context,
                               Microsoft::WRL::ComPtr<ID3D11Texture2D>& readback_texture,
                               bool update_preview,
                               UINT64& generation_for_buffer_report,
                               int& last_buffer_kind,
                               DXGI_FORMAT& last_buffer_format,
                               bool& last_buffer_same_device,
                               UINT32& last_buffer_width,
                               UINT32& last_buffer_height,
                               std::vector<uint8_t>& reusable_frame);
    void draw_latest_frame(HDC hdc, const RECT& rc);
    bool has_latest_frame();
    void open_camera_privacy_settings();
    void resize_capture_to_client();
    void request_capture_stop(bool clear_frame);
    void start_capture_worker();
    void restart_capture_worker();
    bool publish_capture_failure(uint64_t generation);
    bool capture_is_current(uint64_t generation) const;
    void clear_latest_frame();
    void request_overlay_repaint();
    void ensure_overlay_window(HWND owner);
    void layout_overlay_controls();
    void update_control_reveal();
    void release_paint_buffer();
    bool ensure_paint_buffer(HDC reference, int width, int height);

    bool detect_on_battery() const;
    void apply_preview_tuning();

    HWND owner_ = nullptr;
    HWND host_hwnd_ = nullptr;

    std::thread capture_thread_;
    CameraCaptureLifecycle capture_lifecycle_;
    std::atomic<bool> repaint_pending_{ false };
    std::atomic<bool> shutdown_deferred_{ false };
    std::atomic<int>  capture_interval_ms_{ 16 };
    std::atomic<bool> high_quality_{ false };

    std::mutex reader_mutex_;
    mutable std::mutex d3d_resources_mutex_;
    Microsoft::WRL::ComPtr<ID3D11Device> shared_d3d_device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> shared_d3d_context_;
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> shared_dxgi_manager_;
    std::shared_ptr<CameraFrameMailbox> camera_frame_mailbox_;
    class CameraReadCallback* active_callback_ = nullptr;
    HWND toggle_button_ = nullptr;
    HWND minimize_button_ = nullptr;
    HWND close_button_ = nullptr;
    HWND overlay_tooltip_ = nullptr;
    HDC paint_dc_ = nullptr;
    HBITMAP paint_bitmap_ = nullptr;
    int paint_width_ = 0;
    int paint_height_ = 0;
    HFONT overlay_font_ = nullptr;

    std::mutex frame_mutex_;
    std::vector<uint8_t> latest_frame_;
    UINT32 frame_width_  = 0;
    UINT32 frame_height_ = 0;

    bool running_   = false; // Overlay window exists and has been initialized.
    bool controls_revealed_ = false;
    bool host_leave_tracking_ = false;
    bool toggle_leave_tracking_ = false;
    bool minimize_leave_tracking_ = false;
    bool close_leave_tracking_ = false;
    CameraOverlayUiState ui_state_;
    std::atomic<bool> on_battery_{ false };
    bool preview_tuning_applied_ = false;
    bool preview_tuning_on_battery_ = false;
    bool preview_tuning_high_quality_ = false;
    std::atomic<bool> recording_composition_enabled_{ false };
    std::atomic<bool> composition_exclusion_applied_{ false };
    std::atomic<bool> recording_camera_sample_reported_{ false };
    std::atomic<bool> recording_camera_buffer_reported_{ false };
    std::atomic<uint64_t> preview_readback_busy_count_{ 0 };
};

} // namespace sr
