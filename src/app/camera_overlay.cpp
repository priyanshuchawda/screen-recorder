#include "app/camera_overlay.h"
#include "app/camera_frame_copy.h"
#include "app/ui_theme.h"
#include "utils/logging.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <shellapi.h>
#include <commctrl.h>
#include <wrl/client.h>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>

namespace sr {

using Microsoft::WRL::ComPtr;

namespace {

constexpr int kOverlayHeaderHeight = 36;
constexpr UINT kOverlayToggleId = 1;
constexpr UINT kOverlayMinimizeId = 2;
constexpr UINT kOverlayCloseId = 3;
constexpr UINT kOverlayControlStateMessage = WM_APP + 20;

LRESULT CALLBACK overlay_control_subclass(HWND hwnd, UINT message, WPARAM wparam,
                                          LPARAM lparam, UINT_PTR subclass_id,
                                          DWORD_PTR reference_data) {
    auto* tracking_active = reinterpret_cast<bool*>(reference_data);
    const HWND host = GetParent(hwnd);
    if (message == WM_MOUSEMOVE) {
        if (tracking_active && !*tracking_active) {
            TRACKMOUSEEVENT tracking{};
            tracking.cbSize = sizeof(tracking);
            tracking.dwFlags = TME_LEAVE;
            tracking.hwndTrack = hwnd;
            *tracking_active = TrackMouseEvent(&tracking) != FALSE;
        }
        if (host) PostMessageW(host, kOverlayControlStateMessage, 0, 0);
    } else if (message == WM_MOUSELEAVE) {
        if (tracking_active) *tracking_active = false;
        if (host) PostMessageW(host, kOverlayControlStateMessage, 0, 0);
    } else if (message == WM_SETFOCUS || message == WM_KILLFOCUS) {
        if (host) PostMessageW(host, kOverlayControlStateMessage, 0, 0);
    }
    if (message == WM_NCDESTROY) RemoveWindowSubclass(hwnd, overlay_control_subclass, subclass_id);
    return DefSubclassProc(hwnd, message, wparam, lparam);
}

struct CameraFormatChoice {
    ComPtr<IMFMediaType> native_type;
    UINT32 width = 0;
    UINT32 height = 0;
    UINT32 fps_num = 30;
    UINT32 fps_den = 1;
    LONGLONG score = LLONG_MIN;
};

struct CameraD3D11Manager {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IMFDXGIDeviceManager> manager;
    UINT reset_token = 0;

    void use_existing_device(ID3D11Device* shared_device,
                             ID3D11DeviceContext* shared_context,
                             IMFDXGIDeviceManager* shared_manager) {
        device = shared_device;
        context = shared_context;
        manager = shared_manager;
    }

    HRESULT initialize() {
        constexpr D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0,
        };
        D3D_FEATURE_LEVEL selected{};
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
            levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
            &device, &selected, &context);
        if (hr == E_INVALIDARG) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                levels + 1, static_cast<UINT>(std::size(levels) - 1), D3D11_SDK_VERSION,
                &device, &selected, &context);
        }
        if (FAILED(hr)) return hr;
        ComPtr<ID3D10Multithread> multithread;
        if (SUCCEEDED(device.As(&multithread)) && multithread)
            multithread->SetMultithreadProtected(TRUE);
        hr = MFCreateDXGIDeviceManager(&reset_token, &manager);
        if (SUCCEEDED(hr)) hr = manager->ResetDevice(device.Get(), reset_token);
        return hr;
    }
};

LONGLONG score_format(UINT32 w,
                      UINT32 h,
                      UINT32 fps_num,
                      UINT32 fps_den,
                      bool on_battery,
                      bool high_quality) {
    const UINT32 max_w = CameraOverlay::preview_max_width_for_profile(on_battery, high_quality);
    const UINT32 max_h = CameraOverlay::preview_max_height_for_profile(on_battery, high_quality);
    const UINT32 pref_w = CameraOverlay::preview_preferred_width_for_profile(on_battery, high_quality);
    const UINT32 pref_h = CameraOverlay::preview_preferred_height_for_profile(on_battery, high_quality);

    const LONGLONG pixels = static_cast<LONGLONG>(w) * static_cast<LONGLONG>(h);
    const LONGLONG max_pixels = static_cast<LONGLONG>(max_w) * static_cast<LONGLONG>(max_h);
    const LONGLONG pref_pixels = static_cast<LONGLONG>(pref_w) * static_cast<LONGLONG>(pref_h);

    LONGLONG score = 0;
    if (pixels <= max_pixels) {
        score += pixels;
    } else {
        score += max_pixels - ((pixels - max_pixels) * 2);
    }

    score -= llabs(pref_pixels - pixels) / 8;

    const double fps = fps_den ? static_cast<double>(fps_num) / static_cast<double>(fps_den) : 30.0;
    const int interval_ms = CameraOverlay::preview_interval_ms_for_profile(on_battery, high_quality);
    const double target_fps = interval_ms > 0 ? (1000.0 / static_cast<double>(interval_ms)) : 30.0;
    const double fps_for_score = fps > target_fps ? target_fps : fps;
    score += static_cast<LONGLONG>(fps_for_score * 200000.0);
    const double aspect = h ? static_cast<double>(w) / static_cast<double>(h) : (16.0 / 9.0);
    const double aspect_diff = std::abs(aspect - (16.0 / 9.0));
    score -= static_cast<LONGLONG>(aspect_diff * 150000.0);
    return score;
}

bool choose_camera_format(IMFSourceReader* reader,
                          bool on_battery,
                          bool high_quality,
                          UINT32& chosen_w,
                          UINT32& chosen_h,
                          UINT32& chosen_fps_num,
                          UINT32& chosen_fps_den) {
    CameraFormatChoice best;

    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> native_type;
        HRESULT hr = reader->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), i, &native_type);
        if (hr == MF_E_NO_MORE_TYPES) {
            break;
        }
        if (FAILED(hr) || !native_type) {
            continue;
        }

        UINT32 w = 0;
        UINT32 h = 0;
        if (FAILED(MFGetAttributeSize(native_type.Get(), MF_MT_FRAME_SIZE, &w, &h)) || w == 0 || h == 0) {
            continue;
        }

        UINT32 fps_num = 30;
        UINT32 fps_den = 1;
        if (FAILED(MFGetAttributeRatio(native_type.Get(), MF_MT_FRAME_RATE, &fps_num, &fps_den)) || fps_den == 0) {
            fps_num = 30;
            fps_den = 1;
        }

        GUID subtype = GUID_NULL;
        native_type->GetGUID(MF_MT_SUBTYPE, &subtype);
        wchar_t subtype_text[64]{};
        if (StringFromGUID2(subtype, subtype_text, _countof(subtype_text)) == 0) {
            wcscpy_s(subtype_text, L"unknown");
        }
        SR_LOG_INFO(L"CameraOverlay: native_media_type index=%u subtype=%s size=%ux%u fps=%u/%u",
                    i, subtype_text, w, h, fps_num, fps_den);

        LONGLONG score = score_format(w, h, fps_num, fps_den, on_battery, high_quality);
        if (score > best.score) {
            best.native_type = native_type;
            best.width = w;
            best.height = h;
            best.fps_num = fps_num;
            best.fps_den = fps_den;
            best.score = score;
        }
    }

    if (!best.native_type) {
        return false;
    }

    chosen_w = best.width;
    chosen_h = best.height;
    chosen_fps_num = best.fps_num;
    chosen_fps_den = best.fps_den;

    GUID selected_subtype = GUID_NULL;
    best.native_type->GetGUID(MF_MT_SUBTYPE, &selected_subtype);
    wchar_t selected_subtype_text[64]{};
    if (StringFromGUID2(selected_subtype, selected_subtype_text,
                        _countof(selected_subtype_text)) == 0) {
        wcscpy_s(selected_subtype_text, L"unknown");
    }
    SR_LOG_INFO(L"CameraOverlay: selected_native_media_type subtype=%s size=%ux%u fps=%u/%u score=%lld",
                selected_subtype_text, chosen_w, chosen_h,
                chosen_fps_num, chosen_fps_den, best.score);

    ComPtr<IMFSourceReaderEx> reader_ex;
    HRESULT hr = reader->QueryInterface(IID_PPV_ARGS(&reader_ex));
    if (FAILED(hr) || !reader_ex) {
        SR_LOG_WARN(L"CameraOverlay: IMFSourceReaderEx unavailable for native format selection (0x%08X)",
                    FAILED(hr) ? hr : E_NOINTERFACE);
        return false;
    }
    DWORD native_type_flags = 0;
    hr = reader_ex->SetNativeMediaType(
        static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
        best.native_type.Get(), &native_type_flags);
    if (FAILED(hr)) {
        SR_LOG_WARN(L"CameraOverlay: SetNativeMediaType(%s %ux%u) failed (0x%08X)",
                    selected_subtype_text, chosen_w, chosen_h, hr);
        return false;
    }
    SR_LOG_INFO(L"CameraOverlay: SetNativeMediaType succeeded subtype=%s size=%ux%u stream_flags=0x%08X",
                selected_subtype_text, chosen_w, chosen_h, native_type_flags);

    ComPtr<IMFMediaType> rgb_type;
    hr = MFCreateMediaType(&rgb_type);
    if (FAILED(hr) || !rgb_type) {
        return false;
    }

    rgb_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    rgb_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    MFSetAttributeSize(rgb_type.Get(), MF_MT_FRAME_SIZE, chosen_w, chosen_h);
    MFSetAttributeRatio(rgb_type.Get(), MF_MT_FRAME_RATE, chosen_fps_num, chosen_fps_den);
    MFSetAttributeRatio(rgb_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    rgb_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

    hr = reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, rgb_type.Get());
    if (FAILED(hr)) {
        SR_LOG_WARN(L"CameraOverlay: SetCurrentMediaType(RGB32 %ux%u) failed after native %s selection (0x%08X)",
                    chosen_w, chosen_h, selected_subtype_text, hr);
        return false;
    }

    return true;
}

