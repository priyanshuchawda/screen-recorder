#include "app/camera_overlay.h"
#include "app/camera_frame_copy.h"
#include "app/ui_theme.h"
#include "utils/logging.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <shellapi.h>
#include <wrl/client.h>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace sr {

using Microsoft::WRL::ComPtr;

namespace {

constexpr int kOverlayHeaderHeight = 36;

struct CameraFormatChoice {
    ComPtr<IMFMediaType> native_type;
    UINT32 width = 0;
    UINT32 height = 0;
    UINT32 fps_num = 30;
    UINT32 fps_den = 1;
    LONGLONG score = LLONG_MIN;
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

    ComPtr<IMFMediaType> rgb_type;
    HRESULT hr = MFCreateMediaType(&rgb_type);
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
        return false;
    }

    return true;
}

void draw_overlay_close_button_rect(HDC hdc, const RECT& close_rc) {
    HBRUSH fill = CreateSolidBrush(ui::kAccentPressed);
    HPEN border = CreatePen(PS_SOLID, 1, ui::kAccentBorder);
    HGDIOBJ old_pen = SelectObject(hdc, border);
    HGDIOBJ old_brush = SelectObject(hdc, fill);
    Rectangle(hdc, close_rc.left, close_rc.top, close_rc.right, close_rc.bottom);
    SelectObject(hdc, old_brush);
    SelectObject(hdc, old_pen);
    DeleteObject(fill);
    DeleteObject(border);

    HPEN x_pen = CreatePen(PS_SOLID, 2, ui::kTextStrong);
    old_pen = SelectObject(hdc, x_pen);
    MoveToEx(hdc, close_rc.left + 7, close_rc.top + 7, nullptr);
    LineTo(hdc, close_rc.right - 7, close_rc.bottom - 7);
    MoveToEx(hdc, close_rc.right - 8, close_rc.top + 7, nullptr);
    LineTo(hdc, close_rc.left + 6, close_rc.bottom - 7);
    SelectObject(hdc, old_pen);
    DeleteObject(x_pen);
}

