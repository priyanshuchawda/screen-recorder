// main.cpp — ScreenRecorder entry point
// T017: Minimal Win32 window wired to SessionController for Start/Stop/Pause/Mute
// T037: Debug telemetry overlay uses TelemetrySnapshot
// T043: WGC availability check disables Start button on unsupported hardware

#include <windows.h>
#include <processthreadsapi.h>
#include <commctrl.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <array>
#include <string>
#include <string_view>
#include <algorithm>
#include <cwchar>
#include <cstdio>
#include <iterator>
#include <new>
#include <thread>
#include <atomic>
#include <system_error>
#include "utils/logging.h"
#include "utils/qpc_clock.h"
#include "storage/storage_manager.h"
#include "controller/session_controller.h"
#include "capture/capture_engine.h"   // T043: is_wgc_supported()
#include "app/app_settings.h"
#include "app/settings_dialog.h"
#include "app/telemetry.h"             // T037: TelemetrySnapshot
#include "app/camera_overlay.h"
#include "app/app_icon.h"
#include "app/app_version.h"
#include "app/recovery_actions.h"
#include "app/stop_flow.h"
#include "app/ui_theme.h"
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
#include "app/youtube_worker_client.h"
#endif
#ifdef SR_UI_D2D_STATUS_PILOT
#include "app/d2d_status_pill.h"
#endif

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "dwmapi.lib")

// Control IDs
#define ID_BTN_START     1001
#define ID_BTN_STOP      1002
#define ID_BTN_PAUSE     1003
#define ID_BTN_MUTE      1004
#define ID_LABEL_STATUS  1005
#define ID_LABEL_TIME    1006
#define ID_LABEL_FPS     1007
#define ID_LABEL_PATH    1008
#define ID_LABEL_DROPPED 1009
#define ID_BTN_SETTINGS  1010
#define ID_LABEL_PROFILE 1011
#define ID_BTN_RESOLUTION 1012
#define ID_BTN_CAMERA 1013
#define ID_BTN_DIAGNOSTICS 1014
#define ID_DIAG_LABEL_FIRST 1015
#define ID_DIAG_VALUE_ENCODED 1021
#define ID_DIAG_VALUE_DUPLICATES 1022
#define ID_DIAG_VALUE_QUEUE 1023
#define ID_DIAG_VALUE_ENCODER_AUDIO 1024
#define ID_LABEL_PATH_CAPTION 1025
#define ID_BTN_PATH_PICKER 1026
#define ID_LABEL_PATH_ICON 1027
#define ID_RESOLUTION_MENU_FIRST 1201
#define ID_TIMER_UPDATE  1
#define ID_TIMER_WARNING 2
static constexpr UINT kIdleUiRefreshMs = 2000;
static constexpr UINT kActiveUiRefreshMs = 500;
static constexpr ULONGLONG kPowerProfileRefreshMs = 5000;
static constexpr int kDiagnosticsExpandedHeightDip = 180;
// Keep the footer anchored when diagnostics expands the window below it.
// The diagnostics window delta (180 DIP) plus the collapsed footer reserve
// (135 DIP) determines the expanded reserve.
static constexpr int kDiagnosticsExpandedFooterReserveDip = 315;
static constexpr int kDiagnosticsTileCount = 6;

// Custom messages for marshalling background thread callbacks to UI thread
#define WM_SR_STATUS  (WM_USER + 1)
#define WM_SR_ERROR   (WM_USER + 2)
#define WM_SR_STOP_COMPLETE (WM_USER + 3)
#define WM_SR_STOP_REQUEST (WM_USER + 4)
#define WM_SR_WARNING (WM_USER + 5)
#define WM_SR_START_COMPLETE (WM_USER + 6)

// Global state
static sr::AppSettings       g_settings;
static sr::StorageManager    g_storage;
static sr::SessionController g_controller;
static sr::CameraOverlay     g_camera_overlay;
static std::shared_ptr<sr::CameraFrameMailbox> g_camera_frame_mailbox =
    std::make_shared<sr::CameraFrameMailbox>();
static sr::StopFlow          g_stop_flow;
static std::thread           g_stop_thread;
static std::thread           g_startup_thread;
static bool                  g_startup_pending = false;
static bool                  g_startup_close_pending = false;
static bool                  g_startup_cancel_requested = false;
static bool                  g_startup_worker_exception = false;
static std::atomic<bool>     g_startup_result_ready{false};
static std::atomic<bool>     g_startup_result{false};
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
static std::atomic<bool>     g_youtube_broadcast_active{false};
static std::atomic<bool>     g_youtube_finalize_failed{false};
#endif

static HWND g_hwnd          = nullptr;
static HWND g_btn_start     = nullptr;
static HWND g_btn_stop      = nullptr;
static HWND g_btn_pause     = nullptr;
static HWND g_btn_mute      = nullptr;
static HWND g_btn_camera    = nullptr;
static HWND g_btn_settings  = nullptr;
static HWND g_btn_resolution = nullptr;
static HWND g_btn_diagnostics = nullptr;
static HWND g_btn_path_picker = nullptr;
static HWND g_lbl_status    = nullptr;
static HWND g_lbl_time      = nullptr;
static HWND g_lbl_path_caption = nullptr;
static HWND g_lbl_path      = nullptr;
static HWND g_lbl_path_icon = nullptr;
static HWND g_lbl_profile   = nullptr;
static HWND g_lbl_title     = nullptr;
static HWND g_tooltip       = nullptr;
static std::array<HWND, kDiagnosticsTileCount> g_diag_labels{};
static std::array<HWND, kDiagnosticsTileCount> g_diag_values{};

static HBRUSH g_brush_bg    = nullptr;
static HBRUSH g_brush_header = nullptr;
static HBRUSH g_brush_diagnostics = nullptr;
static HPEN g_pen_diagnostics = nullptr;
static HFONT  g_font_ui     = nullptr;
static HFONT  g_font_bold   = nullptr;
static HFONT  g_font_title  = nullptr;
static HFONT  g_font_metric = nullptr;
static HFONT  g_font_diagnostic_label = nullptr;
static HFONT  g_font_diagnostic_value = nullptr;
static HFONT  g_font_clock  = nullptr;
static HWND   g_hot_button  = nullptr;
static bool   g_motion_enabled = true;
static bool   g_camera_shutdown_pending = false;
static sr::SessionState g_last_ui_state = sr::SessionState::Idle;
static std::wstring g_saved_warning_message;
static std::wstring g_transcription_status;
static std::wstring g_saved_diagnostics_path;
static std::wstring g_status_tooltip_text;
static std::wstring g_path_tooltip_text;
static std::wstring g_camera_tooltip_text;
static std::wstring g_diagnostics_tooltip_text;
static std::wstring g_resolution_tooltip_text;
static std::wstring g_folder_tooltip_text;
static std::wstring g_output_path_tooltip_source;
static bool g_diagnostics_expanded = false;

static void RemoveTooltipFor(HWND control) {
    if (!g_tooltip || !control || !g_hwnd) return;
    TOOLINFOW tool{};
    tool.cbSize = sizeof(tool);
    tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    tool.hwnd = g_hwnd;
    tool.uId = reinterpret_cast<UINT_PTR>(control);
    SendMessageW(g_tooltip, TTM_DELTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
}

static void SetTooltipFor(HWND control, std::wstring& storage, const std::wstring& text) {
    if (!control || !g_hwnd || text.empty()) return;
    if (!g_tooltip) {
        g_tooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
            WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT,
            CW_USEDEFAULT, CW_USEDEFAULT, g_hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!g_tooltip) return;
    }
    TOOLINFOW tool{};
    tool.cbSize = sizeof(tool);
    tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    tool.hwnd = g_hwnd;
    tool.uId = reinterpret_cast<UINT_PTR>(control);
    RemoveTooltipFor(control);
    storage = text;
    tool.lpszText = storage.data();
    SendMessageW(g_tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
}

static constexpr COLORREF kBgColor     = sr::ui::kWindowBackground;
static constexpr COLORREF kTextColor   = sr::ui::kText;
static constexpr COLORREF kMutedText   = sr::ui::kTextMuted;
static constexpr COLORREF kBorderColor = sr::ui::kBorder;

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

static int64_t g_record_start_ms = 0;
static int64_t g_paused_total_ms = 0;
static int64_t g_pause_start_ms  = 0;

// ----------------------------------------------------------------------------
static bool IsClientAreaAnimationEnabled() noexcept
{
    BOOL enabled = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0) != FALSE) {
        return enabled != FALSE;
    }
    return true;
}

static sr::ui::StatusTone StatusToneForState(sr::SessionState state) noexcept
{
    switch (state) {
        case sr::SessionState::Recording: return sr::ui::StatusTone::Recording;
        case sr::SessionState::Paused:    return sr::ui::StatusTone::Paused;
        case sr::SessionState::Stopping:  return sr::ui::StatusTone::Stopping;
        case sr::SessionState::Idle:
            return sr::ui::status_tone_for_result(g_controller.last_recording_outcome());
    }
    return sr::ui::StatusTone::Idle;
}

static void CaptureDiagnosticsPathFromResult()
{
    constexpr wchar_t marker[] = L"Diagnostics: ";
    const auto position = g_saved_warning_message.find(marker);
    g_saved_diagnostics_path = position == std::wstring::npos
        ? std::wstring{}
        : g_saved_warning_message.substr(position + std::size(marker) - 1);
}

static void InvalidateStatusChrome(HWND hwnd)
{
    if (!hwnd) return;
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const UINT dpi = GetDpiForWindow(hwnd);
    rc.bottom = MulDiv(44, static_cast<int>(dpi ? dpi : 96), 96);
    InvalidateRect(hwnd, &rc, FALSE);
}

static void ApplyEncoderProfileFromSettings()
{
    sr::EncoderProfile profile;
    profile.fps         = g_settings.fps;
    profile.bitrate_bps = g_settings.bitrate_bps;
    const auto resolution = sr::recording_resolution_for_height(g_settings.resolution_height);
    profile.width       = resolution.width;
    profile.height      = resolution.height;
    g_controller.set_encoder_profile(profile, g_settings.is_high_quality());
    g_controller.set_adaptive_recording_enabled(g_settings.adaptive_recording_enabled);
}

static void ApplyCameraProfileFromSettings()
{
    g_camera_overlay.set_high_quality(g_settings.is_high_quality());
}

static void SetWindowTextIfChanged(HWND hwnd, const wchar_t* text)
{
    if (!hwnd || !text) return;
    const int current_length = GetWindowTextLengthW(hwnd);
    if (current_length >= 0 && current_length < 512) {
        wchar_t current[512]{};
        const int copied = GetWindowTextW(hwnd, current, _countof(current));
        if (copied == current_length && std::wcscmp(current, text) == 0) return;
    }
    SetWindowTextW(hwnd, text);
}

static std::wstring CompactPathLabel(const std::wstring& full_path, bool is_file)
{
    if (full_path.empty()) return {};
    const size_t leaf = full_path.find_last_of(L"\\/");
    if (is_file) return leaf == std::wstring::npos ? full_path : full_path.substr(leaf + 1);
    if (leaf == std::wstring::npos) return full_path;
    const size_t previous = leaf == 0 ? std::wstring::npos
        : full_path.find_last_of(L"\\/", leaf - 1);
    if (previous == std::wstring::npos) return full_path;
    return L"…\\" + full_path.substr(previous + 1);
}

static void SetOutputPathLabel(const std::wstring& full_path, bool is_file)
{
    const std::wstring compact = CompactPathLabel(full_path, is_file);
    const bool path_changed = full_path != g_output_path_tooltip_source;
    if (path_changed) {
        g_output_path_tooltip_source = full_path;
        SetWindowTextIfChanged(g_lbl_path, compact.c_str());
    }
    if (!full_path.empty() && (path_changed || g_path_tooltip_text.empty())) {
        SetTooltipFor(g_lbl_path, g_path_tooltip_text, L"Full path: " + full_path);
    }
}

static void EnableWindowIfChanged(HWND hwnd, bool enabled)
{
    if (hwnd && (IsWindowEnabled(hwnd) != FALSE) != enabled)
        EnableWindow(hwnd, enabled ? TRUE : FALSE);
}

static void UpdateProfileLabel()
{
    if (!g_lbl_profile) return;
    const bool idle = g_controller.state() == sr::SessionState::Idle;
    bool battery_limited = false;
    sr::EncoderProfile active_profile{};
    if (idle) {
        const auto resolution = sr::recording_resolution_for_height(g_settings.resolution_height);
        active_profile.width = resolution.width;
        active_profile.height = resolution.height;
        active_profile.fps = g_settings.fps;
        active_profile.bitrate_bps = g_settings.bitrate_bps;
        const auto power = g_controller.power_state_snapshot();
        battery_limited = power.source == sr::PowerSource::Battery && !g_settings.is_high_quality();
        active_profile = sr::RecordingPowerPolicy::apply_startup_profile(
            active_profile, power.source, g_settings.is_high_quality());
    } else {
        active_profile = g_controller.active_encoder_profile();
    }
    wchar_t prof_buf[96];
    const auto bitrate_label = sr::format_bitrate_mbps(active_profile.bitrate_bps);
    const auto power = idle ? g_controller.power_state_snapshot() : sr::PowerStateSnapshot{};
    const wchar_t* suffix = battery_limited ? L"  ·  Battery limit" :
        (idle && power.source == sr::PowerSource::Unknown ? L"  ·  Power unknown" :
        (idle && g_settings.is_high_quality() ? L"  ·  HQ" : L""));
    _snwprintf_s(prof_buf, _countof(prof_buf), _TRUNCATE,
        L"%up  ·  %u fps  ·  %s%s",
        active_profile.height,
        active_profile.fps ? active_profile.fps : g_settings.fps,
        bitrate_label.c_str(),
        suffix);
    SetWindowTextIfChanged(g_lbl_profile, prof_buf);
}