void draw_camera_settings_action(HDC hdc, const RECT& action_rc) {
    HBRUSH fill = CreateSolidBrush(ui::kSurfaceRaised);
    HPEN border = CreatePen(PS_SOLID, 1, ui::kAccentBorder);
    HGDIOBJ old_pen = SelectObject(hdc, border);
    HGDIOBJ old_brush = SelectObject(hdc, fill);
    RoundRect(hdc,
              action_rc.left, action_rc.top, action_rc.right, action_rc.bottom,
              ui::kButtonCornerRadius * 2, ui::kButtonCornerRadius * 2);
    SelectObject(hdc, old_brush);
    SelectObject(hdc, old_pen);
    DeleteObject(fill);
    DeleteObject(border);

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, ui::kTextStrong);
    RECT text_rc = action_rc;
    DrawTextW(hdc, L"Open camera settings", -1, &text_rc,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

void draw_overlay_control(HDC hdc, const RECT& rc, UINT control_id,
                          bool camera_enabled, bool capture_failed,
                          bool pressed, bool hot, bool focused, bool revealed) {
    const int width = rc.right - rc.left;
    const int height = rc.bottom - rc.top;
    const int cx = rc.left + width / 2;
    const int cy = rc.top + height / 2;
    HBRUSH header_fill = CreateSolidBrush(ui::kHeaderBackground);
    if (header_fill) {
        FillRect(hdc, &rc, header_fill);
        DeleteObject(header_fill);
    }
    if (hot || pressed) {
        const COLORREF halo = pressed ? RGB(42, 49, 58) : RGB(31, 37, 44);
        HBRUSH fill = CreateSolidBrush(halo);
        HPEN outline = CreatePen(PS_SOLID, 1, halo);
        if (fill && outline) {
            const HGDIOBJ old_brush = SelectObject(hdc, fill);
            const HGDIOBJ old_pen = SelectObject(hdc, outline);
            Ellipse(hdc, cx - 9, cy - 9, cx + 9, cy + 9);
            SelectObject(hdc, old_pen);
            SelectObject(hdc, old_brush);
        }
        if (fill) {
            DeleteObject(fill);
        }
        if (outline) DeleteObject(outline);
    }
    if (focused) {
        RECT focus = rc;
        InflateRect(&focus, -ui::kButtonFocusInset, -ui::kButtonFocusInset);
        HPEN focus_pen = CreatePen(PS_SOLID, 1, ui::kFocusRing);
        const auto old_focus_pen = SelectObject(hdc, focus_pen);
        const auto old_focus_brush = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
        RoundRect(hdc, focus.left, focus.top, focus.right, focus.bottom, 6, 6);
        SelectObject(hdc, old_focus_brush);
        SelectObject(hdc, old_focus_pen);
        DeleteObject(focus_pen);
    }
    if (!revealed && !focused && !hot && !pressed) return;
    const COLORREF icon_color = hot || pressed || focused ? ui::kText : RGB(135, 146, 160);
    RECT glyph = rc;
    InflateRect(&glyph, -4, -3);
    const auto icon = control_id == kOverlayCloseId ? ui::IconGlyph::Close :
        control_id == kOverlayMinimizeId ? ui::IconGlyph::Minimize : ui::IconGlyph::Camera;
    ui::draw_icon(hdc, glyph, icon, icon_color,
                  control_id == kOverlayToggleId && (!camera_enabled || capture_failed));
}

} // namespace

class CameraReadCallback final : public IMFSourceReaderCallback {
public:
    CameraReadCallback(CameraOverlay* owner,
                       uint64_t generation,
                       UINT32 width,
                       UINT32 height,
                       LONG default_stride)
        : owner_(owner), generation_(generation), width_(width), height_(height),
          default_stride_(default_stride) {}

    void set_gpu_context(ID3D11DeviceContext* context) {
        gpu_context_ = context;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFSourceReaderCallback)) {
            *object = static_cast<IMFSourceReaderCallback*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refs_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (remaining == 0) delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE OnReadSample(HRESULT status,
                                            DWORD,
                                            DWORD flags,
                                            LONGLONG timestamp_100ns,
                                            IMFSample* sample) override {
        std::lock_guard<std::mutex> owner_lock(owner_mutex_);
        if (FAILED(status)) {
            if (owner_ && owner_->publish_capture_failure(generation_)) {
                owner_->clear_latest_frame();
                if (owner_->host_hwnd_) PostMessageW(owner_->host_hwnd_, WM_APP + 17, 0, 0);
            }
            terminal_status_.store(status, std::memory_order_release);
            signals_.signal_read_complete();
            return S_OK;
        }

        if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0) {
            terminal_status_.store(MF_E_END_OF_STREAM, std::memory_order_release);
            if (owner_ && owner_->publish_capture_failure(generation_)) {
                owner_->clear_latest_frame();
                if (owner_->host_hwnd_) PostMessageW(owner_->host_hwnd_, WM_APP + 17, 0, 0);
            }
            signals_.signal_read_complete();
            return S_OK;
        }

        if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0) {
            const HRESULT format_hr = refresh_current_format();
            if (FAILED(format_hr)) {
                terminal_status_.store(format_hr, std::memory_order_release);
                if (owner_ && owner_->publish_capture_failure(generation_)) {
                    owner_->clear_latest_frame();
                    if (owner_->host_hwnd_) PostMessageW(owner_->host_hwnd_, WM_APP + 17, 0, 0);
                }
                signals_.signal_read_complete();
                return S_OK;
            }
        }

        if (owner_ && sample && owner_->capture_is_current(generation_)) {
            if (owner_->recording_composition_enabled_.load(std::memory_order_acquire)) {
                bool expected = false;
                if (owner_->recording_camera_sample_reported_.compare_exchange_strong(
                        expected, true, std::memory_order_acq_rel)) {
                    DWORD sample_buffers = 0;
                    (void)sample->GetBufferCount(&sample_buffers);
                    SR_LOG_INFO(L"event=camera_sample_during_recording generation=%llu timestamp_100ns=%lld flags=0x%08X buffers=%u negotiated_size=%ux%u",
                        static_cast<unsigned long long>(generation_), timestamp_100ns,
                        flags, sample_buffers, width_, height_);
                }
            }
            const ULONGLONG now = GetTickCount64();
            const int interval = owner_->capture_interval_ms_.load(std::memory_order_relaxed);
            const bool update_preview = CameraOverlay::should_process_preview_frame(
                now, last_processed_ms_, interval);
            owner_->process_camera_sample(sample, reader_.Get(), generation_, width_, height_,
                    default_stride_, gpu_context_.Get(), gpu_readback_texture_, update_preview,
                    generation_for_buffer_report_, last_buffer_kind_, last_buffer_format_,
                    last_buffer_same_device_, last_buffer_width_, last_buffer_height_,
                    reusable_frame_);
            if (update_preview) {
                last_processed_ms_ = now;
            }
        }

        if ((flags & MF_SOURCE_READERF_ERROR) != 0) {
            const HRESULT error = MF_E_INVALIDREQUEST;
            terminal_status_.store(error, std::memory_order_release);
            if (owner_ && owner_->publish_capture_failure(generation_)) {
                owner_->clear_latest_frame();
                if (owner_->host_hwnd_) PostMessageW(owner_->host_hwnd_, WM_APP + 17, 0, 0);
            }
            signals_.signal_read_complete();
            return S_OK;
        }

        std::lock_guard<std::mutex> lock(request_mutex_);
        if (stopping_.load(std::memory_order_acquire) || !reader_ || !owner_ ||
            !owner_->capture_is_current(generation_)) {
            signals_.signal_read_complete();
            return S_OK;
        }

        signals_.reset_read_complete();
        const HRESULT next = reader_->ReadSample(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0,
            nullptr, nullptr, nullptr, nullptr);
        if (FAILED(next)) {
            terminal_status_.store(next, std::memory_order_release);
            if (owner_->publish_capture_failure(generation_)) {
                owner_->clear_latest_frame();
                if (owner_->host_hwnd_) PostMessageW(owner_->host_hwnd_, WM_APP + 17, 0, 0);
            }
            signals_.signal_read_complete();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE OnFlush(DWORD) override {
        std::lock_guard<std::mutex> owner_lock(owner_mutex_);
        signals_.signal_flush_complete();
        return S_OK;
    }

    void detach_owner() {
        std::lock_guard<std::mutex> lock(owner_mutex_);
        owner_ = nullptr;
    }

    void set_reader(IMFSourceReader* reader) {
        std::lock_guard<std::mutex> lock(request_mutex_);
        reader_.Reset();
        reader_ = reader;
    }

    void set_format(UINT32 width, UINT32 height, LONG stride) {
        width_ = width;
        height_ = height;
        default_stride_ = stride;
    }

    HRESULT begin_read() {
        std::lock_guard<std::mutex> lock(request_mutex_);
        if (!reader_ || stopping_.load(std::memory_order_acquire)) return MF_E_NOT_INITIALIZED;
        return reader_->ReadSample(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0,
            nullptr, nullptr, nullptr, nullptr);
    }

    HRESULT request_stop() {
        const bool was_stopping = stopping_.exchange(true, std::memory_order_acq_rel);
        if (was_stopping) return S_FALSE;
        signals_.signal_stop();
        return S_OK;
    }

    HRESULT flush_pending_read() {
        if (signals_.wait_for_completion(0) == CameraCaptureWaitEvents::Result::Complete)
            return S_FALSE;
        ComPtr<IMFSourceReader> reader;
        {
            std::lock_guard<std::mutex> lock(request_mutex_);
            if (flush_started_) return S_FALSE;
            flush_started_ = true;
            reader = reader_;
        }
        if (!reader) {
            signals_.signal_read_complete();
            return S_FALSE;
        }
        const HRESULT hr = reader->Flush(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS));
        if (FAILED(hr)) {
            terminal_status_.store(hr, std::memory_order_release);
        }
        return hr;
    }

    void wait_for_shutdown() {
        const auto first = signals_.wait_for_completion_or_stop(INFINITE);
        if (first == CameraCaptureWaitEvents::Result::StopRequested) {
            const HRESULT hr = flush_pending_read();
            if (FAILED(hr)) {
                SR_LOG_WARN(L"CameraOverlay: Source Reader Flush was rejected (0x%08X); waiting for the outstanding read callback", hr);
            }
            const auto completed = hr == S_OK
                ? signals_.wait_for_flush(INFINITE)
                : signals_.wait_for_completion(INFINITE);
            if (completed == CameraCaptureWaitEvents::Result::Complete) return;
        } else if (first == CameraCaptureWaitEvents::Result::Complete) {
            return;
        }

        // Unexpected wait failure is fail-closed: keep the worker's COM
        // ownership until the callback confirms completion rather than tearing
        // down a live reader. This is not a normal shutdown path.
        SR_LOG_ERROR(L"CameraOverlay: multi-event wait failed; waiting for callback completion");
        if (signals_.wait_for_completion(INFINITE) != CameraCaptureWaitEvents::Result::Complete)
            Sleep(INFINITE);
    }

    void complete_initial_read_failure(HRESULT error) {
        terminal_status_.store(error, std::memory_order_release);
        signals_.signal_read_complete();
    }

    HRESULT refresh_current_format() {
        ComPtr<IMFSourceReader> reader;
        {
            std::lock_guard<std::mutex> lock(request_mutex_);
            reader = reader_;
        }
        if (!reader) return MF_E_NOT_INITIALIZED;
        ComPtr<IMFMediaType> type;
        HRESULT hr = reader->GetCurrentMediaType(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &type);
        if (FAILED(hr) || !type) return FAILED(hr) ? hr : E_UNEXPECTED;
        GUID subtype{};
        hr = type->GetGUID(MF_MT_SUBTYPE, &subtype);
        if (FAILED(hr) || subtype != MFVideoFormat_RGB32)
            return FAILED(hr) ? hr : MF_E_INVALIDMEDIATYPE;
        UINT32 width = 0, height = 0;
        hr = MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &width, &height);
        if (FAILED(hr) || width == 0 || height == 0 || width > 4096 || height > 2160)
            return FAILED(hr) ? hr : MF_E_INVALIDMEDIATYPE;
        LONG stride = static_cast<LONG>(width * 4u);
        UINT32 actual_stride = 0;
        if (SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &actual_stride)) && actual_stride != 0)
            stride = static_cast<LONG>(actual_stride);
        width_ = width;
        height_ = height;
        default_stride_ = stride;
        return S_OK;
    }

    HRESULT terminal_status() const noexcept { return terminal_status_.load(std::memory_order_acquire); }
    bool events_valid() const noexcept { return signals_.valid(); }