void draw_overlay_close_button(HDC hdc, const RECT& host_rc) {
    draw_overlay_close_button_rect(hdc, ui::overlay_close_rect(host_rc));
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

} // namespace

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
    case WM_NCHITTEST: {
        LRESULT hit = DefWindowProcW(hwnd, msg, wp, lp);
        if (hit != HTCLIENT) {
            return hit;
        }

        RECT rc{};
        GetWindowRect(hwnd, &rc);
        const int border = 8;
        const int x = static_cast<int>(static_cast<short>(LOWORD(lp)));
        const int y = static_cast<int>(static_cast<short>(HIWORD(lp)));

        const bool left   = x >= rc.left && x < rc.left + border;
        const bool right  = x < rc.right && x >= rc.right - border;
        const bool top    = y >= rc.top && y < rc.top + border;
        const bool bottom = y < rc.bottom && y >= rc.bottom - border;

        if (top && left) return HTTOPLEFT;
        if (top && right) return HTTOPRIGHT;
        if (bottom && left) return HTBOTTOMLEFT;
        if (bottom && right) return HTBOTTOMRIGHT;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
        if (top) return HTTOP;
        if (bottom) return HTBOTTOM;

        return HTCLIENT;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_LBUTTONDOWN: {
        const int x = static_cast<short>(LOWORD(lp));
        const int y = static_cast<short>(HIWORD(lp));
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const RECT close_rc = ui::overlay_close_rect(rc);
        if (ui::point_in_rect(close_rc, x, y)) {
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }

        RECT content_rc = rc;
        content_rc.top = content_rc.top + kOverlayHeaderHeight;
        const RECT action_rc = ui::overlay_camera_action_rect(content_rc);
        if (self && !self->has_latest_frame() &&
            ui::point_in_rect(action_rc, x, y)) {
            self->open_camera_privacy_settings();
            return 0;
        }

        ReleaseCapture();
        SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
        return 0;
    }
    case WM_SIZE:
        if (self) self->resize_capture_to_client();
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);

        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        if (w > 0 && h > 0) {
            HDC mem_dc = CreateCompatibleDC(hdc);
            HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h);
            HGDIOBJ old_obj = SelectObject(mem_dc, bmp);

            if (self) {
                RECT mem_rc{ 0, 0, w, h };
                self->draw_latest_frame(mem_dc, mem_rc);
            }

            BitBlt(hdc, 0, 0, w, h, mem_dc, 0, 0, SRCCOPY);
            draw_overlay_close_button(hdc, rc);

            SelectObject(mem_dc, old_obj);
            DeleteObject(bmp);
            DeleteDC(mem_dc);
        }

        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CLOSE:
        // Stop capture thread when overlay is hidden to save battery/RAM
        if (self) {
            self->stop_capture_thread();
            self->running_ = false;
        }
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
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
    HBRUSH bg = CreateSolidBrush(ui::kOverlayChrome);
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);

    RECT header_rc{rc.left, rc.top, rc.right, rc.top + kOverlayHeaderHeight};
    if (header_rc.bottom > rc.bottom) {
        header_rc.bottom = rc.bottom;
    }
    HBRUSH header_bg = CreateSolidBrush(ui::kHeaderBackground);
    FillRect(hdc, &header_rc, header_bg);
    DeleteObject(header_bg);
    draw_overlay_close_button(hdc, rc);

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
        txt.bottom = action_rc.top - ui::kOverlayCameraActionGap;
        if (txt.bottom > txt.top) {
            DrawTextW(hdc, L"No camera frame", -1, &txt, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
        if (action_rc.right > action_rc.left && action_rc.bottom > action_rc.top) {
            draw_camera_settings_action(hdc, action_rc);
        }

        draw_overlay_close_button(hdc, rc);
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

    draw_overlay_close_button(hdc, rc);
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
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool coinit_ok = SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE;

    hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        SR_LOG_ERROR(L"CameraOverlay: MFStartup failed: 0x%08X", hr);
        if (coinit_ok) CoUninitialize();
        return;
    }

    ComPtr<IMFAttributes> enum_attrs;
    hr = MFCreateAttributes(&enum_attrs, 1);
    if (FAILED(hr)) {
        SR_LOG_ERROR(L"CameraOverlay: MFCreateAttributes(enum) failed: 0x%08X", hr);
        MFShutdown();
        if (coinit_ok) CoUninitialize();
        return;
    }

    enum_attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                        MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

    IMFActivate** devices = nullptr;
    UINT32 dev_count = 0;
    hr = MFEnumDeviceSources(enum_attrs.Get(), &devices, &dev_count);
    if (FAILED(hr) || dev_count == 0) {
        SR_LOG_WARN(L"CameraOverlay: no video capture devices found");
        if (devices) CoTaskMemFree(devices);
        MFShutdown();
        if (coinit_ok) CoUninitialize();
        return;
    }

    ComPtr<IMFMediaSource> source;
    hr = devices[0]->ActivateObject(IID_PPV_ARGS(&source));
    WCHAR dev_name[256]{};
    devices[0]->GetString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, dev_name, _countof(dev_name), nullptr);
    SR_LOG_INFO(L"CameraOverlay: using MF camera device: %s", dev_name);

    for (UINT32 i = 0; i < dev_count; ++i) {
        if (devices[i]) devices[i]->Release();
    }
    CoTaskMemFree(devices);

    if (FAILED(hr) || !source) {
        SR_LOG_ERROR(L"CameraOverlay: ActivateObject camera failed: 0x%08X", hr);
        MFShutdown();
        if (coinit_ok) CoUninitialize();
        return;
    }

    ComPtr<IMFAttributes> reader_attrs;
    MFCreateAttributes(&reader_attrs, 1);
    reader_attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    reader_attrs->SetUINT32(MF_LOW_LATENCY, TRUE);

    ComPtr<IMFSourceReader> reader;
    hr = MFCreateSourceReaderFromMediaSource(source.Get(), reader_attrs.Get(), &reader);
    if (FAILED(hr) || !reader) {
        SR_LOG_ERROR(L"CameraOverlay: MFCreateSourceReaderFromMediaSource failed: 0x%08X", hr);
        MFShutdown();
        if (coinit_ok) CoUninitialize();
        return;
    }

    UINT32 chosen_w = 0;
    UINT32 chosen_h = 0;
    UINT32 chosen_fps_num = 30;
    UINT32 chosen_fps_den = 1;
    const bool high_quality = high_quality_.load(std::memory_order_relaxed);
    const bool on_battery = on_battery_.load(std::memory_order_relaxed);
    if (!choose_camera_format(reader.Get(), on_battery, high_quality,
                              chosen_w, chosen_h, chosen_fps_num, chosen_fps_den)) {
        SR_LOG_WARN(L"CameraOverlay: choose_camera_format failed, forcing RGB32 output type");
        // Fallback: manually request RGB32 output without specifying resolution
        ComPtr<IMFMediaType> fallback_type;
        if (SUCCEEDED(MFCreateMediaType(&fallback_type)) && fallback_type) {
            fallback_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            fallback_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, fallback_type.Get());
        }
    } else {
        const double chosen_fps = static_cast<double>(chosen_fps_num) / static_cast<double>(chosen_fps_den ? chosen_fps_den : 1);
        SR_LOG_INFO(L"CameraOverlay: %s preview format %ux%u @ %.2f fps (RGB32)",
                    use_high_quality_preview(on_battery, high_quality) ? L"HQ" : L"efficiency",
                    chosen_w, chosen_h, chosen_fps);
    }

    // Query the actual output type to get correct dimensions and stride
    LONG default_stride = 0;
    {
        ComPtr<IMFMediaType> actual_type;
        if (SUCCEEDED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &actual_type)) && actual_type) {
            UINT32 aw = 0, ah = 0;
            if (SUCCEEDED(MFGetAttributeSize(actual_type.Get(), MF_MT_FRAME_SIZE, &aw, &ah)) && aw > 0 && ah > 0) {
                chosen_w = aw;
                chosen_h = ah;
            }
            // MF_MT_DEFAULT_STRIDE: positive = top-down, negative = bottom-up
            actual_type->GetUINT32(MF_MT_DEFAULT_STRIDE, reinterpret_cast<UINT32*>(&default_stride));
            GUID subtype{};
            actual_type->GetGUID(MF_MT_SUBTYPE, &subtype);
            SR_LOG_INFO(L"CameraOverlay: actual output %ux%u stride=%d subtype={%08X-...}",
                        chosen_w, chosen_h, default_stride, subtype.Data1);
        }
    }

    if (chosen_w > 0 && chosen_h > 0) {
        frame_width_ = chosen_w;
        frame_height_ = chosen_h;
    }
    // If stride unknown, default to width * 4 (RGB32 top-down)
    if (default_stride == 0 && chosen_w > 0) {
        default_stride = static_cast<LONG>(chosen_w) * 4;
    }

    capture_running_.store(true, std::memory_order_release);
    ULONGLONG last_processed_ms = 0;
    UINT32 consecutive_read_failures = 0;
    std::vector<uint8_t> tight_rgba;
    while (capture_running_.load(std::memory_order_acquire)) {
        DWORD stream_index = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0,
                                &stream_index, &flags, &ts, &sample);
        if (FAILED(hr)) {
            ++consecutive_read_failures;
            if (consecutive_read_failures == 1 ||
                should_stop_after_read_failures(consecutive_read_failures) ||
                consecutive_read_failures % 10u == 0u) {
                SR_LOG_WARN(L"CameraOverlay: ReadSample failed: 0x%08X (consecutive=%u)",
                            hr, consecutive_read_failures);
            }
            if (should_stop_after_read_failures(consecutive_read_failures)) {
                SR_LOG_ERROR(L"CameraOverlay: stopping camera capture after repeated ReadSample failures");
                capture_running_.store(false, std::memory_order_release);
                if (host_hwnd_) {
                    PostMessageW(host_hwnd_, WM_CLOSE, 0, 0);
                }
                break;
            }
            Sleep(read_failure_backoff_ms(consecutive_read_failures));
            continue;
        }
        consecutive_read_failures = 0;

        if (flags & MF_SOURCE_READERF_STREAMTICK) {
            Sleep(1);
            continue;
        }

        if (sample) {
            const int present_interval_ms = capture_interval_ms_.load(std::memory_order_relaxed);
            const ULONGLONG now_ms = GetTickCount64();
            if (!should_process_preview_frame(now_ms, last_processed_ms, present_interval_ms)) {
                continue;
            }

            ComPtr<IMFMediaBuffer> buf;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                UINT32 w = frame_width_;
                UINT32 h = frame_height_;
                if (w == 0 || h == 0) {
                    ComPtr<IMFMediaType> current_type;
                    if (SUCCEEDED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &current_type)) && current_type) {
                        MFGetAttributeSize(current_type.Get(), MF_MT_FRAME_SIZE, &w, &h);
                    }
                }

                if (w == 0 || h == 0) {
                    continue;
                }

                if (static_cast<size_t>(w) > std::numeric_limits<size_t>::max() / 4) {
                    continue;
                }
                const size_t row_bytes = static_cast<size_t>(w) * 4;
                if (static_cast<size_t>(h) > std::numeric_limits<size_t>::max() / row_bytes) {
                    continue;
                }
                const size_t tight_size = row_bytes * static_cast<size_t>(h);
                bool copied = false;

                // Try IMF2DBuffer first — this gives us the real stride and
                // avoids conflicting with a 1D Lock().
                ComPtr<IMF2DBuffer> buf2d;
                if (SUCCEEDED(buf.As(&buf2d)) && buf2d) {
                    BYTE* scan0 = nullptr;
                    LONG stride = 0;
                    if (SUCCEEDED(buf2d->Lock2D(&scan0, &stride))) {
                        const int64_t pitch_magnitude = stride < 0
                            ? -static_cast<int64_t>(stride)
                            : static_cast<int64_t>(stride);
                        const bool pitch_valid = pitch_magnitude >= static_cast<int64_t>(row_bytes) &&
                            static_cast<size_t>(h - 1) <=
                                static_cast<size_t>(std::numeric_limits<ptrdiff_t>::max()) /
                                    static_cast<size_t>(pitch_magnitude);
                        if (scan0 && tight_size > 0 && pitch_valid) {
                            tight_rgba.resize(tight_size);
                            // Lock2D returns the first displayed row; signed pitch
                            // walks to each following displayed row.
                            for (UINT32 row = 0; row < h; ++row) {
                                const BYTE* src_row = scan0 + static_cast<ptrdiff_t>(row) *
                                    static_cast<ptrdiff_t>(stride);
                                std::memcpy(tight_rgba.data() + static_cast<size_t>(row) * row_bytes,
                                            src_row, row_bytes);
                            }
                            copied = true;
                        }
                        buf2d->Unlock2D();
                    }
                }

                // Fallback: 1D Lock — use MF_MT_DEFAULT_STRIDE for row pitch.
                if (!copied) {
                    BYTE* data = nullptr;
                    DWORD max_len = 0, cur_len = 0;
                    if (SUCCEEDED(buf->Lock(&data, &max_len, &cur_len)) && data && cur_len > 0) {
                        const int64_t stride = (default_stride != 0)
                            ? static_cast<int64_t>(default_stride)
                            : (row_bytes <= static_cast<size_t>(std::numeric_limits<LONG>::max())
                                ? static_cast<int64_t>(row_bytes)
                                : 0);
                        copied = copy_camera_rgba_rows(data, cur_len, stride, w, h, tight_rgba);
                        buf->Unlock();
                    }
                }

                if (copied) {
                    {
                        std::lock_guard<std::mutex> lock(frame_mutex_);
                        latest_frame_.swap(tight_rgba);
                        frame_width_ = w;
                        frame_height_ = h;
                    }

                    if (host_hwnd_) {
                        InvalidateRect(host_hwnd_, nullptr, FALSE);
                    }
                    last_processed_ms = now_ms;
                }
            }
        }
    }

    source->Shutdown();
    MFShutdown();
    if (coinit_ok) CoUninitialize();
}