static uint32_t ShowResolutionMenu(HWND owner)
{
    constexpr uint32_t resolutions[]{360, 480, 720, 1080};
    if (!owner || !g_btn_resolution) return 0;

    HMENU menu = CreatePopupMenu();
    if (!menu) return 0;
    const HBRUSH menu_background = sr::ui::set_dark_menu_background(menu);

    UINT default_item = ID_RESOLUTION_MENU_FIRST;
    std::array<sr::ui::MenuItemData, std::size(resolutions)> items{};
    std::array<std::array<wchar_t, 64>, std::size(resolutions)> labels{};
    for (size_t i = 0; i < std::size(resolutions); ++i) {
        auto& label = labels[i];
        _snwprintf_s(label.data(), label.size(), _TRUNCATE,
            L"%up  ·  %u fps", resolutions[i], g_settings.fps);
        items[i].label = label.data();
        const UINT item_id = ID_RESOLUTION_MENU_FIRST + static_cast<UINT>(i);
        const UINT flags = MF_OWNERDRAW |
            (resolutions[i] == g_settings.resolution_height ? MF_CHECKED : 0);
        AppendMenuW(menu, flags, item_id,
                    reinterpret_cast<LPCWSTR>(&items[i]));
        if (resolutions[i] == g_settings.resolution_height) default_item = item_id;
    }
    SetMenuDefaultItem(menu, default_item, FALSE);

    RECT button{};
    const bool have_button_rect = GetWindowRect(g_btn_resolution, &button) != FALSE;
    UINT selected = 0;
    if (have_button_rect) {
        SetForegroundWindow(owner);
        selected = TrackPopupMenu(menu,
            TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
            button.left, button.bottom, 0, owner, nullptr);
    }
    DestroyMenu(menu);
    if (menu_background) DeleteObject(menu_background);
    if (selected < ID_RESOLUTION_MENU_FIRST ||
        selected >= ID_RESOLUTION_MENU_FIRST + std::size(resolutions)) {
        return 0;
    }
    return resolutions[selected - ID_RESOLUTION_MENU_FIRST];
}

static void LayoutMainWindow(HWND hwnd)
{
    RECT rc{};
    if (!hwnd || !GetClientRect(hwnd, &rc)) return;

    // Keep the recording controls centered as the window is resized. Layout
    // constants are logical 96-DPI pixels and are converted using this HWND's
    // current DPI; capture and recording timing are independent of UI scaling.
    const UINT dpi = GetDpiForWindow(hwnd);
    const auto px = [dpi](int value) { return MulDiv(value, static_cast<int>(dpi ? dpi : 96), 96); };
    const int width = MulDiv(rc.right, 96, static_cast<int>(dpi ? dpi : 96));
    const int center = width / 2;
    auto place = [&](HWND control, int x, int y, int w, int h) {
        if (control) SetWindowPos(control, nullptr, px(x), px(y), px(w), px(h),
                                  SWP_NOZORDER | SWP_NOACTIVATE);
    };

    place(g_lbl_title, 52, 14, 260, 28);
    place(g_lbl_status, std::max(12, center - 120), 68, 240, 28);
    place(g_lbl_time, std::max(12, center - 150), 106, 300, 48);
    place(g_lbl_profile, 24, 160, std::max(120, width - 48), 24);

    const int action_y = 204;
    const int icon_size = 48;
    const int gap = 10;
    const int record_width = 148;
    const bool active = g_controller.state() == sr::SessionState::Recording ||
                        g_controller.state() == sr::SessionState::Paused ||
                        g_stop_flow.stop_in_progress();
    if (active) {
        const int total = icon_size * 3 + gap * 3 + record_width;
        const int x = std::max(12, center - total / 2);
        place(g_btn_mute, x, action_y, icon_size, icon_size);
        place(g_btn_camera, x + icon_size + gap, action_y, icon_size, icon_size);
        place(g_btn_pause, x + (icon_size + gap) * 2, action_y, icon_size, icon_size);
        place(g_btn_stop, x + (icon_size + gap) * 3, action_y, record_width, icon_size);
        place(g_btn_start, x + (icon_size + gap) * 3, action_y, record_width, icon_size);
    } else {
        const int total = icon_size * 2 + gap * 2 + record_width;
        const int x = std::max(12, center - total / 2);
        place(g_btn_mute, x, action_y, icon_size, icon_size);
        place(g_btn_start, x + icon_size + gap, action_y, record_width, icon_size);
        place(g_btn_stop, x + icon_size + gap, action_y, record_width, icon_size);
        place(g_btn_camera, x + icon_size + gap + record_width + gap, action_y, icon_size, icon_size);
        place(g_btn_pause, x + icon_size + gap + record_width + gap, action_y, icon_size, icon_size);
    }

    const int footer_reserve = g_diagnostics_expanded
        ? kDiagnosticsExpandedFooterReserveDip : 135;
    const int footer_y = std::max(278,
        MulDiv(rc.bottom, 96, static_cast<int>(dpi ? dpi : 96)) - footer_reserve);
    place(g_lbl_path_icon, 20, footer_y - 20, 18, 18);
    place(g_lbl_path_caption, 44, footer_y - 22, std::max(100, width - 116), 18);
    place(g_lbl_path, 44, footer_y, std::max(100, width - 118), 24);
    place(g_btn_path_picker, width - 58, footer_y - 2, 38, 32);
    place(g_btn_resolution, 20, footer_y + 38, std::max(220, width - 90), 36);
    place(g_btn_settings, width - 58, footer_y + 38, 38, 36);
    place(g_btn_diagnostics, 20, footer_y + 76, 150, 26);
    const int tile_gap = 8;
    const int tile_width = std::max(80, (width - 40 - tile_gap * 2) / 3);
    for (int i = 0; i < kDiagnosticsTileCount; ++i) {
        const int column = i % 3;
        const int row = i / 3;
        const int tile_x = 20 + column * (tile_width + tile_gap);
        const int tile_y = footer_y + 108 + row * 72;
        place(g_diag_labels[static_cast<size_t>(i)], tile_x + 10, tile_y + 5,
              tile_width - 20, 20);
        place(g_diag_values[static_cast<size_t>(i)], tile_x + 10, tile_y + 30,
              tile_width - 20, 25);
        const int visibility = g_diagnostics_expanded ? SW_SHOW : SW_HIDE;
        ShowWindow(g_diag_labels[static_cast<size_t>(i)], visibility);
        ShowWindow(g_diag_values[static_cast<size_t>(i)], visibility);
    }

    InvalidateRect(hwnd, nullptr, FALSE);
}

static void JoinStopThreadIfFinished()
{
    if (g_stop_thread.joinable()) {
        g_stop_thread.join();
    }
}

void UpdateUI();

static void BeginStopAsync(HWND hwnd, bool exit_after_stop)
{
    if (!g_stop_flow.begin_stop(exit_after_stop)) {
        UpdateUI();
        return;
    }

    JoinStopThreadIfFinished();
    SetWindowTextW(g_lbl_status, L"Stopping");
    UpdateUI();

    g_stop_thread = std::thread([hwnd]() {
        bool stopped = g_controller.stop();
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
        if (g_youtube_broadcast_active.exchange(false, std::memory_order_acq_rel)) {
            if (!sr::youtube::complete_broadcast()) {
                g_youtube_finalize_failed.store(true, std::memory_order_release);
                SR_LOG_WARN(L"YouTube broadcast completion failed; verify its status in YouTube Studio.");
            }
        }
#endif
        if (!PostMessageW(hwnd, WM_SR_STOP_COMPLETE, stopped ? 1 : 0, 0)) {
            SR_LOG_WARN(L"Stop completion message could not be posted: %u", GetLastError());
        }
    });
}

void UpdateUI()
{
    const auto state = g_controller.state();
    UpdateProfileLabel();
    const bool stop_in_progress = g_stop_flow.stop_in_progress();
    const auto display_state = stop_in_progress ? sr::SessionState::Stopping : state;
    const bool state_changed = (display_state != g_last_ui_state);
    g_last_ui_state = display_state;

    switch (display_state) {
        case sr::SessionState::Idle:
            if (g_transcription_status.empty())
                SetWindowTextIfChanged(g_lbl_status,
                    sr::ui::result_status_label(g_controller.last_recording_outcome()));
            else
                SetWindowTextIfChanged(g_lbl_status, g_transcription_status.c_str());
            break;
        case sr::SessionState::Recording:
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
            SetWindowTextIfChanged(g_lbl_status,
                g_youtube_broadcast_active.load(std::memory_order_acquire)
                    ? L"Live on YouTube" : L"Recording");
#else
            SetWindowTextIfChanged(g_lbl_status, L"Recording");
#endif
            break;
        case sr::SessionState::Paused:    SetWindowTextIfChanged(g_lbl_status, L"Paused");    break;
        case sr::SessionState::Stopping:  SetWindowTextIfChanged(g_lbl_status, L"Stopping");  break;
    }
    if (g_startup_pending) {
        SetWindowTextIfChanged(g_lbl_status,
            g_startup_cancel_requested ? L"Cancelling start…" : L"Connecting…");
    }
    if (g_camera_shutdown_pending) SetWindowTextIfChanged(g_lbl_status, L"Closing camera…");

    const bool transcription_active = g_controller.transcription_running();
    bool can_start = (state == sr::SessionState::Idle) && !transcription_active && !stop_in_progress &&
                     !g_camera_shutdown_pending;
    const bool can_stop_recording =
        ((state == sr::SessionState::Recording || state == sr::SessionState::Paused) &&
         !stop_in_progress) || g_startup_pending;
    const bool can_cancel_transcription = state == sr::SessionState::Idle && transcription_active;
    const bool can_stop = can_stop_recording || can_cancel_transcription;
    const bool can_control_recording = can_stop_recording && !g_startup_pending;

    EnableWindowIfChanged(g_btn_start, can_start);
    EnableWindowIfChanged(g_btn_stop, can_stop);
    SetWindowTextIfChanged(g_btn_stop,
        g_startup_pending
            ? (g_startup_cancel_requested ? L"Cancelling…" : L"Cancel start")
            : (can_cancel_transcription ? L"Cancel transcription" : L"Stop"));
    EnableWindowIfChanged(g_btn_pause, can_control_recording);
    EnableWindowIfChanged(g_btn_mute, can_control_recording);
    EnableWindowIfChanged(g_btn_camera, !g_camera_shutdown_pending && !g_startup_pending);
    if (g_btn_settings) EnableWindowIfChanged(g_btn_settings,
        !g_camera_shutdown_pending && !g_startup_pending);
    SetWindowTextIfChanged(g_btn_camera,
        g_camera_overlay.is_visible() && g_camera_overlay.capture_failed()
            ? L"Retry camera access"
            : (!g_camera_overlay.is_visible()
                ? L"Restore camera overlay"
                : (g_camera_overlay.camera_enabled()
                    ? L"Turn camera off" : L"Turn camera on")));
    const std::wstring camera_tooltip =
        g_camera_overlay.is_visible() && g_camera_overlay.capture_failed()
            ? L"Retry camera access"
            : (!g_camera_overlay.is_visible()
                ? L"Show the camera overlay and resume its previous camera preference"
                : (g_camera_overlay.camera_enabled()
                    ? L"Turn off camera capture without stopping the recording"
                    : L"Turn on camera capture without stopping the recording"));
    if (camera_tooltip != g_camera_tooltip_text) {
        SetTooltipFor(g_btn_camera, g_camera_tooltip_text, camera_tooltip);
    }
    EnableWindowIfChanged(g_btn_resolution, can_start);
    EnableWindowIfChanged(g_btn_path_picker, can_start);

    {
        ShowWindow(g_btn_start, can_start ? SW_SHOW : SW_HIDE);
        ShowWindow(g_btn_stop, can_stop ? SW_SHOW : SW_HIDE);
        ShowWindow(g_btn_pause, can_control_recording ? SW_SHOW : SW_HIDE);
        if (state_changed || transcription_active) LayoutMainWindow(g_hwnd);
    }

    SetWindowTextIfChanged(g_btn_pause, (state == sr::SessionState::Paused) ? L"Resume" : L"Pause");
    SetWindowTextIfChanged(g_btn_mute,  g_controller.is_muted() ? L"Unmute" : L"Mute");
    wchar_t resolution_label[32]{};
    _snwprintf_s(resolution_label, _countof(resolution_label), _TRUNCATE,
                 L"%up  ·  %u fps", g_settings.resolution_height, g_settings.fps);
    SetWindowTextIfChanged(g_btn_resolution, resolution_label);

    // Elapsed time
    if (display_state == sr::SessionState::Recording ||
        display_state == sr::SessionState::Paused ||
        display_state == sr::SessionState::Stopping) {
        double now_ms   = static_cast<double>(sr::QPCClock::instance().now_ms());
        int64_t elapsed = static_cast<int64_t>(now_ms) - g_record_start_ms - g_paused_total_ms;
        if (state == sr::SessionState::Paused)
            elapsed = g_pause_start_ms - g_record_start_ms - g_paused_total_ms;
        if (elapsed < 0) elapsed = 0;

        int secs = static_cast<int>(elapsed / 1000);
        int mins = secs / 60; secs %= 60;
        int hrs  = mins / 60; mins %= 60;
        wchar_t tbuf[32];
        _snwprintf_s(tbuf, _countof(tbuf), _TRUNCATE, L"%02d:%02d:%02d", hrs, mins, secs);
        SetWindowTextIfChanged(g_lbl_time, tbuf);
    } else {
        SetWindowTextIfChanged(g_lbl_time, L"00:00:00");
    }

    // Counters — T037: use the rich telemetry snapshot
    if (display_state == sr::SessionState::Recording ||
        display_state == sr::SessionState::Paused ||
        display_state == sr::SessionState::Stopping) {
        auto ts = g_controller.telemetry_snapshot();
        wchar_t values[kDiagnosticsTileCount][80]{};
        _snwprintf_s(values[0], _countof(values[0]), _TRUNCATE, L"%u", ts.frames_captured);
        _snwprintf_s(values[1], _countof(values[1]), _TRUNCATE, L"%u", ts.frames_encoded);
        _snwprintf_s(values[2], _countof(values[2]), _TRUNCATE, L"%u", ts.frames_dropped);
        _snwprintf_s(values[3], _countof(values[3]), _TRUNCATE, L"%u", ts.dup_frames);
        _snwprintf_s(values[4], _countof(values[4]), _TRUNCATE,
            L"%u pend / %u lost", ts.frames_backlogged, ts.queue_drops);
        _snwprintf_s(values[5], _countof(values[5]), _TRUNCATE,
            L"%s  ·  %u audio", ts.encoder_mode_label(), ts.audio_packets);
        for (int i = 0; i < kDiagnosticsTileCount; ++i) {
            SetWindowTextIfChanged(g_diag_values[static_cast<size_t>(i)], values[i]);
        }
    } else {
        constexpr const wchar_t* values[kDiagnosticsTileCount]{
            L"0", L"0", L"0", L"0", L"0 pend / 0 lost", L"Not active"
        };
        for (int i = 0; i < kDiagnosticsTileCount; ++i) {
            SetWindowTextIfChanged(g_diag_values[static_cast<size_t>(i)], values[i]);
        }
    }

    // Output path
    SetOutputPathLabel(g_storage.outputDirectory(), false);

    const auto status_tone = StatusToneForState(display_state);
    const auto status = sr::ui::status_visual(status_tone, g_motion_enabled);
    if (state_changed || status.animated) {
        InvalidateStatusChrome(g_hwnd);
        if (g_lbl_status) InvalidateRect(g_lbl_status, nullptr, FALSE);
    }
}