private:
    std::atomic<ULONG> refs_{ 1 };
    CameraOverlay* owner_ = nullptr; // The overlay joins this worker before destruction.
    const uint64_t generation_;
    UINT32 width_;
    UINT32 height_;
    LONG default_stride_;
    std::mutex request_mutex_;
    std::mutex owner_mutex_;
    ComPtr<IMFSourceReader> reader_; // Temporary cycle is explicitly broken after OnFlush.
    std::atomic<bool> stopping_{ false };
    bool flush_started_ = false;
    CameraCaptureWaitEvents signals_;
    ComPtr<ID3D11DeviceContext> gpu_context_;
    ComPtr<ID3D11Texture2D> gpu_readback_texture_;
    UINT64 generation_for_buffer_report_ = UINT64_MAX;
    int last_buffer_kind_ = -1;
    DXGI_FORMAT last_buffer_format_ = DXGI_FORMAT_UNKNOWN;
    bool last_buffer_same_device_ = false;
    UINT32 last_buffer_width_ = 0;
    UINT32 last_buffer_height_ = 0;
    std::atomic<HRESULT> terminal_status_{ S_OK };
    ULONGLONG last_processed_ms_ = 0;
    std::vector<uint8_t> reusable_frame_;
};

bool CameraOverlay::detect_on_battery() const {
    SYSTEM_POWER_STATUS s{};
    if (!GetSystemPowerStatus(&s)) return false;
    return s.ACLineStatus == 0;
}

void CameraOverlay::resize_capture_to_client() {
    if (host_hwnd_) {
        InvalidateRect(host_hwnd_, nullptr, FALSE);
    }
}