bool CameraOverlay::start(HWND owner) {
    if (running_) {
        if (host_hwnd_) {
            ShowWindow(host_hwnd_, SW_SHOW);
            SetWindowPos(host_hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE);
            resize_capture_to_client();
        }
        return true;
    }

    constexpr int host_w = 280;
    constexpr int host_h = 210;

    int x = 40;
    int y = 40;
    if (owner) {
        RECT rc{};
        if (GetWindowRect(owner, &rc)) {
            x = rc.right + 12;
            y = rc.top;
        }
    }

    static bool class_registered = false;
    if (!class_registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = HostWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = L"SRCameraOverlayHost";
        RegisterClassExW(&wc);
        class_registered = true;
    }

    owner_ = owner;
    if (!host_hwnd_) {
        host_hwnd_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            L"SRCameraOverlayHost",
            L"",
            WS_POPUP | WS_VISIBLE,
            x, y, host_w, host_h,
            nullptr,
            nullptr,
            GetModuleHandleW(nullptr),
            this);

        if (!host_hwnd_) {
            SR_LOG_ERROR(L"CameraOverlay: host window create failed: %u", GetLastError());
            return false;
        }

    }

    SetWindowPos(host_hwnd_, HWND_TOPMOST, x, y, host_w, host_h,
                 SWP_SHOWWINDOW | SWP_NOACTIVATE);
    resize_capture_to_client();

    on_battery_.store(detect_on_battery(), std::memory_order_relaxed);
    preview_tuning_applied_ = false;
    apply_preview_tuning();
    capture_thread_ = std::thread(&CameraOverlay::capture_loop, this);

    running_ = true;
    SR_LOG_INFO(L"CameraOverlay: started (stable mode)");
    return true;
}

void CameraOverlay::set_high_quality(bool enabled) {
    high_quality_.store(enabled, std::memory_order_relaxed);
    if (running_) {
        apply_preview_tuning();
    }
}

void CameraOverlay::refresh_power_profile() {
    if (!running_) return;
    on_battery_.store(detect_on_battery(), std::memory_order_relaxed);
    apply_preview_tuning();
}

void CameraOverlay::stop_capture_thread() {
    capture_running_.store(false, std::memory_order_release);
    if (capture_thread_.joinable()) {
        capture_thread_.join();
    }
}

void CameraOverlay::stop() {
    stop_capture_thread();

    if (host_hwnd_) {
        DestroyWindow(host_hwnd_);
        host_hwnd_ = nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        latest_frame_.clear();
        frame_width_ = 0;
        frame_height_ = 0;
    }

    if (running_) {
        SR_LOG_INFO(L"CameraOverlay: stopped");
    }
    running_ = false;
    preview_tuning_applied_ = false;
}

} // namespace sr