static void ApplyUIFont(HWND hwnd) {
    if (!g_font_ui || !g_font_bold) return;
    HFONT metric_font = g_font_metric ? g_font_metric : g_font_ui;
    HFONT diagnostic_font = g_font_diagnostic_value ? g_font_diagnostic_value : metric_font;
    SendMessageW(hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_ui), TRUE);
    if (g_btn_start)    SendMessageW(g_btn_start,    WM_SETFONT, reinterpret_cast<WPARAM>(g_font_bold), TRUE);
    if (g_btn_stop)     SendMessageW(g_btn_stop,     WM_SETFONT, reinterpret_cast<WPARAM>(g_font_bold), TRUE);
    if (g_btn_pause)    SendMessageW(g_btn_pause,    WM_SETFONT, reinterpret_cast<WPARAM>(g_font_bold), TRUE);
    if (g_btn_mute)     SendMessageW(g_btn_mute,     WM_SETFONT, reinterpret_cast<WPARAM>(g_font_bold), TRUE);
    if (g_btn_camera)   SendMessageW(g_btn_camera,   WM_SETFONT, reinterpret_cast<WPARAM>(g_font_bold), TRUE);
    if (g_btn_settings) SendMessageW(g_btn_settings, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_ui), TRUE);
    if (g_btn_resolution) SendMessageW(g_btn_resolution, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_ui), TRUE);
    if (g_btn_diagnostics) SendMessageW(g_btn_diagnostics, WM_SETFONT, reinterpret_cast<WPARAM>(metric_font), TRUE);
    if (g_lbl_status)   SendMessageW(g_lbl_status,   WM_SETFONT, reinterpret_cast<WPARAM>(g_font_bold), TRUE);
    if (g_lbl_time)     SendMessageW(g_lbl_time,     WM_SETFONT, reinterpret_cast<WPARAM>(g_font_clock ? g_font_clock : metric_font), TRUE);
    if (g_lbl_path_caption) SendMessageW(g_lbl_path_caption, WM_SETFONT, reinterpret_cast<WPARAM>(metric_font), TRUE);
    if (g_lbl_path)     SendMessageW(g_lbl_path,     WM_SETFONT, reinterpret_cast<WPARAM>(metric_font), TRUE);
    if (g_lbl_profile)  SendMessageW(g_lbl_profile,  WM_SETFONT, reinterpret_cast<WPARAM>(metric_font), TRUE);
    for (size_t i = 0; i < g_diag_labels.size(); ++i) {
        if (g_diag_labels[i])
            SendMessageW(g_diag_labels[i], WM_SETFONT,
                         reinterpret_cast<WPARAM>(g_font_diagnostic_label
                             ? g_font_diagnostic_label : metric_font), TRUE);
        if (g_diag_values[i])
            SendMessageW(g_diag_values[i], WM_SETFONT,
                         reinterpret_cast<WPARAM>(diagnostic_font), TRUE);
    }
}

static void RebuildFonts(HWND hwnd)
{
    const UINT dpi = GetDpiForWindow(hwnd);
    const int scale = static_cast<int>(dpi ? dpi : 96);
    auto make = [scale](int dips, int weight, const wchar_t* face,
                        DWORD pitch = DEFAULT_PITCH | FF_DONTCARE) {
        return CreateFontW(-MulDiv(dips, scale, 96), 0, 0, 0, weight,
            FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, pitch, face);
    };
    HFONT ui = make(18, FW_NORMAL, L"Segoe UI");
    HFONT bold = make(18, FW_SEMIBOLD, L"Segoe UI");
    HFONT title = make(20, FW_SEMIBOLD, L"Segoe UI");
    HFONT metric = make(14, FW_NORMAL, L"Segoe UI");
    HFONT diagnostic_label = make(14, FW_NORMAL, L"Segoe UI");
    HFONT diagnostic_value = make(15, FW_SEMIBOLD, L"Segoe UI");
    HFONT clock = make(34, FW_SEMIBOLD, L"Segoe UI");
    if (!ui || !bold || !title || !metric || !diagnostic_label ||
        !diagnostic_value || !clock) {
        if (ui) DeleteObject(ui);
        if (bold) DeleteObject(bold);
        if (title) DeleteObject(title);
        if (metric) DeleteObject(metric);
        if (diagnostic_label) DeleteObject(diagnostic_label);
        if (diagnostic_value) DeleteObject(diagnostic_value);
        if (clock) DeleteObject(clock);
        return;
    }
    if (g_font_ui) DeleteObject(g_font_ui);
    if (g_font_bold) DeleteObject(g_font_bold);
    if (g_font_title) DeleteObject(g_font_title);
    if (g_font_metric) DeleteObject(g_font_metric);
    if (g_font_diagnostic_label) DeleteObject(g_font_diagnostic_label);
    if (g_font_diagnostic_value) DeleteObject(g_font_diagnostic_value);
    if (g_font_clock) DeleteObject(g_font_clock);
    g_font_ui = ui;
    g_font_bold = bold;
    g_font_title = title;
    g_font_metric = metric;
    g_font_diagnostic_label = diagnostic_label;
    g_font_diagnostic_value = diagnostic_value;
    g_font_clock = clock;
    ApplyUIFont(hwnd);
}

static void EnableDarkTitleBar(HWND hwnd) {
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
}

static bool IsControlEnabled(HWND hwnd, UINT id) {
    HWND ctrl = GetDlgItem(hwnd, static_cast<int>(id));
    return ctrl && IsWindowEnabled(ctrl);
}

static LRESULT CALLBACK ButtonSubclassProc(HWND hwnd,
                                           UINT msg,
                                           WPARAM wParam,
                                           LPARAM lParam,
                                           UINT_PTR subclass_id,
                                           DWORD_PTR ref_data)
{
    (void)subclass_id;
    (void)ref_data;

    switch (msg) {
    case WM_MOUSEMOVE:
        if (g_hot_button != hwnd) {
            HWND old_hot = g_hot_button;
            g_hot_button = hwnd;
            if (old_hot) InvalidateRect(old_hot, nullptr, FALSE);
            InvalidateRect(hwnd, nullptr, FALSE);

            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            TrackMouseEvent(&tme);
        }
        break;
    case WM_MOUSELEAVE:
        if (g_hot_button == hwnd) {
            g_hot_button = nullptr;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        break;
    case WM_NCDESTROY:
        if (g_hot_button == hwnd) {
            g_hot_button = nullptr;
        }
        RemoveWindowSubclass(hwnd, ButtonSubclassProc, 1);
        break;
    default:
        break;
    }

    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

static void InstallButtonHover(HWND hwnd) {
    SetWindowSubclass(hwnd, ButtonSubclassProc, 1, 0);
}

static void DrawButton(HDC hdc, const RECT& rc, const std::wstring& text,
                       bool enabled, bool pressed, bool hot, bool focused,
                       bool primary, bool dropdown = false)
{
    const auto role = primary ? sr::ui::ButtonRole::Primary : sr::ui::ButtonRole::Secondary;
    const auto interaction =
        !enabled ? sr::ui::ButtonInteraction::Disabled :
        pressed  ? sr::ui::ButtonInteraction::Pressed :
        hot      ? sr::ui::ButtonInteraction::Hot :
                   sr::ui::ButtonInteraction::Normal;
    const auto visual = sr::ui::button_visual(role, interaction);

    FillRect(hdc, &rc, g_brush_bg);

    HBRUSH fill_brush = CreateSolidBrush(visual.fill);
    HPEN border_pen = CreatePen(PS_SOLID, 1, visual.border);
    HGDIOBJ old_pen = SelectObject(hdc, border_pen);
    HGDIOBJ old_brush = SelectObject(hdc, fill_brush);

    const int radius = sr::ui::kButtonCornerRadius * 2;
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, radius, radius);

    SelectObject(hdc, old_brush);
    SelectObject(hdc, old_pen);
    DeleteObject(fill_brush);
    DeleteObject(border_pen);

    if (focused && enabled) {
        RECT focus_rc = rc;
        InflateRect(&focus_rc, -sr::ui::kButtonFocusInset, -sr::ui::kButtonFocusInset);
        HPEN focus_pen = CreatePen(PS_SOLID, 1, sr::ui::kFocusRing);
        old_pen = SelectObject(hdc, focus_pen);
        old_brush = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
        RoundRect(hdc, focus_rc.left, focus_rc.top, focus_rc.right, focus_rc.bottom,
                  radius, radius);
        SelectObject(hdc, old_brush);
        SelectObject(hdc, old_pen);
        DeleteObject(focus_pen);
    }

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, visual.text);

    RECT text_rc = rc;
    if (dropdown) {
        const int height = rc.bottom - rc.top;
        RECT display_icon{rc.left + height / 3, rc.top + height / 4,
                          rc.left + height * 3 / 4, rc.bottom - height / 4};
        sr::ui::draw_icon(hdc, display_icon, sr::ui::IconGlyph::Display, visual.text);
        text_rc.left += height;
        text_rc.right -= height;
    }
    DrawTextW(hdc, text.c_str(), -1, &text_rc,
              (dropdown ? DT_LEFT : DT_CENTER) | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    if (dropdown) {
        const int height = rc.bottom - rc.top;
        const int half = std::max(2, height / 10);
        const int cx = rc.right - height / 2;
        const int cy = rc.top + height / 2;
        HPEN chevron_pen = CreatePen(PS_SOLID, std::max(1, height / 24), visual.text);
        if (chevron_pen) {
            const HGDIOBJ old = SelectObject(hdc, chevron_pen);
            MoveToEx(hdc, cx - half, cy - half / 3, nullptr);
            LineTo(hdc, cx, cy + half / 3);
            LineTo(hdc, cx + half, cy - half / 3);
            SelectObject(hdc, old);
            DeleteObject(chevron_pen);
        }
    }
}

static void DrawCameraButton(HDC hdc, const RECT& rc, bool enabled,
                             bool pressed, bool hot, bool focused,
                             bool camera_off)
{
    (void)camera_off;
    const int width = rc.right - rc.left;
    const int height = rc.bottom - rc.top;
    const auto interaction = !enabled ? sr::ui::ButtonInteraction::Disabled :
        pressed ? sr::ui::ButtonInteraction::Pressed :
        hot ? sr::ui::ButtonInteraction::Hot : sr::ui::ButtonInteraction::Normal;
    const auto visual = sr::ui::button_visual(sr::ui::ButtonRole::Secondary, interaction);
    HBRUSH fill = CreateSolidBrush(visual.fill);
    HPEN border = CreatePen(PS_SOLID, 1, visual.border);
    const auto old_pen = SelectObject(hdc, border);
    const auto old_brush = SelectObject(hdc, fill);
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, height, height);
    SelectObject(hdc, old_brush);
    SelectObject(hdc, old_pen);
    DeleteObject(fill);
    DeleteObject(border);
    if (focused && enabled) {
        RECT focus = rc;
        InflateRect(&focus, -sr::ui::kButtonFocusInset, -sr::ui::kButtonFocusInset);
        HPEN pen = CreatePen(PS_SOLID, 1, sr::ui::kFocusRing);
        const auto old = SelectObject(hdc, pen);
        const auto old_fill = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
        RoundRect(hdc, focus.left, focus.top, focus.right, focus.bottom, height, height);
        SelectObject(hdc, old_fill);
        SelectObject(hdc, old);
        DeleteObject(pen);
    }
    RECT glyph{rc.left + width / 4, rc.top + height / 4,
               rc.right - width / 4, rc.bottom - height / 4};
    const COLORREF color = !enabled ? sr::ui::kTextDisabled :
        (hot || pressed ? sr::ui::kTextStrong : sr::ui::kText);
    sr::ui::draw_icon(hdc, glyph, sr::ui::IconGlyph::Camera, color,
                      !g_camera_overlay.camera_enabled() || !g_camera_overlay.is_visible());
}