LRESULT CALLBACK CameraOverlay::HostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<CameraOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        auto* ptr = reinterpret_cast<CameraOverlay*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(ptr));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    switch (msg) {
    case WM_COMMAND:
        if (!self || HIWORD(wp) != BN_CLICKED) break;
        if (LOWORD(wp) == kOverlayToggleId) {
            self->set_camera_enabled(self->capture_lifecycle_.snapshot().failed
                ? true : !self->ui_state_.camera_enabled);
            return 0;
        }
        if (LOWORD(wp) == kOverlayMinimizeId) {
            self->minimize_overlay();
            return 0;
        }
        if (LOWORD(wp) == kOverlayCloseId) {
            self->close_overlay();
            return 0;
        }
        break;
    case WM_DRAWITEM: {
        const auto* draw = reinterpret_cast<const DRAWITEMSTRUCT*>(lp);
        if (!self || !draw || draw->CtlType != ODT_BUTTON) break;
        draw_overlay_control(draw->hDC, draw->rcItem, draw->CtlID,
            self->ui_state_.camera_enabled,
            self->capture_lifecycle_.snapshot().failed,
            (draw->itemState & ODS_SELECTED) != 0,
            (draw->itemState & ODS_HOTLIGHT) != 0,
            (draw->itemState & ODS_FOCUS) != 0,
            self->controls_revealed_);
        return TRUE;
    }
    case WM_MOUSEMOVE: {
        if (self) {
            if (!self->host_leave_tracking_) {
                TRACKMOUSEEVENT tracking{};
                tracking.cbSize = sizeof(tracking);
                tracking.dwFlags = TME_LEAVE;
                tracking.hwndTrack = hwnd;
                self->host_leave_tracking_ = TrackMouseEvent(&tracking) != FALSE;
            }
            if (!self->controls_revealed_) {
                self->controls_revealed_ = true;
                for (HWND control : {self->toggle_button_, self->minimize_button_, self->close_button_})
                    if (control) InvalidateRect(control, nullptr, FALSE);
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    case WM_MOUSELEAVE:
        if (self) {
            self->host_leave_tracking_ = false;
            self->update_control_reveal();
        }
        return 0;
    case kOverlayControlStateMessage:
        if (self) self->update_control_reveal();
        return 0;
    case WM_APP + 17:
        if (self && self->toggle_button_) {
            SetWindowTextW(self->toggle_button_,
                self->capture_lifecycle_.snapshot().failed
                    ? L"Retry camera"
                    : (self->ui_state_.camera_enabled ? L"Turn camera off" : L"Turn camera on"));
            InvalidateRect(hwnd, nullptr, FALSE);
            if (self->overlay_tooltip_) {
                TOOLINFOW tool{};
                tool.cbSize = sizeof(tool);
                tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
                tool.hwnd = hwnd;
                tool.uId = reinterpret_cast<UINT_PTR>(self->toggle_button_);
                tool.lpszText = const_cast<LPWSTR>(
                    self->capture_lifecycle_.snapshot().failed
                        ? L"Retry camera access"
                        : (self->ui_state_.camera_enabled ? L"Turn camera capture off"
                                                 : L"Turn camera capture on"));
                SendMessageW(self->overlay_tooltip_, TTM_UPDATETIPTEXTW, 0,
                             reinterpret_cast<LPARAM>(&tool));
            }
            if (wp != 0 && !self->capture_lifecycle_.snapshot().failed &&
                self->ui_state_.visible && self->ui_state_.camera_enabled &&
                !self->capture_lifecycle_.snapshot().worker_active) {
                self->start_capture_worker();
            }
        }
        return 0;
    case WM_APP + 18:
        if (self) self->repaint_pending_.store(false, std::memory_order_release);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_DPICHANGED: {
        const auto* suggested = reinterpret_cast<const RECT*>(lp);
        if (suggested) SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
            suggested->right - suggested->left, suggested->bottom - suggested->top,
            SWP_NOZORDER | SWP_NOACTIVATE);
        if (self) {
            self->layout_overlay_controls();
            self->release_paint_buffer();
        }
        return 0;
    }
    case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(lp);
        if (info) {
            const UINT dpi = GetDpiForWindow(hwnd);
            info->ptMinTrackSize.x = CameraOverlaySizing::minimum_width_px(dpi);
            info->ptMaxTrackSize.x = CameraOverlaySizing::maximum_width_px(dpi);
            info->ptMinTrackSize.y = CameraOverlaySizing::minimum_height_px(dpi);
            info->ptMaxTrackSize.y = CameraOverlaySizing::maximum_height_px(dpi);
        }
        return 0;
    }
    case WM_NCHITTEST: {
        LRESULT hit = DefWindowProcW(hwnd, msg, wp, lp);
        if (hit != HTCLIENT) {
            return hit;
        }

        RECT rc{};
        GetWindowRect(hwnd, &rc);
        const int border = ui::overlay_scale_for_dpi(8, GetDpiForWindow(hwnd));
        const int x = static_cast<int>(static_cast<short>(LOWORD(lp)));
        const int y = static_cast<int>(static_cast<short>(HIWORD(lp)));

        return CameraOverlaySizing::border_hit(
            x - rc.left, y - rc.top, rc.right - rc.left, rc.bottom - rc.top, border);
    }
    case WM_SIZING: {
        auto* bounds = reinterpret_cast<RECT*>(lp);
        if (bounds) {
            // Leave the proposed rectangle unchanged: side drags alter one
            // dimension while corner drags alter both.
            return TRUE;
        }
        return FALSE;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_LBUTTONDOWN: {
        const int x = static_cast<short>(LOWORD(lp));
        const int y = static_cast<short>(HIWORD(lp));
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const RECT close_rc = ui::overlay_close_rect(rc, GetDpiForWindow(hwnd));
        if (ui::point_in_rect(close_rc, x, y)) {
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }

        RECT content_rc = rc;
        content_rc.top += ui::overlay_scale_for_dpi(kOverlayHeaderHeight, GetDpiForWindow(hwnd));
        const RECT action_rc = ui::overlay_camera_action_rect(content_rc);
        if (self && self->ui_state_.camera_enabled && !self->has_latest_frame() &&
            ui::point_in_rect(action_rc, x, y)) {
            self->open_camera_privacy_settings();
            return 0;
        }

        ReleaseCapture();
        SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
        return 0;
    }
    case WM_SIZE:
        if (self) {
            self->layout_overlay_controls();
            self->resize_capture_to_client();
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);

        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        if (w > 0 && h > 0) {
            if (self && self->ensure_paint_buffer(hdc, w, h)) {
                RECT mem_rc{ 0, 0, w, h };
                self->draw_latest_frame(self->paint_dc_, mem_rc);
                BitBlt(hdc, 0, 0, w, h, self->paint_dc_, 0, 0, SRCCOPY);
            } else {
                FillRect(hdc, &rc, GetSysColorBrush(COLOR_WINDOW));
            }
        }

        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CLOSE:
        if (self) self->close_overlay();
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void CameraOverlay::apply_preview_tuning() {
    const bool high_quality = high_quality_.load(std::memory_order_relaxed);
    const bool on_battery = on_battery_.load(std::memory_order_relaxed);
    if (!should_reapply_preview_tuning(preview_tuning_applied_,
                                       preview_tuning_on_battery_,
                                       preview_tuning_high_quality_,
                                       on_battery,
                                       high_quality)) {
        return;
    }

    const int interval = preview_interval_ms_for_profile(on_battery, high_quality);
    capture_interval_ms_.store(interval, std::memory_order_relaxed);
    preview_tuning_applied_ = true;
    preview_tuning_on_battery_ = on_battery;
    preview_tuning_high_quality_ = high_quality;
    SR_LOG_INFO(L"CameraOverlay: %s preview target ~%u fps",
                use_high_quality_preview(on_battery, high_quality) ? L"HQ" : L"efficiency",
                interval > 0 ? static_cast<unsigned>(1000 / interval) : 0u);
}

void CameraOverlay::draw_latest_frame(HDC hdc, const RECT& rc) {
    const UINT dpi = host_hwnd_ ? GetDpiForWindow(host_hwnd_) : 96;
    const int header_height = ui::overlay_scale_for_dpi(kOverlayHeaderHeight, dpi);
    HBRUSH bg = CreateSolidBrush(ui::kOverlayChrome);
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);

    RECT header_rc{rc.left, rc.top, rc.right, rc.top + header_height};
    if (header_rc.bottom > rc.bottom) {
        header_rc.bottom = rc.bottom;
    }
    HBRUSH header_bg = CreateSolidBrush(ui::kHeaderBackground);
    FillRect(hdc, &header_rc, header_bg);
    DeleteObject(header_bg);
    SetBkMode(hdc, TRANSPARENT);
    RECT content_rc = rc;
    content_rc.top = header_rc.bottom;
    if (content_rc.bottom <= content_rc.top) {
        return;
    }

    std::lock_guard<std::mutex> lock(frame_mutex_);
    if (latest_frame_.empty() || frame_width_ == 0 || frame_height_ == 0) {
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, ui::kTextMuted);
        RECT txt = content_rc;
        const RECT action_rc = ui::overlay_camera_action_rect(content_rc);
        txt.bottom = content_rc.bottom;
        const bool stopping = capture_stopping();
        const bool failed = capture_lifecycle_.snapshot().failed;
        if (!ui_state_.camera_enabled && !stopping) {
            RECT glyph = content_rc;
            InflateRect(&glyph, -(content_rc.right - content_rc.left) / 3,
                        -(content_rc.bottom - content_rc.top) / 3);
            ui::draw_icon(hdc, glyph, ui::IconGlyph::Camera, ui::kTextDisabled, true);
        } else {
            const wchar_t* message = stopping ? L"Camera stopping…" :
                (failed ? L"Camera unavailable" : L"Starting camera…");
            DrawTextW(hdc, message, -1, &txt,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        }
        if (ui_state_.camera_enabled && !capture_lifecycle_.snapshot().failed &&
            action_rc.right > action_rc.left && action_rc.bottom > action_rc.top) {
            draw_camera_settings_action(hdc, action_rc);
        }
        return;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(frame_width_);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(frame_height_); // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    const int dst_w = content_rc.right - content_rc.left;
    const int dst_h = content_rc.bottom - content_rc.top;
    const double src_ar = frame_height_ ? (static_cast<double>(frame_width_) / static_cast<double>(frame_height_)) : 1.0;
    const double dst_ar = dst_h > 0 ? (static_cast<double>(dst_w) / static_cast<double>(dst_h)) : src_ar;

    int src_x = 0;
    int src_y = 0;
    int src_w = static_cast<int>(frame_width_);
    int src_h = static_cast<int>(frame_height_);
    if (src_ar > dst_ar) {
        src_w = static_cast<int>(static_cast<double>(frame_height_) * dst_ar);
        if (src_w < 1) src_w = 1;
        src_x = (static_cast<int>(frame_width_) - src_w) / 2;
    } else if (src_ar < dst_ar) {
        src_h = static_cast<int>(static_cast<double>(frame_width_) / dst_ar);
        if (src_h < 1) src_h = 1;
        src_y = (static_cast<int>(frame_height_) - src_h) / 2;
    }

    // COLORONCOLOR keeps motion edges crisper in the small PiP window than HALFTONE.
    SetStretchBltMode(hdc, COLORONCOLOR);
    StretchDIBits(
        hdc,
        content_rc.right, content_rc.top, -dst_w, dst_h,
        src_x, src_y, src_w, src_h,
        latest_frame_.data(),
        &bmi,
        DIB_RGB_COLORS,
        SRCCOPY);

    HPEN frame_pen = CreatePen(PS_SOLID, 1, ui::kBorderStrong);
    HGDIOBJ old_pen = SelectObject(hdc, frame_pen);
    HGDIOBJ old_brush = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
    Rectangle(hdc, rc.left, rc.top, rc.right, rc.bottom);
    SelectObject(hdc, old_brush);
    SelectObject(hdc, old_pen);
    DeleteObject(frame_pen);

}

bool CameraOverlay::has_latest_frame() {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    return !latest_frame_.empty() && frame_width_ > 0 && frame_height_ > 0;
}

void CameraOverlay::open_camera_privacy_settings() {
    HINSTANCE result = ShellExecuteW(host_hwnd_,
                                     L"open",
                                     L"ms-settings:privacy-webcam",
                                     nullptr,
                                     nullptr,
                                     SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(result) <= 32) {
        SR_LOG_WARN(L"CameraOverlay: failed to open camera privacy settings: %Id",
                    reinterpret_cast<INT_PTR>(result));
    } else {
        SR_LOG_INFO(L"CameraOverlay: opened Windows camera privacy settings");
    }
}

void CameraOverlay::capture_loop() {
    auto mark_failed = [this](uint64_t generation, HRESULT error, const wchar_t* stage) {
        if (!publish_capture_failure(generation)) return;
        clear_latest_frame();
        SR_LOG_WARN(L"CameraOverlay: %s failed: 0x%08X", stage, error);
        if (host_hwnd_) PostMessageW(host_hwnd_, WM_APP + 17, 0, 0);
    };

    auto run_generation = [this](uint64_t generation) -> HRESULT {
        struct Runtime {
            bool com_initialized = false;
            bool mf_started = false;
            ~Runtime() {
                if (mf_started) MFShutdown();
                if (com_initialized) CoUninitialize();
            }
        } runtime;

        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(hr)) return hr;
        runtime.com_initialized = true;
        hr = MFStartup(MF_VERSION);
        if (FAILED(hr)) return hr;
        runtime.mf_started = true;

        ComPtr<IMFAttributes> enum_attrs;
        hr = MFCreateAttributes(&enum_attrs, 1);
        if (FAILED(hr) || !enum_attrs) return FAILED(hr) ? hr : E_OUTOFMEMORY;
        hr = enum_attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                                 MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        if (FAILED(hr)) return hr;

        IMFActivate** devices = nullptr;
        UINT32 device_count = 0;
        hr = MFEnumDeviceSources(enum_attrs.Get(), &devices, &device_count);
        if (FAILED(hr)) return hr;
        if (device_count == 0) {
            if (devices) CoTaskMemFree(devices);
            return MF_E_NOT_FOUND;
        }

        ComPtr<IMFMediaSource> source;
        struct SourceRelease {
            ComPtr<IMFMediaSource>& source;
            CameraCaptureLifecycle& lifecycle;
            ~SourceRelease() {
                if (source) {
                    const HRESULT hr = source->Shutdown();
                    if (FAILED(hr)) SR_LOG_WARN(L"CameraOverlay: media source shutdown failed: 0x%08X", hr);
                    source.Reset();
                }
                lifecycle.set_device_open(false);
            }
        } source_release{ source, capture_lifecycle_ };
        hr = devices[0]->ActivateObject(IID_PPV_ARGS(&source));
        WCHAR device_name[256]{};
        devices[0]->GetString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME,
                              device_name, _countof(device_name), nullptr);
        SR_LOG_INFO(L"CameraOverlay: using MF camera device: %s", device_name);
        for (UINT32 i = 0; i < device_count; ++i) {
            if (devices[i]) devices[i]->Release();
        }
        CoTaskMemFree(devices);
        if (FAILED(hr) || !source) return FAILED(hr) ? hr : MF_E_NOT_FOUND;
        capture_lifecycle_.set_device_open(true);

        if (!capture_is_current(generation)) {
            return S_FALSE;
        }

        UINT32 width = 0;
        UINT32 height = 0;
        UINT32 fps_num = 30;
        UINT32 fps_den = 1;
        const bool high_quality = high_quality_.load(std::memory_order_relaxed);
        const bool on_battery = on_battery_.load(std::memory_order_relaxed);

        ComPtr<CameraReadCallback> callback;
        callback.Attach(new (std::nothrow) CameraReadCallback(this, generation, 0, 0, 0));
        if (!callback || !callback->events_valid()) {
            return E_OUTOFMEMORY;
        }

        CameraD3D11Manager camera_d3d;
        {
            std::lock_guard<std::mutex> lock(d3d_resources_mutex_);
            camera_d3d.use_existing_device(shared_d3d_device_.Get(),
                                            shared_d3d_context_.Get(),
                                            shared_dxgi_manager_.Get());
        }
        const bool shared_device = camera_d3d.device && camera_d3d.context && camera_d3d.manager;
        const HRESULT d3d_hr = shared_device ? S_OK : camera_d3d.initialize();
        if (SUCCEEDED(d3d_hr)) callback->set_gpu_context(camera_d3d.context.Get());
        const bool request_hardware_path = SUCCEEDED(d3d_hr);
        if (!request_hardware_path) {
            SR_LOG_WARN(L"CameraOverlay: D3D11 Media Foundation path unavailable (0x%08X); using CPU reader",
                        d3d_hr);
        } else {
            SR_LOG_INFO(L"CameraOverlay: %s D3D11 device for Media Foundation (device=%p)",
                        shared_device ? L"sharing recorder" : L"using private fallback",
                        camera_d3d.device.Get());
        }

        auto create_reader = [&](bool hardware_path, ComPtr<IMFSourceReader>& reader) -> HRESULT {
            ComPtr<IMFAttributes> reader_attrs;
            HRESULT create_hr = MFCreateAttributes(&reader_attrs, hardware_path ? 6 : 4);
            if (FAILED(create_hr) || !reader_attrs)
                return FAILED(create_hr) ? create_hr : E_OUTOFMEMORY;
            create_hr = reader_attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
            // SourceRelease below is the single explicit owner of media-source
            // shutdown. Prevent the Source Reader from shutting it down on release.
            if (SUCCEEDED(create_hr)) create_hr = reader_attrs->SetUINT32(
                MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN, TRUE);
            if (SUCCEEDED(create_hr)) create_hr = reader_attrs->SetUnknown(
                MF_SOURCE_READER_ASYNC_CALLBACK, callback.Get());
            if (hardware_path && SUCCEEDED(create_hr)) {
                create_hr = reader_attrs->SetUnknown(MF_SOURCE_READER_D3D_MANAGER,
                                                      camera_d3d.manager.Get());
                if (SUCCEEDED(create_hr)) create_hr = reader_attrs->SetUINT32(
                    MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
                // The legacy video-processing attribute conflicts with the
                // DXGI manager. Advanced processing can add a GPU-backed video
                // processor for NV12/YUV-to-RGB conversion instead.
                if (SUCCEEDED(create_hr)) create_hr = reader_attrs->SetUINT32(
                    MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
                if (SUCCEEDED(create_hr)) create_hr = reader_attrs->SetUINT32(
                    MF_SOURCE_READER_DISABLE_DXVA, FALSE);
            } else if (SUCCEEDED(create_hr)) {
                // Keep the established reader path as a fallback for devices
                // whose transforms do not accept the D3D manager.
                create_hr = reader_attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
            }
            if (FAILED(create_hr)) return create_hr;
            return MFCreateSourceReaderFromMediaSource(source.Get(), reader_attrs.Get(), &reader);
        };

        ComPtr<IMFSourceReader> reader;
        bool hardware_path_active = request_hardware_path;
        hr = create_reader(hardware_path_active, reader);
        const bool selected_hardware_format = SUCCEEDED(hr) && reader &&
            choose_camera_format(reader.Get(), on_battery, high_quality,
                                 width, height, fps_num, fps_den) && width != 0 && height != 0;
        if (!selected_hardware_format && hardware_path_active) {
            SR_LOG_WARN(L"CameraOverlay: D3D11 reader/format setup failed (0x%08X); retrying CPU reader",
                        FAILED(hr) ? hr : MF_E_INVALIDMEDIATYPE);
            reader.Reset();
            width = height = 0;
            fps_num = 30;
            fps_den = 1;
            hardware_path_active = false;
            hr = create_reader(false, reader);
        }
        if (FAILED(hr) || !reader || width == 0 || height == 0) {
            if (!reader || width == 0 || height == 0) {
                if (reader && !hardware_path_active)
                    choose_camera_format(reader.Get(), on_battery, high_quality,
                                         width, height, fps_num, fps_den);
            }
            if (FAILED(hr) || !reader || width == 0 || height == 0) {
                reader.Reset();
                return FAILED(hr) ? hr : MF_E_INVALIDMEDIATYPE;
            }
        }
        SR_LOG_INFO(L"CameraOverlay: %s Source Reader selected %ux%u at %u/%u fps (RGB32 preview output)",
                    hardware_path_active ? L"D3D11-manager requested" : L"CPU fallback",
                    width, height, fps_num, fps_den);

        LONG stride = static_cast<LONG>(width * 4u);
        ComPtr<IMFMediaType> actual_type;
        hr = reader->GetCurrentMediaType(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &actual_type);
        if (SUCCEEDED(hr) && actual_type) {
            UINT32 actual_width = 0, actual_height = 0;
            if (SUCCEEDED(MFGetAttributeSize(actual_type.Get(), MF_MT_FRAME_SIZE,
                                             &actual_width, &actual_height)) &&
                actual_width > 0 && actual_height > 0) {
                width = actual_width;
                height = actual_height;
            }
            UINT32 actual_stride = 0;
            if (SUCCEEDED(actual_type->GetUINT32(MF_MT_DEFAULT_STRIDE,
                                                 &actual_stride)) && actual_stride != 0) {
                stride = static_cast<LONG>(actual_stride);
            }
        }
        callback->set_format(width, height, stride);
        callback->set_reader(reader.Get());

        if (!capture_is_current(generation)) {
            callback->set_reader(nullptr);
            reader.Reset();
            return S_FALSE;
        }

        {
            std::lock_guard<std::mutex> lock(reader_mutex_);
            active_callback_ = callback.Get();
            active_callback_->AddRef();
        }
        hr = callback->begin_read();
        if (FAILED(hr)) {
            // In async mode ReadSample can fail synchronously. No callback is
            // owed for a request that was not accepted, so never wait for one.
            callback->complete_initial_read_failure(hr);
            callback->detach_owner();
            std::lock_guard<std::mutex> lock(reader_mutex_);
            if (active_callback_ == callback.Get()) {
                active_callback_ = nullptr;
                callback->Release();
            }
            callback->set_reader(nullptr);
            reader.Reset();
            return hr;
        }

        // A stop during initialization is remembered. Flush cancels the outstanding
        // asynchronous read and OnFlush is the ownership boundary before teardown.
        if (!capture_is_current(generation)) {
            callback->request_stop();
        }
        callback->wait_for_shutdown();
        const HRESULT terminal = callback->terminal_status();
        callback->detach_owner();

        {
            std::lock_guard<std::mutex> lock(reader_mutex_);
            if (active_callback_ == callback.Get()) {
                active_callback_ = nullptr;
                callback->Release();
            }
        }
        callback->set_reader(nullptr); // Break the temporary reader/callback reference cycle.
        reader.Reset();
        return terminal;
    };

    for (;;) {
        const auto before = capture_lifecycle_.snapshot();
        if (before.shutting_down || !before.requested) break;
        const uint64_t generation = before.generation;
        clear_latest_frame();
        const HRESULT hr = run_generation(generation);
        const auto after = capture_lifecycle_.snapshot();
        if (after.requested && after.generation != generation) {
            continue; // A rapid toggle or profile change requests a clean re-open.
        }
        if (FAILED(hr) && after.requested) {
            mark_failed(generation, hr, L"camera capture");
        }
        if (!after.requested || FAILED(hr) || hr == S_FALSE) break;
    }

    const bool reconcile_requested_start = capture_lifecycle_.worker_finished();
    // The UI thread reconciles a start request that raced with worker exit.
    if (host_hwnd_) PostMessageW(host_hwnd_, WM_APP + 17,
                                 reconcile_requested_start ? 1 : 0, 0);
    if (shutdown_deferred_.load(std::memory_order_acquire) &&
        capture_lifecycle_.shutdown_complete() && owner_) {
        PostMessageW(owner_, kCameraShutdownCompleteMessage, 0, 0);
    }
}

void CameraOverlay::process_camera_sample(IMFSample* sample,
                                          IMFSourceReader*,
                                          uint64_t generation,
                                          UINT32 width,
                                          UINT32 height,
                                          LONG default_stride,
                                          ID3D11DeviceContext* d3d_context,
                                          ComPtr<ID3D11Texture2D>& readback_texture,
                                          bool update_preview,
                                          UINT64& generation_for_buffer_report,
                                          int& last_buffer_kind,
                                          DXGI_FORMAT& last_buffer_format,
                                          bool& last_buffer_same_device,
                                          UINT32& last_buffer_width,
                                          UINT32& last_buffer_height,
                                          std::vector<uint8_t>& reusable_frame) {
    if (!sample || width == 0 || height == 0 || width > 4096 || height > 2160 ||
        !capture_is_current(generation)) return;

    constexpr size_t kBytesPerPixel = 4;
    if (static_cast<size_t>(width) > SIZE_MAX / kBytesPerPixel) return;
    const size_t row_bytes = static_cast<size_t>(width) * kBytesPerPixel;
    if (static_cast<size_t>(height) > SIZE_MAX / row_bytes) return;
    const size_t frame_bytes = row_bytes * static_cast<size_t>(height);
    try {
        // Allocate before locking a Media Foundation buffer. The callback must
        // not unwind through COM or leave a locked buffer if allocation fails.
        if (update_preview) reusable_frame.resize(frame_bytes);
    } catch (const std::bad_alloc&) {
        SR_LOG_WARN(L"CameraOverlay: unable to allocate %llu-byte preview frame",
                    static_cast<unsigned long long>(frame_bytes));
        return;
    }

    bool copied = false;
    int observed_buffer_kind = 0;
    DXGI_FORMAT observed_format = DXGI_FORMAT_UNKNOWN;
    bool observed_same_device = false;
    UINT32 observed_width = 0;
    UINT32 observed_height = 0;
    bool mailbox_published = false;
    std::shared_ptr<CameraFrameMailbox> mailbox;
    {
        std::lock_guard<std::mutex> lock(d3d_resources_mutex_);
        mailbox = camera_frame_mailbox_;
    }
    ComPtr<ID3D11Device> destination_device;
    if (d3d_context) d3d_context->GetDevice(&destination_device);

    DWORD buffer_count = 0;
    if (SUCCEEDED(sample->GetBufferCount(&buffer_count))) {
        for (DWORD index = 0; index < buffer_count; ++index) {
            ComPtr<IMFMediaBuffer> candidate;
            if (FAILED(sample->GetBufferByIndex(index, &candidate)) || !candidate) continue;
            ComPtr<IMFDXGIBuffer> dxgi_buffer;
            if (FAILED(candidate.As(&dxgi_buffer)) || !dxgi_buffer) continue;

            observed_buffer_kind = 1;
            ComPtr<ID3D11Texture2D> texture;
            UINT subresource = 0;
            HRESULT hr = dxgi_buffer->GetResource(IID_PPV_ARGS(&texture));
            if (SUCCEEDED(hr)) hr = dxgi_buffer->GetSubresourceIndex(&subresource);
            if (SUCCEEDED(hr) && texture) {
                D3D11_TEXTURE2D_DESC source_desc{};
                texture->GetDesc(&source_desc);
                observed_format = source_desc.Format;
                observed_width = source_desc.Width;
                observed_height = source_desc.Height;
                ComPtr<ID3D11Device> source_device;
                texture->GetDevice(&source_device);
                observed_same_device = source_device && destination_device &&
                    source_device.Get() == destination_device.Get();

                // Publish each GPU-backed camera sample before any preview-only
                // readback. Retaining the IMF buffer keeps the decoder surface leased.
                const bool gpu_camera_rgb_format =
                    source_desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                    source_desc.Format == DXGI_FORMAT_B8G8R8X8_UNORM;
                if (mailbox && observed_same_device && gpu_camera_rgb_format &&
                    source_desc.SampleDesc.Count == 1 &&
                    subresource < source_desc.ArraySize * source_desc.MipLevels) {
                    mailbox->publish(texture.Get(), candidate.Get(),
                        source_desc.Width, source_desc.Height,
                        source_desc.Format, subresource);
                    mailbox_published = true;
                    const bool should_exclude = recording_composition_enabled_.load(
                        std::memory_order_acquire) && ui_state_.camera_enabled &&
                        mailbox->snapshot().gpu_composition_active;
                    bool was_excluded = composition_exclusion_applied_.load(
                        std::memory_order_acquire);
                    if (host_hwnd_ && should_exclude != was_excluded &&
                        composition_exclusion_applied_.compare_exchange_strong(
                            was_excluded, should_exclude, std::memory_order_acq_rel)) {
                        if (!SetWindowDisplayAffinity(host_hwnd_,
                                should_exclude ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE)) {
                            composition_exclusion_applied_.store(was_excluded,
                                std::memory_order_release);
                            SR_LOG_WARN(L"CameraOverlay: display-capture exclusion update failed: %u",
                                        GetLastError());
                        } else {
                            SR_LOG_INFO(L"event=camera_preview_excluded_from_desktop_capture active=%u",
                                        should_exclude ? 1u : 0u);
                        }
                    }
                }

                const bool supported_gpu_rgb = observed_same_device &&
                    source_desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM &&
                    source_desc.Width >= width && source_desc.Height >= height &&
                    source_desc.SampleDesc.Count == 1 && d3d_context;
                if (update_preview && supported_gpu_rgb) {
                    D3D11_TEXTURE2D_DESC readback_desc = source_desc;
                    readback_desc.MipLevels = 1;
                    readback_desc.ArraySize = 1;
                    readback_desc.Usage = D3D11_USAGE_STAGING;
                    readback_desc.BindFlags = 0;
                    readback_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    readback_desc.MiscFlags = 0;
                    readback_desc.SampleDesc.Count = 1;
                    readback_desc.SampleDesc.Quality = 0;
                    bool rebuild_readback = !readback_texture;
                    if (readback_texture) {
                        D3D11_TEXTURE2D_DESC current{};
                        readback_texture->GetDesc(&current);
                        rebuild_readback = current.Width != readback_desc.Width ||
                            current.Height != readback_desc.Height ||
                            current.Format != readback_desc.Format;
                    }
                    if (rebuild_readback) {
                        readback_texture.Reset();
                        if (FAILED(destination_device->CreateTexture2D(
                                &readback_desc, nullptr, &readback_texture))) {
                            readback_texture.Reset();
                        }
                    }
                    if (readback_texture) {
                        d3d_context->CopySubresourceRegion(readback_texture.Get(), 0,
                            0, 0, 0, texture.Get(), subresource, nullptr);
                        D3D11_MAPPED_SUBRESOURCE mapped{};
                        hr = d3d_context->Map(readback_texture.Get(), 0,
                                              D3D11_MAP_READ,
                                              D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
                        if (SUCCEEDED(hr) && mapped.pData && mapped.RowPitch >= row_bytes) {
                            for (UINT32 row = 0; row < height; ++row) {
                                const auto* source = static_cast<const BYTE*>(mapped.pData) +
                                    static_cast<size_t>(row) * mapped.RowPitch;
                                std::memcpy(reusable_frame.data() +
                                    static_cast<size_t>(row) * row_bytes, source, row_bytes);
                            }
                            copied = true;
                            d3d_context->Unmap(readback_texture.Get(), 0);
                        } else if (SUCCEEDED(hr)) {
                            d3d_context->Unmap(readback_texture.Get(), 0);
                        } else if (CameraOverlay::preview_readback_is_busy(hr)) {
                            // Preview is opportunistic. Never block the shared
                            // immediate context while WGC and recording use it.
                            // A later camera sample will schedule a fresh copy.
                            const uint64_t skipped =
                                preview_readback_busy_count_.fetch_add(
                                    1, std::memory_order_relaxed) + 1;
                            if (skipped == 1 || (skipped % 100) == 0) {
                                SR_LOG_INFO(L"event=camera_preview_readback_skipped reason=gpu_busy count=%llu",
                                    static_cast<unsigned long long>(skipped));
                            }
                        } else {
                            SR_LOG_WARN(L"event=camera_preview_readback_failed hr=0x%08X",
                                        static_cast<unsigned>(hr));
                        }
                    }
                }
            }
            break; // A sample normally has one video buffer; inspect only the first DXGI surface.
        }
    }

    // A media-type/device change can replace the shareable DXGI sample with a
    // system-memory or incompatible surface. Do not keep compositing an old
    // camera image or hide the fallback preview in that case.
    if (!mailbox_published && mailbox &&
        recording_composition_enabled_.load(std::memory_order_acquire)) {
        const auto previous = mailbox->snapshot();
        if (previous.texture || previous.gpu_composition_active) {
            mailbox->clear();
            const bool was_excluded = composition_exclusion_applied_.exchange(
                false, std::memory_order_acq_rel);
            if (was_excluded && host_hwnd_) {
                if (!SetWindowDisplayAffinity(host_hwnd_, WDA_NONE)) {
                    composition_exclusion_applied_.store(true, std::memory_order_release);
                    SR_LOG_WARN(L"CameraOverlay: failed to restore preview after camera GPU path fallback: %u",
                                GetLastError());
                }
            }
            SR_LOG_WARN(L"event=camera_gpu_composition active=0 reason=camera_sample_not_shareable memory_kind=%s format=0x%08X same_recorder_device=%u; retaining desktop-preview fallback",
                observed_buffer_kind ? L"DXGI" : L"system-memory",
                static_cast<unsigned>(observed_format),
                observed_same_device ? 1u : 0u);
        }
    }

    if (generation_for_buffer_report != generation ||
        last_buffer_kind != observed_buffer_kind || last_buffer_format != observed_format ||
        last_buffer_same_device != observed_same_device ||
        last_buffer_width != observed_width || last_buffer_height != observed_height) {
        SR_LOG_INFO(L"CameraOverlay: sample_buffer generation=%llu kind=%s format=0x%08X size=%ux%u same_recorder_device=%u gpu_readback=%u",
            static_cast<unsigned long long>(generation),
            observed_buffer_kind ? L"DXGI" : L"system-memory",
            static_cast<unsigned>(observed_format), observed_width, observed_height,
            observed_same_device ? 1u : 0u, copied ? 1u : 0u);
        generation_for_buffer_report = generation;
        last_buffer_kind = observed_buffer_kind;
        last_buffer_format = observed_format;
        last_buffer_same_device = observed_same_device;
        last_buffer_width = observed_width;
        last_buffer_height = observed_height;
    }

    if (recording_composition_enabled_.load(std::memory_order_acquire)) {
        bool expected = false;
        if (recording_camera_buffer_reported_.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel)) {
            const auto current = mailbox ? mailbox->snapshot() : CameraFrameMailbox::Snapshot{};
            SR_LOG_INFO(L"event=camera_sample_memory_during_recording generation=%llu kind=%s texture_format=0x%08X texture_size=%ux%u same_recorder_device=%u mailbox_published=%u mailbox_sequence=%llu preview_update=%u",
                static_cast<unsigned long long>(generation),
                observed_buffer_kind ? L"DXGI" : L"system-memory",
                static_cast<unsigned>(observed_format), observed_width,
                observed_height, observed_same_device ? 1u : 0u,
                mailbox_published ? 1u : 0u,
                static_cast<unsigned long long>(current.sequence),
                update_preview ? 1u : 0u);
        }
    }

    if (!update_preview) return;

    if (!copied) {
        ComPtr<IMFMediaBuffer> buffer;
        HRESULT hr = sample->ConvertToContiguousBuffer(&buffer);
        if (FAILED(hr) || !buffer) return;
        ComPtr<IMF2DBuffer> buffer_2d;
        if (SUCCEEDED(buffer.As(&buffer_2d)) && buffer_2d) {
            DWORD current_len = 0;
            const HRESULT length_hr = buffer->GetCurrentLength(&current_len);
            BYTE* scan0 = nullptr;
            LONG stride = 0;
            hr = buffer_2d->Lock2D(&scan0, &stride);
            if (SUCCEEDED(hr)) {
                if (scan0 && stride != 0) {
                    const int64_t pitch = static_cast<int64_t>(stride);
                    const uint64_t pitch_magnitude = static_cast<uint64_t>(
                        pitch < 0 ? -pitch : pitch);
                    const size_t rows_before_last = static_cast<size_t>(height - 1);
                    const bool pitch_fits_pointer = rows_before_last == 0 ||
                        pitch_magnitude <= static_cast<uint64_t>(
                            std::numeric_limits<ptrdiff_t>::max()) / rows_before_last;
                    const bool buffer_covers_rows = SUCCEEDED(length_hr) &&
                        pitch_magnitude >= row_bytes && row_bytes <= current_len &&
                        (rows_before_last == 0 || pitch_magnitude <=
                            (static_cast<size_t>(current_len) - row_bytes) / rows_before_last);
                    if (pitch_fits_pointer && buffer_covers_rows) {
                        const ptrdiff_t signed_stride = static_cast<ptrdiff_t>(stride);
                        for (UINT32 row = 0; row < height; ++row) {
                            const BYTE* src = scan0 + static_cast<ptrdiff_t>(row) * signed_stride;
                            std::memcpy(reusable_frame.data() + static_cast<size_t>(row) * row_bytes,
                                        src, row_bytes);
                        }
                        copied = true;
                    }
                }
                const HRESULT unlock_hr = buffer_2d->Unlock2D();
                if (FAILED(unlock_hr)) {
                    SR_LOG_WARN(L"CameraOverlay: Unlock2D failed: 0x%08X", unlock_hr);
                    return;
                }
            }
        }

        if (!copied) {
            BYTE* data = nullptr;
            DWORD max_len = 0, current_len = 0;
            hr = buffer->Lock(&data, &max_len, &current_len);
            if (SUCCEEDED(hr)) {
                if (data && current_len > 0) {
                    const int64_t stride = default_stride != 0
                        ? static_cast<int64_t>(default_stride)
                        : static_cast<int64_t>(row_bytes);
                    copied = copy_camera_rgba_rows(data, current_len, stride,
                                                   width, height, reusable_frame);
                }
                const HRESULT unlock_hr = buffer->Unlock();
                if (FAILED(unlock_hr)) {
                    SR_LOG_WARN(L"CameraOverlay: buffer Unlock failed: 0x%08X", unlock_hr);
                    copied = false;
                }
            }
        }
    }

    if (!copied || !capture_is_current(generation)) return;

    {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        if (!capture_is_current(generation)) return;
        latest_frame_.swap(reusable_frame);
        frame_width_ = width;
        frame_height_ = height;
    }
    request_overlay_repaint();
}

void CameraOverlay::request_overlay_repaint() {
    if (!host_hwnd_ || repaint_pending_.exchange(true, std::memory_order_acq_rel)) return;
    if (!PostMessageW(host_hwnd_, WM_APP + 18, 0, 0)) {
        repaint_pending_.store(false, std::memory_order_release);
    }
}
bool CameraOverlay::start(HWND owner) {
    ensure_overlay_window(owner);
    if (!host_hwnd_) return false;
    set_camera_enabled(true);
    return true;
}

void CameraOverlay::ensure_overlay_window(HWND owner) {
    if (owner) owner_ = owner;
    if (host_hwnd_) return;

    static INIT_ONCE class_once = INIT_ONCE_STATIC_INIT;
    const BOOL class_ready = InitOnceExecuteOnce(&class_once, [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = HostWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = L"SRCameraOverlayHost";
        if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return FALSE;
        return TRUE;
    }, nullptr, nullptr);
    if (!class_ready) {
        SR_LOG_ERROR(L"CameraOverlay: window class registration failed: %u", GetLastError());
        return;
    }

    constexpr int logical_width = 280;
    constexpr int logical_height = 210;
    const UINT dpi = owner_ ? GetDpiForWindow(owner_) : GetDpiForSystem();
    RECT initial_bounds{0, 0, ui::overlay_scale_for_dpi(logical_width, dpi),
                        ui::overlay_scale_for_dpi(logical_height, dpi)};
    AdjustWindowRectExForDpi(&initial_bounds, WS_POPUP | WS_THICKFRAME, FALSE,
                             WS_EX_TOPMOST | WS_EX_TOOLWINDOW, dpi);
    const int width = initial_bounds.right - initial_bounds.left;
    const int height = initial_bounds.bottom - initial_bounds.top;
    int x = ui::overlay_scale_for_dpi(40, dpi);
    int y = ui::overlay_scale_for_dpi(40, dpi);
    if (owner_) {
        RECT owner_rect{};
        if (GetWindowRect(owner_, &owner_rect)) {
            x = owner_rect.right + ui::overlay_scale_for_dpi(12, dpi);
            y = owner_rect.top;
        }
    }

    host_hwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        L"SRCameraOverlayHost", L"Camera overlay",
        WS_POPUP | WS_THICKFRAME,
        x, y, width, height,
        nullptr, nullptr, GetModuleHandleW(nullptr), this);
    if (!host_hwnd_) {
        SR_LOG_ERROR(L"CameraOverlay: host window create failed: %u", GetLastError());
        return;
    }

    overlay_font_ = CreateFontW(
        -ui::overlay_scale_for_dpi(12, dpi), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    const DWORD button_style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW | BS_NOTIFY;
    toggle_button_ = CreateWindowW(L"BUTTON", L"Turn camera off", button_style,
        0, 0, 0, 0, host_hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kOverlayToggleId)),
        GetModuleHandleW(nullptr), nullptr);
    minimize_button_ = CreateWindowW(L"BUTTON", L"Minimize camera preview", button_style,
        0, 0, 0, 0, host_hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kOverlayMinimizeId)),
        GetModuleHandleW(nullptr), nullptr);
    close_button_ = CreateWindowW(L"BUTTON", L"Close camera preview", button_style,
        0, 0, 0, 0, host_hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kOverlayCloseId)),
        GetModuleHandleW(nullptr), nullptr);
    if (!toggle_button_ || !minimize_button_ || !close_button_) {
        SR_LOG_ERROR(L"CameraOverlay: overlay control creation failed: %u", GetLastError());
        DestroyWindow(host_hwnd_);
        host_hwnd_ = nullptr;
        toggle_button_ = nullptr;
        minimize_button_ = nullptr;
        close_button_ = nullptr;
        if (overlay_font_) {
            DeleteObject(overlay_font_);
            overlay_font_ = nullptr;
        }
        return;
    }
    SetWindowSubclass(toggle_button_, overlay_control_subclass, 1,
                      reinterpret_cast<DWORD_PTR>(&toggle_leave_tracking_));
    SetWindowSubclass(minimize_button_, overlay_control_subclass, 1,
                      reinterpret_cast<DWORD_PTR>(&minimize_leave_tracking_));
    SetWindowSubclass(close_button_, overlay_control_subclass, 1,
                      reinterpret_cast<DWORD_PTR>(&close_leave_tracking_));
    for (HWND button : {toggle_button_, minimize_button_, close_button_}) {
        if (button && overlay_font_) SendMessageW(button, WM_SETFONT,
            reinterpret_cast<WPARAM>(overlay_font_), TRUE);
    }

    overlay_tooltip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
        host_hwnd_, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (overlay_tooltip_) {
        TOOLINFOW tool{};
        tool.cbSize = sizeof(tool);
        tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        tool.hwnd = host_hwnd_;
        tool.uId = reinterpret_cast<UINT_PTR>(toggle_button_);
        tool.lpszText = const_cast<LPWSTR>(L"Turn camera capture off");
        SendMessageW(overlay_tooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
        tool.uId = reinterpret_cast<UINT_PTR>(minimize_button_);
        tool.lpszText = const_cast<LPWSTR>(L"Hide overlay and suspend camera capture");
        SendMessageW(overlay_tooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
        tool.uId = reinterpret_cast<UINT_PTR>(close_button_);
        tool.lpszText = const_cast<LPWSTR>(L"Close overlay and turn camera off");
        SendMessageW(overlay_tooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
    }

    running_ = true;
    layout_overlay_controls();
    SR_LOG_INFO(L"CameraOverlay: overlay window initialized");
}

void CameraOverlay::show(HWND owner) {
    ensure_overlay_window(owner);
    if (!host_hwnd_) return;
    ui_state_.shown();
    ShowWindow(host_hwnd_, SW_SHOWNOACTIVATE);
    SetWindowPos(host_hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE);
    layout_overlay_controls();
    resize_capture_to_client();
    on_battery_.store(detect_on_battery(), std::memory_order_relaxed);
    apply_preview_tuning();
    if (ui_state_.camera_enabled) start_capture_worker();
    if (toggle_button_) SetWindowTextW(toggle_button_,
        capture_lifecycle_.snapshot().failed ? L"Retry camera access" :
        (ui_state_.camera_enabled ? L"Turn camera off" : L"Turn camera on"));
}

void CameraOverlay::set_camera_enabled(bool enabled) {
    if (enabled) {
        ui_state_.camera_enabled = true;
        if (!ui_state_.visible) show(owner_);
        else start_capture_worker();
    } else {
        ui_state_.camera_enabled = false;
        request_capture_stop(true);
    }
    if (toggle_button_) SetWindowTextW(toggle_button_,
        capture_lifecycle_.snapshot().failed ? L"Retry camera access" :
        (ui_state_.camera_enabled ? L"Turn camera off" : L"Turn camera on"));
    if (overlay_tooltip_ && toggle_button_) {
        TOOLINFOW tool{};
        tool.cbSize = sizeof(tool);
        tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        tool.hwnd = host_hwnd_;
        tool.uId = reinterpret_cast<UINT_PTR>(toggle_button_);
        tool.lpszText = const_cast<LPWSTR>(ui_state_.camera_enabled
            ? L"Turn camera capture off" : L"Turn camera capture on");
        SendMessageW(overlay_tooltip_, TTM_UPDATETIPTEXTW, 0,
                     reinterpret_cast<LPARAM>(&tool));
    }
    if (host_hwnd_) InvalidateRect(host_hwnd_, nullptr, FALSE);
}

void CameraOverlay::handle_main_camera_button(HWND owner) {
    switch (ui_state_.main_action()) {
    case CameraOverlayUiState::MainAction::Restore:
        show(owner); // Keep the previous On/Off preference after minimizing.
        break;
    case CameraOverlayUiState::MainAction::OpenAndEnable:
        ensure_overlay_window(owner);
        ui_state_.camera_enabled = true;
        show(owner);
        break;
    case CameraOverlayUiState::MainAction::ToggleCamera:
        set_camera_enabled(capture_failed() || !ui_state_.camera_enabled);
        break;
    }
}

void CameraOverlay::minimize_overlay() {
    if (!host_hwnd_ || !ui_state_.visible) return;
    ui_state_.minimize();
    ShowWindow(host_hwnd_, SW_HIDE);
    if (!recording_composition_enabled_.load(std::memory_order_acquire))
        request_capture_stop(true); // Keep the camera preference; reacquire on restore.
    release_paint_buffer();
}

void CameraOverlay::close_overlay() {
    ui_state_.close();
    request_capture_stop(true);
    if (host_hwnd_) ShowWindow(host_hwnd_, SW_HIDE);
    release_paint_buffer();
}

void CameraOverlay::layout_overlay_controls() {
    if (!host_hwnd_) return;
    RECT rc{};
    GetClientRect(host_hwnd_, &rc);
    const UINT dpi = GetDpiForWindow(host_hwnd_);
    const RECT toggle = ui::overlay_camera_toggle_rect(rc, dpi);
    const RECT minimize = ui::overlay_minimize_rect(rc, dpi);
    const RECT close = ui::overlay_close_rect(rc, dpi);
    auto place = [](HWND hwnd, const RECT& r) {
        if (hwnd) SetWindowPos(hwnd, nullptr, r.left, r.top,
            r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
    };
    place(toggle_button_, toggle);
    place(minimize_button_, minimize);
    place(close_button_, close);
}

void CameraOverlay::update_control_reveal() {
    if (!host_hwnd_) return;
    POINT cursor{};
    RECT host_rect{};
    const bool cursor_inside = GetCursorPos(&cursor) && GetWindowRect(host_hwnd_, &host_rect) &&
        PtInRect(&host_rect, cursor) != FALSE;
    const HWND focus = GetFocus();
    const bool control_focused = focus && IsChild(host_hwnd_, focus);
    const bool reveal = should_reveal_controls(cursor_inside, control_focused);
    if (reveal == controls_revealed_) return;
    controls_revealed_ = reveal;
    for (HWND control : {toggle_button_, minimize_button_, close_button_})
        if (control) InvalidateRect(control, nullptr, FALSE);
}

bool CameraOverlay::ensure_paint_buffer(HDC reference, int width, int height) {
    if (paint_dc_ && paint_bitmap_ && paint_width_ == width && paint_height_ == height) return true;
    release_paint_buffer();
    paint_dc_ = CreateCompatibleDC(reference);
    if (!paint_dc_) return false;
    paint_bitmap_ = CreateCompatibleBitmap(reference, width, height);
    if (!paint_bitmap_) {
        DeleteDC(paint_dc_);
        paint_dc_ = nullptr;
        return false;
    }
    SelectObject(paint_dc_, paint_bitmap_);
    paint_width_ = width;
    paint_height_ = height;
    return true;
}

void CameraOverlay::release_paint_buffer() {
    if (paint_dc_) DeleteDC(paint_dc_);
    if (paint_bitmap_) DeleteObject(paint_bitmap_);
    paint_dc_ = nullptr;
    paint_bitmap_ = nullptr;
    paint_width_ = 0;
    paint_height_ = 0;
}

void CameraOverlay::clear_latest_frame() {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    std::vector<uint8_t>().swap(latest_frame_);
    frame_width_ = 0;
    frame_height_ = 0;
}

void CameraOverlay::request_capture_stop(bool clear_frame) {
    capture_lifecycle_.request_stop();
    CameraReadCallback* callback = nullptr;
    {
        std::lock_guard<std::mutex> lock(reader_mutex_);
        callback = active_callback_;
        if (callback) callback->AddRef();
    }
    if (callback) {
        const HRESULT hr = callback->request_stop();
        if (FAILED(hr)) SR_LOG_WARN(L"CameraOverlay: asynchronous Source Reader flush failed: 0x%08X", hr);
        callback->Release();
    }
    if (clear_frame) {
        clear_latest_frame();
        if (!ui_state_.camera_enabled ||
            !recording_composition_enabled_.load(std::memory_order_acquire)) {
            std::shared_ptr<CameraFrameMailbox> mailbox;
            { std::lock_guard<std::mutex> lock(d3d_resources_mutex_); mailbox = camera_frame_mailbox_; }
            if (mailbox) mailbox->clear();
        }
    }
    if (host_hwnd_) PostMessageW(host_hwnd_, WM_APP + 17, 0, 0);
}

void CameraOverlay::start_capture_worker() {
    if (!should_capture(ui_state_.visible, ui_state_.camera_enabled,
                        recording_composition_enabled_.load(std::memory_order_acquire)) ||
        !capture_lifecycle_.request_start()) return;
    if (capture_thread_.joinable()) capture_thread_.join(); // Prior worker published inactive under the same state lock.
    try {
        capture_thread_ = std::thread(&CameraOverlay::capture_loop, this);
    } catch (...) {
        capture_lifecycle_.worker_launch_failed();
        SR_LOG_ERROR(L"CameraOverlay: could not start capture worker");
    }
}

bool CameraOverlay::publish_capture_failure(uint64_t generation) {
    return capture_lifecycle_.publish_failure(generation);
}

bool CameraOverlay::capture_is_current(uint64_t generation) const {
    const auto state = capture_lifecycle_.snapshot();
    return should_publish_sample(state.requested, generation, state.generation);
}

void CameraOverlay::restart_capture_worker() {
    const auto before = capture_lifecycle_.snapshot();
    if (!before.requested) return;
    capture_lifecycle_.restart_requested();
    clear_latest_frame();
    request_overlay_repaint();
    CameraReadCallback* callback = nullptr;
    {
        std::lock_guard<std::mutex> lock(reader_mutex_);
        callback = active_callback_;
        if (callback) callback->AddRef();
    }
    if (callback) {
        const HRESULT hr = callback->request_stop();
        if (FAILED(hr)) SR_LOG_WARN(L"CameraOverlay: profile-change flush failed: 0x%08X", hr);
        callback->Release();
    } else if (!capture_lifecycle_.snapshot().worker_active) {
        start_capture_worker();
    }
}

void CameraOverlay::set_high_quality(bool enabled) {
    const bool previous = high_quality_.exchange(enabled, std::memory_order_acq_rel);
    if (previous == enabled) return;
    preview_tuning_applied_ = false;
    apply_preview_tuning();
    if (ui_state_.camera_enabled && ui_state_.visible) restart_capture_worker();
}

bool CameraOverlay::set_shared_d3d_resources(ID3D11Device* device,
                                            ID3D11DeviceContext* context,
                                            IMFDXGIDeviceManager* manager) {
    std::lock_guard<std::mutex> lock(d3d_resources_mutex_);
    if (capture_lifecycle_.snapshot().worker_active) return false;
    shared_d3d_device_ = device;
    shared_d3d_context_ = context;
    shared_dxgi_manager_ = manager;
    return device && context && manager;
}

void CameraOverlay::set_camera_frame_mailbox(std::shared_ptr<CameraFrameMailbox> mailbox) {
    std::lock_guard<std::mutex> lock(d3d_resources_mutex_);
    camera_frame_mailbox_ = std::move(mailbox);
}

void CameraOverlay::set_recording_composition_enabled(bool enabled) {
    const bool was_enabled = recording_composition_enabled_.exchange(
        enabled, std::memory_order_acq_rel);
    if (enabled && !was_enabled) {
        recording_camera_sample_reported_.store(false, std::memory_order_release);
        recording_camera_buffer_reported_.store(false, std::memory_order_release);
    }
    if (!enabled) {
        if (host_hwnd_ && !SetWindowDisplayAffinity(host_hwnd_, WDA_NONE)) {
            SR_LOG_WARN(L"CameraOverlay: could not restore preview in desktop capture: %u", GetLastError());
        }
        composition_exclusion_applied_.store(false, std::memory_order_release);
    } else if (ui_state_.camera_enabled && host_hwnd_) {
        std::shared_ptr<CameraFrameMailbox> mailbox;
        { std::lock_guard<std::mutex> lock(d3d_resources_mutex_); mailbox = camera_frame_mailbox_; }
        const bool can_exclude = mailbox && mailbox->snapshot().gpu_composition_active;
        if (can_exclude && SetWindowDisplayAffinity(host_hwnd_, WDA_EXCLUDEFROMCAPTURE)) {
            composition_exclusion_applied_.store(true, std::memory_order_release);
        }
    }
    if (should_capture(ui_state_.visible, ui_state_.camera_enabled, enabled)) start_capture_worker();
    else request_capture_stop(true);
}

void CameraOverlay::refresh_power_profile() {
    if (!ui_state_.camera_enabled || !ui_state_.visible) return;
    on_battery_.store(detect_on_battery(), std::memory_order_relaxed);
    apply_preview_tuning();
}

bool CameraOverlay::begin_shutdown() {
    capture_lifecycle_.shutdown();
    // Publish deferral before requesting cancellation: the worker may finish
    // immediately and must not miss the one completion notification.
    shutdown_deferred_.store(true, std::memory_order_release);
    ui_state_.close();
    request_capture_stop(true);
    if (host_hwnd_) ShowWindow(host_hwnd_, SW_HIDE);
    release_paint_buffer();
    const auto state = capture_lifecycle_.snapshot();
    if (state.worker_active || state.device_open) {
        return false;
    }
    shutdown_deferred_.store(false, std::memory_order_release);
    return true;
}

void CameraOverlay::stop() {
    begin_shutdown();
    if (capture_thread_.joinable()) capture_thread_.join();
    {
        std::lock_guard<std::mutex> lock(reader_mutex_);
        if (active_callback_) {
            active_callback_->Release();
            active_callback_ = nullptr;
        }
    }
    release_paint_buffer();
    if (overlay_tooltip_) {
        DestroyWindow(overlay_tooltip_);
        overlay_tooltip_ = nullptr;
    }
    if (host_hwnd_) {
        DestroyWindow(host_hwnd_);
        host_hwnd_ = nullptr;
    }
    if (overlay_font_) {
        DeleteObject(overlay_font_);
        overlay_font_ = nullptr;
    }
    toggle_button_ = nullptr;
    minimize_button_ = nullptr;
    close_button_ = nullptr;
    running_ = false;
    preview_tuning_applied_ = false;
}

CameraOverlay::~CameraOverlay() {
    stop();
}
} // namespace sr