static void DrawMainIconButton(HDC hdc, const RECT& rc, UINT id, bool enabled,
                               bool pressed, bool hot, bool focused)
{
    const int width = rc.right - rc.left;
    const int height = rc.bottom - rc.top;
    const auto interaction = !enabled ? sr::ui::ButtonInteraction::Disabled :
        pressed ? sr::ui::ButtonInteraction::Pressed :
        hot ? sr::ui::ButtonInteraction::Hot : sr::ui::ButtonInteraction::Normal;
    const auto visual = sr::ui::button_visual(sr::ui::ButtonRole::Secondary, interaction);
    HBRUSH fill = CreateSolidBrush(visual.fill);
    HPEN border = CreatePen(PS_SOLID, 1, visual.border);
    const auto old_pen = SelectObject(hdc, border);
    const auto old_brush = SelectObject(hdc, fill);
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, height, height);
    SelectObject(hdc, old_brush);
    SelectObject(hdc, old_pen);
    DeleteObject(fill);
    DeleteObject(border);
    if (focused && enabled) {
        RECT focus = rc;
        InflateRect(&focus, -sr::ui::kButtonFocusInset, -sr::ui::kButtonFocusInset);
        HPEN pen = CreatePen(PS_SOLID, 1, sr::ui::kFocusRing);
        const auto old = SelectObject(hdc, pen);
        const auto old_fill = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
        RoundRect(hdc, focus.left, focus.top, focus.right, focus.bottom, height, height);
        SelectObject(hdc, old_fill);
        SelectObject(hdc, old);
        DeleteObject(pen);
    }

    sr::ui::IconGlyph glyph = sr::ui::IconGlyph::Camera;
    bool slash = false;
    if (id == ID_BTN_SETTINGS) {
        glyph = sr::ui::IconGlyph::Settings;
    } else if (id == ID_BTN_MUTE) {
        glyph = sr::ui::IconGlyph::Microphone;
        slash = g_controller.is_muted();
    } else if (id == ID_BTN_PAUSE) {
        glyph = g_controller.state() == sr::SessionState::Paused
            ? sr::ui::IconGlyph::Play : sr::ui::IconGlyph::Pause;
    } else {
        slash = !g_camera_overlay.camera_enabled() || !g_camera_overlay.is_visible();
    }
    const int inset = width / 4;
    RECT glyph_rc{rc.left + inset, rc.top + inset, rc.right - inset, rc.bottom - inset};
    sr::ui::draw_icon(hdc, glyph_rc, glyph,
        !enabled ? sr::ui::kTextDisabled :
            ((hot || pressed || focused) ? sr::ui::kTextStrong : sr::ui::kText), slash);
}

static void DrawPathPickerButton(HDC hdc, const RECT& rc, bool enabled,
                                 bool pressed, bool hot, bool focused)
{
    const int width = rc.right - rc.left;
    const int height = rc.bottom - rc.top;
    if (hot || pressed) {
        HBRUSH brush = CreateSolidBrush(pressed ? sr::ui::kSurfacePressed : sr::ui::kSurfaceHot);
        if (brush) {
            RECT background = rc;
            InflateRect(&background, -2, -2);
            HPEN pen = CreatePen(PS_SOLID, 1, pressed ? sr::ui::kBorderStrong : sr::ui::kBorder);
            const HGDIOBJ old_brush = SelectObject(hdc, brush);
            const HGDIOBJ old_pen = pen ? SelectObject(hdc, pen) : nullptr;
            RoundRect(hdc, background.left, background.top, background.right,
                      background.bottom, 8, 8);
            if (old_pen) SelectObject(hdc, old_pen);
            SelectObject(hdc, old_brush);
            if (pen) DeleteObject(pen);
            DeleteObject(brush);
        }
    }

    const int cx = (rc.left + rc.right) / 2;
    const int cy = (rc.top + rc.bottom) / 2;
    const int extent = std::max(3, std::min(width, height) / 7);
    HPEN pen = CreatePen(PS_SOLID, 2, enabled ? sr::ui::kTextMuted : sr::ui::kTextDisabled);
    if (pen) {
        const HGDIOBJ old_pen = SelectObject(hdc, pen);
        MoveToEx(hdc, cx - extent / 2, cy - extent, nullptr);
        LineTo(hdc, cx + extent / 2, cy);
        LineTo(hdc, cx - extent / 2, cy + extent);
        SelectObject(hdc, old_pen);
        DeleteObject(pen);
    }

    if (focused) {
        RECT focus = rc;
        InflateRect(&focus, -3, -3);
        DrawFocusRect(hdc, &focus);
    }
}

static void DrawDiagnosticsButton(HDC hdc, const RECT& rc, bool enabled,
                                  bool pressed, bool hot, bool focused)
{
    const int height = rc.bottom - rc.top;
    if (hot || pressed) {
        HBRUSH fill = CreateSolidBrush(pressed ? sr::ui::kSurfacePressed
                                                : sr::ui::kSurfaceHot);
        FillRect(hdc, &rc, fill);
        DeleteObject(fill);
    }
    if (focused && enabled) {
        HPEN focus_pen = CreatePen(PS_SOLID, 1, sr::ui::kFocusRing);
        HGDIOBJ old_pen = SelectObject(hdc, focus_pen);
        HGDIOBJ old_brush = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
        Rectangle(hdc, rc.left, rc.top, rc.right, rc.bottom);
        SelectObject(hdc, old_brush);
        SelectObject(hdc, old_pen);
        DeleteObject(focus_pen);
    }

    const COLORREF text_color = !enabled ? sr::ui::kTextDisabled
        : (hot || pressed ? sr::ui::kTextStrong : sr::ui::kTextMuted);
    const HGDIOBJ old_font = g_font_metric
        ? SelectObject(hdc, g_font_metric) : nullptr;
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, text_color);
    RECT label{rc.left + 6, rc.top, rc.right - 24, rc.bottom};
    DrawTextW(hdc, L"Diagnostics", -1, &label,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    HPEN chevron_pen = CreatePen(PS_SOLID, 2, text_color);
    HGDIOBJ old_pen = SelectObject(hdc, chevron_pen);
    const int cx = rc.right - 12;
    const int cy = rc.top + height / 2;
    if (g_diagnostics_expanded) {
        MoveToEx(hdc, cx - 4, cy + 2, nullptr);
        LineTo(hdc, cx, cy - 2);
        LineTo(hdc, cx + 4, cy + 2);
    } else {
        MoveToEx(hdc, cx - 4, cy - 2, nullptr);
        LineTo(hdc, cx, cy + 2);
        LineTo(hdc, cx + 4, cy - 2);
    }
    SelectObject(hdc, old_pen);
    DeleteObject(chevron_pen);
    if (old_font) SelectObject(hdc, old_font);
}

static void DrawRecordButton(HDC hdc, const RECT& rc, const wchar_t* label,
                             bool enabled, bool pressed, bool hot, bool focused)
{
    COLORREF fill_color = enabled ? sr::ui::kStopping : sr::ui::kSurfaceDisabled;
    if (enabled && hot) fill_color = RGB(255, 82, 82);
    if (enabled && pressed) fill_color = RGB(190, 35, 42);
    HBRUSH fill = CreateSolidBrush(fill_color);
    HPEN border = CreatePen(PS_SOLID, 1, fill_color);
    const auto old_pen = SelectObject(hdc, border);
    const auto old_brush = SelectObject(hdc, fill);
    const int height = rc.bottom - rc.top;
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, height / 2, height / 2);
    SelectObject(hdc, old_brush);
    SelectObject(hdc, old_pen);
    DeleteObject(fill);
    DeleteObject(border);
    if (focused && enabled) {
        RECT focus = rc;
        InflateRect(&focus, -sr::ui::kButtonFocusInset, -sr::ui::kButtonFocusInset);
        HPEN pen = CreatePen(PS_SOLID, 1, sr::ui::kTextStrong);
        const auto old = SelectObject(hdc, pen);
        const auto old_fill = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
        RoundRect(hdc, focus.left, focus.top, focus.right, focus.bottom, height / 2, height / 2);
        SelectObject(hdc, old_fill);
        SelectObject(hdc, old);
        DeleteObject(pen);
    }
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, enabled ? sr::ui::kTextStrong : sr::ui::kTextDisabled);
    RECT text = rc;
    DrawTextW(hdc, label, -1, &text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

static void DrawStatusPill(HDC hdc, const RECT& bounds, sr::SessionState state,
                           UINT dpi, const wchar_t* label)
{
    // This owner-drawn child is invalidated for the recording pulse. Clear its
    // full client area before drawing the current pill so previous pulse frames
    // cannot remain as a second, ghost outline.
    if (g_brush_bg) FillRect(hdc, &bounds, g_brush_bg);

    const int scale = static_cast<int>(dpi ? dpi : 96);
    const auto px = [scale](int value) { return MulDiv(value, scale, 96); };
    const auto tone = StatusToneForState(state);
    const auto visual = sr::ui::status_visual(tone, g_motion_enabled);
    const bool pulse_on = ((GetTickCount64() / 500ULL) % 2ULL) == 0ULL;
    const COLORREF accent =
        sr::ui::status_pulse_color(tone, pulse_on, g_motion_enabled);

    const wchar_t* text_label = label ? label : L"";
#ifdef SR_UI_D2D_STATUS_PILOT
    if (sr::ui::draw_status_pill_d2d(
            hdc, bounds, dpi, text_label, visual.fill, visual.border, accent,
            visual.text)) {
        return;
    }
#endif
    const HGDIOBJ old_font = g_font_bold
        ? SelectObject(hdc, g_font_bold) : nullptr;
    SIZE text_extent{};
    const int text_length = lstrlenW(text_label);
    if (text_length > 0) {
        GetTextExtentPoint32W(hdc, text_label, text_length, &text_extent);
    }

    const int available_width_px = std::max(
        0, static_cast<int>(bounds.right - bounds.left));
    const int available_width_dip = MulDiv(available_width_px, 96, scale);
    const int text_width_dip = MulDiv(
        std::max(0, static_cast<int>(text_extent.cx)), 96, scale);
    const int pill_width_dip = sr::ui::status_pill_width_dip(
        text_width_dip, available_width_dip);
    const int pill_width_px = std::min(available_width_px, px(pill_width_dip));
    RECT pill{bounds.left + (available_width_px - pill_width_px) / 2,
              bounds.top,
              bounds.left + (available_width_px + pill_width_px) / 2,
              bounds.bottom};

    HBRUSH fill_brush = CreateSolidBrush(visual.fill);
    HPEN border_pen = CreatePen(PS_SOLID, 1, visual.border);
    HGDIOBJ old_pen = SelectObject(hdc, border_pen);
    HGDIOBJ old_brush = SelectObject(hdc, fill_brush);
    RoundRect(hdc, pill.left, pill.top, pill.right, pill.bottom, px(14), px(14));
    SelectObject(hdc, old_brush);
    SelectObject(hdc, old_pen);
    DeleteObject(fill_brush);
    DeleteObject(border_pen);

    const int pill_height = pill.bottom - pill.top;
    const int dot_size = px(7);
    const int dot_center_y = pill.top + pill_height / 2;
    RECT dot{pill.left + px(13), dot_center_y - dot_size / 2,
             pill.left + px(13) + dot_size, dot_center_y + (dot_size + 1) / 2};
    HBRUSH dot_brush = CreateSolidBrush(accent);
    HPEN dot_pen = CreatePen(PS_SOLID, 1, accent);
    old_pen = SelectObject(hdc, dot_pen);
    old_brush = SelectObject(hdc, dot_brush);
    Ellipse(hdc, dot.left, dot.top, dot.right, dot.bottom);
    SelectObject(hdc, old_brush);
    SelectObject(hdc, old_pen);
    DeleteObject(dot_brush);
    DeleteObject(dot_pen);

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, visual.text);
    RECT text{dot.right + px(6), pill.top, pill.right - px(8), pill.bottom};
    DrawTextW(hdc, text_label, -1, &text,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (old_font) SelectObject(hdc, old_font);

}

// ----------------------------------------------------------------------------
static void CompleteCloudStartup(HWND hwnd)
{
    if (!g_startup_pending ||
        !g_startup_result_ready.exchange(false, std::memory_order_acq_rel)) return;
    if (g_startup_thread.joinable()) g_startup_thread.join();
    const bool started = g_startup_result.load(std::memory_order_acquire);
    const bool cancel_requested = g_startup_cancel_requested;
    const bool close_after = g_startup_close_pending;
    g_startup_pending = false;
    g_startup_cancel_requested = false;
    g_startup_close_pending = false;

    if (started) {
        g_camera_overlay.set_recording_composition_enabled(
            g_camera_overlay.camera_enabled());
        RemoveTooltipFor(g_lbl_status);
        RemoveTooltipFor(g_lbl_path);
        g_saved_warning_message.clear();
        g_saved_diagnostics_path.clear();
        g_status_tooltip_text.clear();
        g_path_tooltip_text.clear();
        g_record_start_ms = static_cast<int64_t>(sr::QPCClock::instance().now_ms());
        g_paused_total_ms = 0;
        SR_LOG_INFO(L"YouTube recording startup completed");
    }
    if (started && cancel_requested) {
        BeginStopAsync(hwnd, close_after);
        return;
    }
    if (g_startup_worker_exception && !close_after) {
        MessageBoxW(hwnd, L"YouTube startup failed unexpectedly. See the application log for details.",
                    L"YouTube destination", MB_ICONERROR | MB_OK);
    }
    g_startup_worker_exception = false;
    if (close_after) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        return;
    }
    UpdateUI();
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {

    case WM_CREATE: {
        g_motion_enabled = IsClientAreaAnimationEnabled();
        g_brush_diagnostics = CreateSolidBrush(sr::ui::kSurface);
        g_pen_diagnostics = CreatePen(PS_SOLID, 1, sr::ui::kBorder);
        int y = 14;
        RebuildFonts(hwnd);

        g_lbl_title = CreateWindowW(L"STATIC", L"Screen Recorder",
                                    WS_VISIBLE | WS_CHILD,
                                    12, y, 250, 24, hwnd, nullptr, nullptr, nullptr);
        if (g_font_title) {
            SendMessageW(g_lbl_title, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_title), TRUE);
        }

        y += 30;
        g_lbl_status = CreateWindowW(L"STATIC", L"Idle",
                       WS_VISIBLE | WS_CHILD | SS_NOTIFY | SS_OWNERDRAW,
                       78, y, 138, 28, hwnd, (HMENU)ID_LABEL_STATUS, nullptr, nullptr);

        y += 30;
        g_lbl_time = CreateWindowW(L"STATIC", L"00:00:00", WS_VISIBLE | WS_CHILD | SS_CENTER,
                     78, y, 120, 20, hwnd, (HMENU)ID_LABEL_TIME, nullptr, nullptr);

        constexpr const wchar_t* diagnostic_titles[kDiagnosticsTileCount]{
            L"Captured frames", L"Encoded frames", L"Dropped frames",
            L"Duplicate frames", L"Writer queue", L"Encoder / audio"
        };
        constexpr int diagnostic_label_ids[kDiagnosticsTileCount]{
            ID_DIAG_LABEL_FIRST, ID_DIAG_LABEL_FIRST + 1, ID_DIAG_LABEL_FIRST + 2,
            ID_DIAG_LABEL_FIRST + 3, ID_DIAG_LABEL_FIRST + 4, ID_DIAG_LABEL_FIRST + 5
        };
        constexpr int diagnostic_value_ids[kDiagnosticsTileCount]{
            ID_LABEL_FPS, ID_DIAG_VALUE_ENCODED, ID_LABEL_DROPPED,
            ID_DIAG_VALUE_DUPLICATES, ID_DIAG_VALUE_QUEUE, ID_DIAG_VALUE_ENCODER_AUDIO
        };
        for (int i = 0; i < kDiagnosticsTileCount; ++i) {
            g_diag_labels[static_cast<size_t>(i)] = CreateWindowW(
                L"STATIC", diagnostic_titles[i], WS_CHILD | SS_LEFT | SS_CENTERIMAGE,
                0, 0, 0, 0, hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(diagnostic_label_ids[i])),
                nullptr, nullptr);
            g_diag_values[static_cast<size_t>(i)] = CreateWindowW(
                L"STATIC", L"0", WS_CHILD | SS_LEFT | SS_CENTERIMAGE | SS_PATHELLIPSIS,
                0, 0, 0, 0, hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(diagnostic_value_ids[i])),
                nullptr, nullptr);
        }
        y += 30;
        g_lbl_path_icon = CreateWindowW(L"STATIC", L"",
                     WS_VISIBLE | WS_CHILD | SS_OWNERDRAW,
                     0, 0, 0, 0, hwnd,
                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_LABEL_PATH_ICON)),
                     nullptr, nullptr);
        g_lbl_path_caption = CreateWindowW(L"STATIC", L"Save recordings to",
                     WS_VISIBLE | WS_CHILD | SS_LEFT | SS_CENTERIMAGE,
                     42, y, 400, 18, hwnd,
                     (HMENU)ID_LABEL_PATH_CAPTION, nullptr, nullptr);
        g_lbl_path = CreateWindowW(L"STATIC", g_storage.outputDirectory().c_str(),
                     WS_VISIBLE | WS_CHILD | SS_PATHELLIPSIS | SS_NOTIFY,
                     12, y, 700, 20, hwnd, (HMENU)ID_LABEL_PATH, nullptr, nullptr);
        g_btn_path_picker = CreateWindowW(L"BUTTON", L"Change recording folder",
                     WS_VISIBLE | WS_CHILD | BS_OWNERDRAW | WS_TABSTOP,
                     0, 0, 0, 0, hwnd,
                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BTN_PATH_PICKER)),
                     nullptr, nullptr);

        y += 38;
        g_btn_start = CreateWindowW(L"BUTTON", L"Start recording",
                      WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
                      12,  y, 120, 48, hwnd, (HMENU)ID_BTN_START, nullptr, nullptr);
        g_btn_stop  = CreateWindowW(L"BUTTON", L"Stop",
                      WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
                      144, y, 120, 48, hwnd, (HMENU)ID_BTN_STOP, nullptr, nullptr);
        g_btn_pause = CreateWindowW(L"BUTTON", L"Pause",
                      WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
                      276, y, 48, 48, hwnd, (HMENU)ID_BTN_PAUSE, nullptr, nullptr);
        g_btn_mute  = CreateWindowW(L"BUTTON", L"Mute",
                      WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
                      408, y, 48, 48, hwnd, (HMENU)ID_BTN_MUTE, nullptr, nullptr);
        g_btn_camera = CreateWindowW(L"BUTTON", L"Turn camera on",
                      WS_VISIBLE | WS_CHILD | BS_OWNERDRAW | WS_TABSTOP,
                      540, y, 48, 48, hwnd, (HMENU)ID_BTN_CAMERA, nullptr, nullptr);

        y += 42;
        g_btn_settings = CreateWindowW(L"BUTTON", L"Settings",
                         WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
                         12, y, 42, 32, hwnd, (HMENU)ID_BTN_SETTINGS, nullptr, nullptr);
        g_btn_resolution = CreateWindowW(L"BUTTON", L"480p",
                   WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
                         156, y, 92, 28, hwnd, (HMENU)ID_BTN_RESOLUTION, nullptr, nullptr);
        g_btn_diagnostics = CreateWindowW(L"BUTTON", L"Diagnostics",
                         WS_VISIBLE | WS_CHILD | BS_OWNERDRAW | WS_TABSTOP,
                         12, y + 36, 150, 26, hwnd, (HMENU)ID_BTN_DIAGNOSTICS,
                         nullptr, nullptr);

        InstallButtonHover(g_btn_start);
        InstallButtonHover(g_btn_stop);
        InstallButtonHover(g_btn_pause);
        InstallButtonHover(g_btn_mute);
        InstallButtonHover(g_btn_camera);
        InstallButtonHover(g_btn_settings);
        InstallButtonHover(g_btn_resolution);
        InstallButtonHover(g_btn_diagnostics);
        InstallButtonHover(g_btn_path_picker);
        SetTooltipFor(g_btn_path_picker, g_folder_tooltip_text,
                      L"Choose where future recordings are saved");
        SetTooltipFor(g_btn_diagnostics, g_diagnostics_tooltip_text,
                      L"Show recording diagnostics");
        SetTooltipFor(g_btn_resolution, g_resolution_tooltip_text,
                      L"Choose recording resolution and frame rate");

        // Profile label: e.g. "30fps | 848x480 | 4Mbps"
        g_lbl_profile = CreateWindowW(L"STATIC", L"30fps | 848x480 | 4Mbps",
                        WS_VISIBLE | WS_CHILD | SS_CENTER,
                        262, y + 6, 450, 18, hwnd, (HMENU)ID_LABEL_PROFILE, nullptr, nullptr);

        ApplyUIFont(hwnd);
        LayoutMainWindow(hwnd);
        ShowWindow(g_btn_stop, SW_HIDE);
        ShowWindow(g_btn_pause, SW_HIDE);

        SetTimer(hwnd, ID_TIMER_UPDATE, kIdleUiRefreshMs, nullptr);
        UpdateUI();
        break;
    }

    case WM_DRAWITEM: {
        auto* dis = reinterpret_cast<LPDRAWITEMSTRUCT>(lParam);
        if (!dis) break;

        if (sr::ui::draw_dark_menu_item(
                *dis, g_font_ui, GetDpiForWindow(hwnd))) return TRUE;

        if (dis->CtlType == ODT_STATIC && dis->CtlID == ID_LABEL_STATUS) {
            wchar_t status_text[128]{};
            GetWindowTextW(dis->hwndItem, status_text, _countof(status_text));
            const auto display_state = g_stop_flow.stop_in_progress()
                ? sr::SessionState::Stopping : g_controller.state();
            DrawStatusPill(dis->hDC, dis->rcItem, display_state,
                           GetDpiForWindow(hwnd), status_text);
            return TRUE;
        }
        if (dis->CtlType == ODT_STATIC && dis->CtlID == ID_LABEL_PATH_ICON) {
            sr::ui::draw_icon(dis->hDC, dis->rcItem, sr::ui::IconGlyph::Folder,
                              sr::ui::kTextMuted);
            return TRUE;
        }
        if (dis->CtlType != ODT_BUTTON) break;

        wchar_t text[64]{};
        GetWindowTextW(dis->hwndItem, text, _countof(text));

        const UINT id = static_cast<UINT>(dis->CtlID);
        const bool enabled = (dis->itemState & ODS_DISABLED) == 0;
        const bool pressed = (dis->itemState & ODS_SELECTED) != 0;
        const bool hot = ((dis->itemState & ODS_HOTLIGHT) != 0) || (dis->hwndItem == g_hot_button);
        const bool focused = (dis->itemState & ODS_FOCUS) != 0;
        const bool primary = (id == ID_BTN_START);

        if (id == ID_BTN_CAMERA) {
            DrawCameraButton(dis->hDC, dis->rcItem, enabled, pressed, hot, focused,
                !g_camera_overlay.camera_enabled() || !g_camera_overlay.is_visible());
        } else if (id == ID_BTN_DIAGNOSTICS) {
            DrawDiagnosticsButton(dis->hDC, dis->rcItem, enabled, pressed, hot, focused);
        } else if (id == ID_BTN_MUTE || id == ID_BTN_PAUSE || id == ID_BTN_SETTINGS ||
                   id == ID_BTN_PATH_PICKER) {
            if (id == ID_BTN_PATH_PICKER)
                DrawPathPickerButton(dis->hDC, dis->rcItem, enabled, pressed, hot, focused);
            else
                DrawMainIconButton(dis->hDC, dis->rcItem, id, enabled, pressed, hot, focused);
        } else if (id == ID_BTN_START || id == ID_BTN_STOP) {
            DrawRecordButton(dis->hDC, dis->rcItem, text, enabled, pressed, hot, focused);
        } else if (id == ID_BTN_RESOLUTION) {
            DrawButton(dis->hDC, dis->rcItem, text, enabled, pressed, hot,
                       focused, false, true);
        } else {
            DrawButton(dis->hDC, dis->rcItem, text, enabled, pressed, hot, focused, primary);
        }
        return TRUE;
    }

    case WM_MEASUREITEM: {
        auto* measure = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
        if (measure && sr::ui::measure_dark_menu_item(
                *measure, g_font_ui, GetDpiForWindow(hwnd))) return TRUE;
        break;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);

        RECT rc{};
        GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, g_brush_bg);

        const UINT dpi = GetDpiForWindow(hwnd);
        const int ui_scale = static_cast<int>(dpi ? dpi : 96);
        const int header_height = MulDiv(44, ui_scale, 96);
        RECT header{0, 0, rc.right, header_height};
        FillRect(hdc, &header, g_brush_header);

        RECT product_icon{MulDiv(20, ui_scale, 96), MulDiv(11, ui_scale, 96),
                          MulDiv(42, ui_scale, 96), MulDiv(33, ui_scale, 96)};
        sr::ui::draw_icon(hdc, product_icon, sr::ui::IconGlyph::Camera,
                          sr::ui::kAccentHot, false);
        const int footer_reserve = g_diagnostics_expanded
            ? kDiagnosticsExpandedFooterReserveDip : 135;
        const int footer_y = std::max(278,
            MulDiv(rc.bottom, 96, ui_scale) - footer_reserve);
        if (g_diagnostics_expanded && g_brush_diagnostics && g_pen_diagnostics) {
            const int width_dip = MulDiv(rc.right, 96, ui_scale);
            const int gap = 8;
            const int tile_width = std::max(80, (width_dip - 40 - gap * 2) / 3);
            const auto old_brush = SelectObject(hdc, g_brush_diagnostics);
            const auto old_pen = SelectObject(hdc, g_pen_diagnostics);
            for (int i = 0; i < kDiagnosticsTileCount; ++i) {
                const int column = i % 3;
                const int row = i / 3;
                const int x = 20 + column * (tile_width + gap);
                const int y = footer_y + 108 + row * 72;
                RoundRect(hdc, MulDiv(x, ui_scale, 96), MulDiv(y, ui_scale, 96),
                    MulDiv(x + tile_width, ui_scale, 96), MulDiv(y + 64, ui_scale, 96),
                    MulDiv(8, ui_scale, 96), MulDiv(8, ui_scale, 96));
            }
            SelectObject(hdc, old_brush);
            SelectObject(hdc, old_pen);
        }

        RECT accent{0, 0, MulDiv(3, ui_scale, 96), header_height};
        const auto state = g_controller.state();
        const auto tone = StatusToneForState(state);
        const bool pulse_on = ((GetTickCount64() / 500ULL) % 2ULL) == 0ULL;
        HBRUSH accent_brush = CreateSolidBrush(
            sr::ui::status_pulse_color(tone, pulse_on, g_motion_enabled));
        FillRect(hdc, &accent, accent_brush);
        DeleteObject(accent_brush);

        HPEN pen = CreatePen(PS_SOLID, 1, kBorderColor);
        HGDIOBJ old_pen = SelectObject(hdc, pen);
        MoveToEx(hdc, 0, header_height, nullptr);
        LineTo(hdc, rc.right, header_height);
        SelectObject(hdc, old_pen);
        DeleteObject(pen);

        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        HWND child = reinterpret_cast<HWND>(lParam);
        SetBkMode(hdc, TRANSPARENT);
        if (child == g_lbl_profile || child == g_lbl_path || child == g_lbl_path_caption) {
            SetTextColor(hdc, kMutedText);
        } else if (child == g_lbl_title) {
            SetTextColor(hdc, sr::ui::kTextStrong);
            return reinterpret_cast<INT_PTR>(g_brush_header);
        } else {
            for (size_t i = 0; i < g_diag_labels.size(); ++i) {
                if (child == g_diag_labels[i]) {
                    SetTextColor(hdc, sr::ui::kTextMuted);
                    return reinterpret_cast<INT_PTR>(g_brush_diagnostics);
                }
                if (child == g_diag_values[i]) {
                    SetTextColor(hdc, sr::ui::kTextStrong);
                    return reinterpret_cast<INT_PTR>(g_brush_diagnostics);
                }
            }
            SetTextColor(hdc, kTextColor);
        }
        return reinterpret_cast<INT_PTR>(g_brush_bg);
    }

    case WM_CTLCOLORBTN: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetBkColor(hdc, kBgColor);
        SetTextColor(hdc, kTextColor);
        return reinterpret_cast<INT_PTR>(g_brush_bg);
    }

    case WM_TIMER:
        if (wParam == ID_TIMER_UPDATE) {
            if (g_startup_pending && g_startup_result_ready.load(std::memory_order_acquire))
                CompleteCloudStartup(hwnd);
            UpdateUI();
            const auto state = g_controller.state();
            const bool active = state != sr::SessionState::Idle || g_stop_flow.stop_in_progress();
            const UINT desired_interval = active ? kActiveUiRefreshMs : kIdleUiRefreshMs;
            static UINT current_interval = kIdleUiRefreshMs;
            if (desired_interval != current_interval) {
                SetTimer(hwnd, ID_TIMER_UPDATE, desired_interval, nullptr);
                current_interval = desired_interval;
            }

            static ULONGLONG next_power_refresh_ms = 0;
            const ULONGLONG now_ms = GetTickCount64();
            if (now_ms >= next_power_refresh_ms) {
                g_camera_overlay.refresh_power_profile();
                next_power_refresh_ms = now_ms + kPowerProfileRefreshMs;
            }
        }
        break;

    case WM_SETTINGCHANGE:
        g_motion_enabled = IsClientAreaAnimationEnabled();
        InvalidateStatusChrome(hwnd);
        break;

    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        if (mmi) {
            const UINT dpi = GetDpiForWindow(hwnd);
            const int scale = static_cast<int>(dpi ? dpi : 96);
            mmi->ptMinTrackSize.x = MulDiv(480, scale, 96);
            mmi->ptMinTrackSize.y = MulDiv(
                g_diagnostics_expanded ? 560 : 400, scale, 96);
        }
        return 0;
    }

    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) {
            LayoutMainWindow(hwnd);
        }
        return 0;

    case WM_DPICHANGED: {
        const auto* suggested = reinterpret_cast<const RECT*>(lParam);
        if (suggested) {
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                suggested->right - suggested->left,
                suggested->bottom - suggested->top,
                SWP_NOZORDER | SWP_NOACTIVATE);
        }
        RebuildFonts(hwnd);
        LayoutMainWindow(hwnd);
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }

    case WM_SR_STATUS: {
        auto* s = reinterpret_cast<wchar_t*>(lParam);
        if (s) {
            if (std::wstring_view(s).find(L"ranscri") != std::wstring_view::npos) {
                g_transcription_status = s;
                UpdateUI();
            } else if (!g_startup_pending) {
                SetWindowTextW(g_lbl_status, s);
            }
            delete[] s;
        }
        break;
    }
    case WM_SR_START_COMPLETE:
        CompleteCloudStartup(hwnd);
        return 0;
    case WM_SR_ERROR: {
        auto* s = reinterpret_cast<wchar_t*>(lParam);
        if (s) {
            g_saved_warning_message = s;
            CaptureDiagnosticsPathFromResult();
            SetTooltipFor(g_lbl_status, g_status_tooltip_text, g_saved_warning_message);
            MessageBoxW(hwnd, s, L"Screen Recorder Error", MB_ICONERROR | MB_OK);
            delete[] s;
        }
        UpdateUI();
        break;
    }
    case WM_SR_WARNING: {
        auto* message = reinterpret_cast<wchar_t*>(lParam);
        g_saved_warning_message = message ? message : L"Recording saved with warnings.";
        delete[] message;
        CaptureDiagnosticsPathFromResult();
        UpdateUI();
        SetTooltipFor(g_lbl_status, g_status_tooltip_text, g_saved_warning_message);
        const auto output_path = g_controller.output_path();
        SetTooltipFor(g_lbl_path, g_path_tooltip_text,
            L"Click to open the saved recording or folder: " + output_path);
        break;
    }
    case WM_SR_STOP_COMPLETE: {
        JoinStopThreadIfFinished();
        g_camera_overlay.set_recording_composition_enabled(false);
        const bool exit_after_stop = g_stop_flow.complete_stop();
        const auto outcome = g_controller.last_recording_outcome();
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
        if (g_youtube_finalize_failed.exchange(false, std::memory_order_acq_rel)) {
            MessageBoxW(hwnd,
                L"The local stop finished, but YouTube did not confirm the broadcast end. Check YouTube Studio to verify and end the private broadcast if needed.",
                L"YouTube finalization", MB_ICONWARNING | MB_OK);
        }
#endif
        if (g_saved_warning_message.empty()) {
            const std::wstring output_path = g_controller.output_path();
            switch (outcome) {
                case sr::RecordingOutcome::Complete:
                    g_saved_warning_message = L"Recording saved successfully.\n\nFile: " + output_path;
                    break;
                case sr::RecordingOutcome::CompleteWithWarnings:
                    g_saved_warning_message = L"Recording was saved with warnings.\n\nFile: " + output_path;
                    break;
                case sr::RecordingOutcome::Incomplete:
                    g_saved_warning_message = L"Recording is incomplete; review it before relying on it.\n\nFile: " + output_path;
                    break;
                case sr::RecordingOutcome::FailedPartialKept:
                    g_saved_warning_message = L"Finalization failed. The partial file was retained for inspection.\n\nFile: " + output_path;
                    break;
                case sr::RecordingOutcome::NotRun:
                    break;
            }
        }
        CaptureDiagnosticsPathFromResult();
        if (!g_saved_warning_message.empty()) {
            SetTooltipFor(g_lbl_status, g_status_tooltip_text, g_saved_warning_message);
        }
        if (wParam != 0) {
            SR_LOG_INFO(L"Recording stopped");
        }
        UpdateUI();
        InvalidateStatusChrome(hwnd);
        if (exit_after_stop) {
            if (g_camera_overlay.begin_shutdown()) {
                DestroyWindow(hwnd);
            } else {
                g_camera_shutdown_pending = true;
                UpdateUI();
            }
        }
        return 0;
    }
    case sr::kCameraShutdownCompleteMessage:
        if (g_controller.state_is_idle() && !g_stop_flow.stop_in_progress() &&
            g_camera_overlay.capture_stopping() == false) {
            DestroyWindow(hwnd);
        }
        return 0;
    case WM_SR_STOP_REQUEST:
        BeginStopAsync(hwnd, false);
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {

        case ID_LABEL_STATUS:
            if (HIWORD(wParam) == STN_CLICKED &&
                g_controller.transcription_retry_available()) {
                const int retry = MessageBoxW(hwnd,
                    L"The retained AAC audio is available. Retry local English transcription now?",
                    L"Retry transcription", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON1);
                if (retry == IDYES) {
                    g_transcription_status = L"Preparing transcription retry…";
                    if (!g_controller.retry_transcription())
                        g_transcription_status = L"Could not queue transcription retry.";
                    UpdateUI();
                }
                break;
            }
            if (HIWORD(wParam) == STN_CLICKED && !g_saved_warning_message.empty()) {
                const auto outcome = g_controller.last_recording_outcome();
                const UINT icon = outcome == sr::RecordingOutcome::Incomplete ||
                                  outcome == sr::RecordingOutcome::FailedPartialKept
                    ? MB_ICONWARNING
                    : (outcome == sr::RecordingOutcome::Complete
                        ? MB_ICONINFORMATION : MB_ICONWARNING);
                std::wstring detail = g_saved_warning_message;
                if (!g_saved_diagnostics_path.empty()) {
                    detail += L"\n\nOpen the diagnostics file?";
                    if (MessageBoxW(hwnd, detail.c_str(), L"Recording result",
                                    MB_YESNO | icon | MB_DEFBUTTON2) == IDYES) {
                        ShellExecuteW(hwnd, L"open", g_saved_diagnostics_path.c_str(),
                                      nullptr, nullptr, SW_SHOWNORMAL);
                    }
                } else {
                    MessageBoxW(hwnd, detail.c_str(), L"Recording result", MB_OK | icon);
                }
            }
            break;

        case ID_LABEL_PATH:
            if (HIWORD(wParam) == STN_CLICKED && g_lbl_path) {
                const std::wstring& recording = g_controller.output_path();
                const std::wstring path = recording.empty()
                    ? g_storage.outputDirectory() : recording;
                if (!path.empty())
                    ShellExecuteW(hwnd, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            break;

        case ID_BTN_PATH_PICKER:
            if (!g_controller.state_is_idle()) {
                MessageBoxW(hwnd,
                    L"Stop the current recording before changing its save folder.",
                    L"Recording folder", MB_ICONINFORMATION | MB_OK);
                break;
            }
            {
                const std::wstring selected = sr::BrowseForOutputFolder(
                    hwnd, g_storage.outputDirectory());
                if (selected.empty()) break;
                if (auto result = g_storage.setOutputDirectory(selected); !result) {
                    MessageBoxW(hwnd,
                        L"That folder could not be used. The current save folder is unchanged.",
                        L"Recording folder", MB_ICONWARNING | MB_OK);
                    break;
                }
                g_settings.output_dir = selected;
                g_settings.save();
                SetOutputPathLabel(selected, false);
                SR_LOG_INFO(L"Output folder changed from main window: %s", selected.c_str());
            }
            break;

        case ID_BTN_START:
        {
            if (g_startup_pending || g_startup_thread.joinable()) break;
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
            if (g_settings.youtube_destination || g_settings.both_destination) {
                if (!sr::youtube::account_connected()) {
                    MessageBoxW(hwnd,
                        L"Connect your Google account first. Open Settings and click Connect YouTube account; sign-in opens in your browser. No stream will be created until you click Start again.",
                        L"YouTube account required", MB_ICONINFORMATION | MB_OK);
                    break;
                }
                const int confirm = MessageBoxW(hwnd,
                    L"Start a PRIVATE YouTube broadcast now? Screen content and enabled audio/camera will be sent to YouTube after you confirm. The broadcast will be ended when you stop recording.",
                    L"Start private livestream", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
                if (confirm != IDYES) break;
            }
#endif
            const auto selected_destination =
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
                g_settings.both_destination ? sr::RecordingDestination::Both :
                (g_settings.youtube_destination ? sr::RecordingDestination::YouTube
                                                : sr::RecordingDestination::Local);
#else
                sr::RecordingDestination::Local;
#endif
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
            if (selected_destination == sr::RecordingDestination::YouTube ||
                selected_destination == sr::RecordingDestination::Both) {
                g_startup_pending = true;
                g_startup_close_pending = false;
                g_startup_cancel_requested = false;
                g_startup_worker_exception = false;
                g_startup_result_ready.store(false, std::memory_order_release);
                g_startup_result.store(false, std::memory_order_release);
                g_youtube_finalize_failed.store(false, std::memory_order_release);
                UpdateUI();
                try {
                    const auto resolution_height = g_settings.resolution_height;
                    const auto frame_rate = g_settings.fps;
                    g_startup_thread = std::thread([hwnd, selected_destination,
                                                    resolution_height, frame_rate] {
                        bool started = false;
                        bool broadcast_prepared = false;
                        std::wstring stream_url;
                        try {
                            if (!sr::youtube::prepare_private_broadcast(
                                    resolution_height, frame_rate, stream_url)) {
                                g_startup_worker_exception = true;
                                SR_LOG_ERROR(L"Could not prepare a private YouTube broadcast. Check account authorization, API access and worker setup.");
                            } else {
                                broadcast_prepared = true;
                                if (!SetEnvironmentVariableW(L"SR_YOUTUBE_RTMPS_URL",
                                                             stream_url.c_str())) {
                                    SR_LOG_ERROR(L"Could not pass the RTMPS configuration to the recorder.");
                                    (void)sr::youtube::cancel_broadcast();
                                    broadcast_prepared = false;
                                    SecureZeroMemory(stream_url.data(),
                                        stream_url.size() * sizeof(wchar_t));
                                    stream_url.clear();
                                } else {
                                    started = g_controller.start(selected_destination);
                                    // SessionController consumes and clears this value during
                                    // startup; clear any value left after an early failure.
                                    SetEnvironmentVariableW(L"SR_YOUTUBE_RTMPS_URL", nullptr);
                                    SecureZeroMemory(stream_url.data(),
                                        stream_url.size() * sizeof(wchar_t));
                                    stream_url.clear();
                                    if (started) {
                                        bool active = false;
                                        for (int attempt = 0; attempt < 90 && !active; ++attempt) {
                                            active = sr::youtube::stream_is_active();
                                            if (!active) Sleep(1000);
                                        }
                                        if (active && sr::youtube::transition_live()) {
                                            g_youtube_broadcast_active.store(true,
                                                std::memory_order_release);
                                        } else {
                                            SR_LOG_ERROR(L"YouTube did not become active or rejected the private live transition.");
                                            (void)g_controller.stop();
                                            started = false;
                                            (void)sr::youtube::cancel_broadcast();
                                            broadcast_prepared = false;
                                            g_startup_worker_exception = true;
                                        }
                                    }
                                    if (!started && broadcast_prepared) {
                                        (void)sr::youtube::cancel_broadcast();
                                        broadcast_prepared = false;
                                    }
                                }
                            }
                        } catch (const std::exception& error) {
                            g_startup_worker_exception = true;
                            (void)error;
                            SetEnvironmentVariableW(L"SR_YOUTUBE_RTMPS_URL", nullptr);
                            SR_LOG_ERROR(L"YouTube startup worker failed; sensitive worker output was suppressed.");
                            SecureZeroMemory(stream_url.data(),
                                stream_url.size() * sizeof(wchar_t));
                            if (broadcast_prepared) (void)sr::youtube::cancel_broadcast();
                        } catch (...) {
                            g_startup_worker_exception = true;
                            SetEnvironmentVariableW(L"SR_YOUTUBE_RTMPS_URL", nullptr);
                            SR_LOG_ERROR(L"YouTube startup worker failed with an unknown error.");
                            SecureZeroMemory(stream_url.data(),
                                stream_url.size() * sizeof(wchar_t));
                            if (broadcast_prepared) (void)sr::youtube::cancel_broadcast();
                        }
                        g_startup_result.store(started, std::memory_order_release);
                        g_startup_result_ready.store(true, std::memory_order_release);
                        if (!PostMessageW(hwnd, WM_SR_START_COMPLETE, 0, 0)) {
                            SR_LOG_WARN(L"Cloud-start completion message was not queued; UI timer will collect the result.");
                        }
                    });
                } catch (const std::system_error& error) {
                    g_startup_pending = false;
                    g_startup_result_ready.store(false, std::memory_order_release);
                    SR_LOG_ERROR(L"Could not create cloud startup worker: %S", error.what());
                    MessageBoxW(hwnd, L"Could not start the YouTube connection worker.",
                                L"YouTube destination", MB_ICONERROR | MB_OK);
                    UpdateUI();
                }
                break;
            }
#endif
            bool local_started = false;
            try {
                local_started = g_controller.start(selected_destination);
            } catch (const std::exception& error) {
                SR_LOG_ERROR(L"Recording startup failed with an exception: %S", error.what());
                MessageBoxW(hwnd, L"Recording startup failed unexpectedly. See the application log for details.",
                            L"Screen Recorder", MB_ICONERROR | MB_OK);
            } catch (...) {
                SR_LOG_ERROR(L"Recording startup failed with an unknown exception");
                MessageBoxW(hwnd, L"Recording startup failed unexpectedly. See the application log for details.",
                            L"Screen Recorder", MB_ICONERROR | MB_OK);
            }
            if (local_started) {
                g_camera_overlay.set_recording_composition_enabled(
                    g_camera_overlay.camera_enabled());
                g_transcription_status.clear();
                RemoveTooltipFor(g_lbl_status);
                RemoveTooltipFor(g_lbl_path);
                g_saved_warning_message.clear();
                g_saved_diagnostics_path.clear();
                g_status_tooltip_text.clear();
                g_path_tooltip_text.clear();
                g_record_start_ms = static_cast<int64_t>(sr::QPCClock::instance().now_ms());
                g_paused_total_ms = 0;
                SR_LOG_INFO(L"Recording started");
            }
            UpdateUI();
            break;
        }

        case ID_BTN_STOP:
            if (g_startup_pending) {
                if (!g_startup_cancel_requested) {
                    g_startup_cancel_requested = true;
                    (void)g_controller.request_startup_cancel();
                }
                UpdateUI();
                break;
            }
            if (g_controller.state_is_idle() && g_controller.transcription_running()) {
                g_controller.cancel_transcription();
                g_transcription_status = L"Cancelling transcription…";
                UpdateUI();
                break;
            }
            BeginStopAsync(hwnd, false);
            break;

        case ID_BTN_PAUSE:
            if (g_controller.is_recording()) {
                if (g_controller.pause()) {
                    g_pause_start_ms = static_cast<int64_t>(sr::QPCClock::instance().now_ms());
                    SR_LOG_INFO(L"Recording paused");
                }
            } else if (g_controller.is_paused()) {
                if (g_controller.resume()) {
                    g_paused_total_ms += static_cast<int64_t>(
                        sr::QPCClock::instance().now_ms()) - g_pause_start_ms;
                    SR_LOG_INFO(L"Recording resumed");
                }
            }
            UpdateUI();
            break;

        case ID_BTN_MUTE:
            g_controller.set_muted(!g_controller.is_muted());
            SR_LOG_INFO(L"Mic %s", g_controller.is_muted() ? L"muted" : L"unmuted");
            UpdateUI();
            break;

        case ID_BTN_CAMERA:
            g_camera_overlay.handle_main_camera_button(hwnd);
            UpdateUI();
            break;

        case ID_BTN_DIAGNOSTICS: {
            g_diagnostics_expanded = !g_diagnostics_expanded;
            if (g_btn_diagnostics) InvalidateRect(g_btn_diagnostics, nullptr, FALSE);
            SetTooltipFor(g_btn_diagnostics, g_diagnostics_tooltip_text,
                g_diagnostics_expanded ? L"Hide recording diagnostics"
                                       : L"Show recording diagnostics");
            RECT window{};
            if (GetWindowRect(hwnd, &window)) {
                const UINT dpi = GetDpiForWindow(hwnd);
                const int delta = MulDiv(kDiagnosticsExpandedHeightDip,
                                         static_cast<int>(dpi ? dpi : 96), 96);
                SetWindowPos(hwnd, nullptr, 0, 0,
                    window.right - window.left,
                    window.bottom - window.top + (g_diagnostics_expanded ? delta : -delta),
                    SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
            LayoutMainWindow(hwnd);
            break;
        }

        case ID_BTN_SETTINGS:
            if (!g_controller.state_is_idle()) {
                MessageBoxW(hwnd,
                    L"Please stop the recording before changing settings.",
                    L"Settings", MB_ICONINFORMATION | MB_OK);
                break;
            }
            {
            const bool previous_camera_startup_preference = g_settings.camera_overlay_enabled;
            if (sr::ShowSettingsDialog(hwnd, g_settings)) {
                // Apply output directory
                if (!g_settings.output_dir.empty()) {
                    if (auto result = g_storage.setOutputDirectory(g_settings.output_dir); !result) {
                        MessageBoxW(hwnd,
                            L"The selected recording folder could not be created. The previous folder will remain active.",
                            L"Screen Recorder", MB_ICONWARNING | MB_OK);
                        g_settings.output_dir = g_storage.outputDirectory();
                    }
                } else {
                    g_storage.resolveDefaultDirectory();
                }
                ApplyEncoderProfileFromSettings();
                ApplyCameraProfileFromSettings();
                g_controller.set_automatic_transcription_enabled(
                    g_settings.automatic_transcription_enabled);
                // Persist
                g_settings.save();

                // Camera overlay
                if (g_settings.camera_overlay_enabled != previous_camera_startup_preference) {
                    if (g_settings.camera_overlay_enabled) g_camera_overlay.start(g_hwnd);
                    else g_camera_overlay.close_overlay();
                }

                UpdateProfileLabel();
                // Refresh path display
                SetOutputPathLabel(g_storage.outputDirectory(), false);
                SR_LOG_INFO(L"Settings applied: %u fps, resolution=%up, dir=%s",
                            g_settings.fps,
                            g_settings.resolution_height,
                            g_settings.output_dir.empty() ? L"(default)" : g_settings.output_dir.c_str());
            }
            }
            break;

        case ID_BTN_RESOLUTION:
            if (!g_controller.state_is_idle()) {
                MessageBoxW(hwnd,
                    L"Please stop the recording before changing resolution.",
                    L"Resolution", MB_ICONINFORMATION | MB_OK);
                break;
            }
            const uint32_t selected_resolution = ShowResolutionMenu(hwnd);
            if (!selected_resolution || selected_resolution == g_settings.resolution_height) break;
            g_settings.set_resolution(selected_resolution);
            ApplyEncoderProfileFromSettings();
            ApplyCameraProfileFromSettings();
#if !defined(SR_LOCAL_DESKTOP_UI_SMOKE)
            g_settings.save();
#endif
            UpdateProfileLabel();
            SR_LOG_INFO(L"Resolution changed: %up (%u bps)",
                        g_settings.resolution_height, g_settings.bitrate_bps);
            UpdateUI();
            break;
        }
        break;

    case WM_CLOSE:
        if (g_startup_pending) {
            g_startup_close_pending = true;
            if (!g_startup_cancel_requested) {
                g_startup_cancel_requested = true;
                (void)g_controller.request_startup_cancel();
            }
            UpdateUI();
            return 0;
        }
        if (!g_controller.state_is_idle() || g_stop_flow.stop_in_progress()) {
            BeginStopAsync(hwnd, true);
            return 0;
        }
        if (g_camera_overlay.begin_shutdown()) {
            DestroyWindow(hwnd);
        } else {
            g_camera_shutdown_pending = true;
            UpdateUI();
        }
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, ID_TIMER_UPDATE);
        JoinStopThreadIfFinished();
        if (g_startup_thread.joinable()) {
            (void)g_controller.request_startup_cancel();
            g_startup_thread.join();
        }
        if (!g_controller.state_is_idle()) g_controller.stop();
        if (g_font_ui) {
            DeleteObject(g_font_ui);
            g_font_ui = nullptr;
        }
        if (g_font_bold) {
            DeleteObject(g_font_bold);
            g_font_bold = nullptr;
        }
        if (g_font_title) {
            DeleteObject(g_font_title);
            g_font_title = nullptr;
        }
        if (g_font_metric) {
            DeleteObject(g_font_metric);
            g_font_metric = nullptr;
        }
        if (g_font_diagnostic_label) {
            DeleteObject(g_font_diagnostic_label);
            g_font_diagnostic_label = nullptr;
        }
        if (g_font_diagnostic_value) {
            DeleteObject(g_font_diagnostic_value);
            g_font_diagnostic_value = nullptr;
        }
        if (g_font_clock) {
            DeleteObject(g_font_clock);
            g_font_clock = nullptr;
        }
        if (g_brush_header) {
            DeleteObject(g_brush_header);
            g_brush_header = nullptr;
        }
        if (g_brush_diagnostics) {
            DeleteObject(g_brush_diagnostics);
            g_brush_diagnostics = nullptr;
        }
        if (g_pen_diagnostics) {
            DeleteObject(g_pen_diagnostics);
            g_pen_diagnostics = nullptr;
        }
        if (g_brush_bg) {
            DeleteObject(g_brush_bg);
            g_brush_bg = nullptr;
        }
        PostQuitMessage(0);
        break;

    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    return 0;
}

// ----------------------------------------------------------------------------
int WINAPI wWinMain(
    _In_ HINSTANCE hInstance,
    _In_opt_ HINSTANCE,
    _In_ LPWSTR,
    _In_ int nCmdShow)
{
    INITCOMMONCONTROLSEX common_controls{};
    common_controls.dwSize = sizeof(common_controls);
    common_controls.dwICC = ICC_WIN95_CLASSES;
    InitCommonControlsEx(&common_controls);

    const HRESULT com_init_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(com_init_hr)) {
        wchar_t error_message[160]{};
        _snwprintf_s(error_message, _countof(error_message), _TRUNCATE,
                     L"Windows COM initialization failed (HRESULT 0x%08X).",
                     static_cast<unsigned int>(com_init_hr));
        MessageBoxW(nullptr, error_message, L"Screen Recorder Startup Failed",
                    MB_OK | MB_ICONERROR);
        return 1;
    }

    if (!g_brush_bg) {
        g_brush_bg = CreateSolidBrush(kBgColor);
    }
    if (!g_brush_header) {
        g_brush_header = CreateSolidBrush(sr::ui::kHeaderBackground);
    }

#ifdef _DEBUG
    // Attach a console in debug builds so SR_LOG_* output (stderr) is visible
    if (AllocConsole()) {
        FILE* fp = nullptr;
        _wfreopen_s(&fp, L"CONOUT$", L"w", stderr);
        _wfreopen_s(&fp, L"CONOUT$", L"w", stdout);
    }
#endif

    // Keep the process at normal priority. Audio deadlines are handled by the
    // audio worker's MMCSS policy instead of elevating the whole application.
    SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);

    SR_LOG_INFO(L"ScreenRecorder starting...");

    // Load persisted settings and apply to storage + encoder profile
    g_settings.load();
#if defined(SR_LOCAL_DESKTOP_UI_SMOKE)
    // The local desktop smoke target uses an isolated output directory and
    // disables camera/audio capture without changing the user's settings file.
    g_settings.camera_overlay_enabled = false;
    wchar_t smoke_output_dir[MAX_PATH]{};
    const DWORD smoke_output_length = GetEnvironmentVariableW(
        L"SCREEN_RECORDER_UI_SMOKE_OUTPUT_DIR", smoke_output_dir, _countof(smoke_output_dir));
    if (smoke_output_length > 0 && smoke_output_length < _countof(smoke_output_dir)) {
        g_settings.output_dir = smoke_output_dir;
    }
#endif
    if (!g_settings.output_dir.empty()) {
        if (auto result = g_storage.setOutputDirectory(g_settings.output_dir); !result) {
            SR_LOG_WARN(L"Configured recording folder could not be applied (error=%d); retaining the default folder",
                        result.error().value());
            g_settings.output_dir = g_storage.outputDirectory();
        }
    }
    {
        ApplyEncoderProfileFromSettings();
        ApplyCameraProfileFromSettings();
    }

    g_controller.initialize(
        &g_storage,
        [](const std::wstring& status) {
            if (!g_hwnd) return;
            auto* copy = new wchar_t[status.size() + 1];
            wcscpy_s(copy, status.size() + 1, status.c_str());
            PostMessageW(g_hwnd, WM_SR_STATUS, 0, reinterpret_cast<LPARAM>(copy));
        },
        [](const std::wstring& error) {
            if (!g_hwnd) return;
            auto* copy = new wchar_t[error.size() + 1];
            wcscpy_s(copy, error.size() + 1, error.c_str());
            PostMessageW(g_hwnd, WM_SR_ERROR, 0, reinterpret_cast<LPARAM>(copy));
        },
        []() {
            if (g_hwnd) PostMessageW(g_hwnd, WM_SR_STOP_REQUEST, 0, 0);
        },
        [](const std::wstring& warning) {
            if (!g_hwnd) return;
            auto* copy = new (std::nothrow) wchar_t[warning.size() + 1];
            if (!copy) return;
            wcscpy_s(copy, warning.size() + 1, warning.c_str());
            if (!PostMessageW(g_hwnd, WM_SR_WARNING, 0, reinterpret_cast<LPARAM>(copy))) {
                delete[] copy;
            }
        }
    );
    if (!g_camera_overlay.set_shared_d3d_resources(
            g_controller.shared_d3d_device(),
            g_controller.shared_d3d_context(),
            g_controller.shared_dxgi_device_manager())) {
        SR_LOG_WARN(L"CameraOverlay: shared recorder D3D11 resources were unavailable; camera may create a private device");
    }
    g_camera_overlay.set_camera_frame_mailbox(g_camera_frame_mailbox);
    g_controller.set_camera_frame_mailbox(g_camera_frame_mailbox);
    g_controller.set_automatic_transcription_enabled(
        g_settings.automatic_transcription_enabled);
#if !defined(SR_LOCAL_DESKTOP_UI_SMOKE)
    wchar_t audio_trace_mode[8]{};
    wchar_t audio_trace_loopback_only[8]{};
    const DWORD audio_trace_mode_length = GetEnvironmentVariableW(
        L"SR_AUDIO_PATH_TRACE", audio_trace_mode, _countof(audio_trace_mode));
    const DWORD audio_trace_loopback_length = GetEnvironmentVariableW(
        L"SR_AUDIO_PATH_TRACE_LOOPBACK_ONLY", audio_trace_loopback_only,
        _countof(audio_trace_loopback_only));
    if (audio_trace_mode_length == 1 && audio_trace_mode[0] == L'1' &&
        audio_trace_loopback_length == 1 && audio_trace_loopback_only[0] == L'1') {
        if (!g_controller.set_audio_sources_enabled(false, true)) {
            SR_LOG_ERROR(L"Audio-path diagnostic could not select loopback-only capture.");
            return 5;
        }
        SR_LOG_INFO(L"Audio-path diagnostic selected loopback-only capture for this process.");
    }
#endif
#if defined(SR_LOCAL_DESKTOP_PERF_TEST)
    // The matched desktop performance runner uses controlled loopback audio
    // without initializing the microphone capture device. This is compiled
    // only into the local profiling executable, never the production app.
    wchar_t local_perf_loopback_only[8]{};
    const DWORD local_perf_loopback_length = GetEnvironmentVariableW(
        L"SR_LOCAL_PERF_LOOPBACK_ONLY", local_perf_loopback_only,
        _countof(local_perf_loopback_only));
    if (local_perf_loopback_length == 1 && local_perf_loopback_only[0] == L'1' &&
        !g_controller.set_audio_sources_enabled(false, true)) {
        SR_LOG_ERROR(L"Local performance runner could not select loopback-only capture.");
        return 5;
    }
#endif
#if defined(SR_LOCAL_DESKTOP_UI_SMOKE)
    if (!g_controller.set_audio_sources_enabled(false, false)) {
        SR_LOG_ERROR(L"Desktop UI smoke could not disable audio sources before recording.");
        return 5;
    }
#endif

    const UINT queried_initial_dpi = GetDpiForSystem();
    const UINT initial_dpi = queried_initial_dpi ? queried_initial_dpi : 96;
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInstance;
    wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = g_brush_bg;
    wc.lpszClassName = L"ScreenRecorderClass";
    wc.hIcon         = sr::load_app_icon(hInstance);
    wc.hIconSm       = sr::load_app_icon(hInstance,
        GetSystemMetricsForDpi(SM_CXSMICON, initial_dpi),
        GetSystemMetricsForDpi(SM_CYSMICON, initial_dpi));
    RegisterClassExW(&wc);

    g_hwnd = CreateWindowExW(
        0, L"ScreenRecorderClass", sr::kAppWindowTitle,
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 560, 440,
        nullptr, nullptr, hInstance, nullptr
    );
    if (g_hwnd) {
        // CW_USEDEFAULT chooses the monitor, so size the hidden window from
        // that HWND's actual DPI rather than assuming system DPI matches it.
        const UINT window_dpi = GetDpiForWindow(g_hwnd);
        if (window_dpi > 96) {
            const int width = MulDiv(560, static_cast<int>(window_dpi), 96);
            const int height = MulDiv(440, static_cast<int>(window_dpi), 96);
            SetWindowPos(g_hwnd, nullptr, 0, 0, width, height,
                SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    SetTooltipFor(g_btn_diagnostics, g_diagnostics_tooltip_text,
                  L"Show recording diagnostics");

    EnableDarkTitleBar(g_hwnd);

    ShowWindow(g_hwnd, nCmdShow);
    UpdateWindow(g_hwnd);

    // T043: Check WGC availability — disable Start if screen capture is unsupported.
    if (!sr::CaptureEngine::is_wgc_supported()) {
        SR_LOG_ERROR(L"[T043] Windows Graphics Capture is not supported on this system.");
        MessageBoxW(g_hwnd,
            L"Screen capture is not available on this system.\n"
            L"Requires Windows 10 version 1903 (build 18362) or later.\n\n"
            L"Recording is disabled.",
            L"Screen Capture Unavailable", MB_ICONERROR | MB_OK);
        EnableWindow(g_btn_start, FALSE);
    }

    // T030: Inspect orphaned *.partial.mp4 files without claiming they are recovered.
    {
        auto orphans = g_storage.findOrphanedFiles();
        for (const auto& orphan : orphans) {
            const auto inspection = sr::inspect_orphan_partial(orphan);
            if (!inspection.succeeded) {
                SR_LOG_WARN(L"Could not inspect orphan partial '%s': %u; keeping it",
                            orphan.c_str(), inspection.error_code);
                continue;
            }

            wchar_t size_text[64]{};
            _snwprintf_s(size_text, _countof(size_text), _TRUNCATE,
                         L"%llu bytes",
                         static_cast<unsigned long long>(inspection.file_size_bytes));
            std::wstring msg =
                L"An incomplete recording was found:\n\n" + orphan +
                L"\n\nSize: " + size_text +
                L"\n\nThe media has not been validated. No recovery operation is available yet.\n\n"
                L"Yes     \u2192 Keep the file unchanged\n"
                L"No      \u2192 Choose whether to delete it\n"
                L"Cancel  \u2192 Decide later";
            int choice = MessageBoxW(g_hwnd, msg.c_str(),
                                     L"Incomplete Recording Found",
                                     MB_YESNOCANCEL | MB_ICONWARNING | MB_DEFBUTTON1);
            if (choice == IDYES) {
                SR_LOG_INFO(L"Keeping unvalidated orphan partial unchanged: %s",
                            orphan.c_str());
            } else if (choice == IDNO) {
                const int confirm = MessageBoxW(
                    g_hwnd,
                    (L"Permanently delete this incomplete recording?\n\n" + orphan +
                     L"\n\nThis cannot be undone.").c_str(),
                    L"Confirm Delete", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
                if (confirm == IDYES) {
                    const auto deletion = sr::delete_orphan_partial(orphan, true);
                    if (deletion.succeeded) {
                        SR_LOG_INFO(L"Orphan deleted after confirmation: %s",
                                    orphan.c_str());
                    } else {
                        SR_LOG_ERROR(L"Orphan delete failed: %u; preserved '%s'",
                                     deletion.error_code, orphan.c_str());
                        wchar_t err[512]{};
                        _snwprintf_s(err, _countof(err), _TRUNCATE,
                                     L"Could not delete this incomplete recording:\n\n%s\n\nError: %u",
                                     orphan.c_str(), deletion.error_code);
                        MessageBoxW(g_hwnd, err, L"Delete Failed",
                                    MB_ICONERROR | MB_OK);
                    }
                }
            }
            // Cancel leaves the file unchanged.
        }
    }

    UpdateProfileLabel();

    if (g_settings.camera_overlay_enabled) {
        g_camera_overlay.start(g_hwnd);
    }

    MSG msg_loop{};
    while (GetMessageW(&msg_loop, nullptr, 0, 0)) {
        TranslateMessage(&msg_loop);
        DispatchMessageW(&msg_loop);
    }

    g_camera_overlay.stop();
    CoUninitialize();
    if (g_brush_bg) {
        DeleteObject(g_brush_bg);
        g_brush_bg = nullptr;
    }
    return static_cast<int>(msg_loop.wParam);
}

