#include <windows.h>
#include <dwmapi.h>
#include <psapi.h>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>
#include <cwchar>
#include <iostream>
#include <iomanip>

namespace fs = std::filesystem;
constexpr wchar_t kCoverClass[] = L"ScreenRecorderAudioTraceCover";
constexpr wchar_t kRecorderClass[] = L"ScreenRecorderClass";
constexpr wchar_t kWorkloadClass[] = L"ScreenRecorderM0BenchmarkWorkload";
constexpr COLORREF kCoverColor = RGB(48, 8, 80);
constexpr COLORREF kWorkloadColor = RGB(16, 16, 16);
constexpr COLORREF kMotionWorkloadColor = RGB(24, 27, 33);
constexpr int kStartId = 1001, kStopId = 1002, kPauseId = 1003, kMuteId = 1004;

LRESULT CALLBACK cover_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_ERASEBKGND) return 1;
    if (m == WM_PAINT) {
        PAINTSTRUCT ps{}; HDC dc = BeginPaint(h, &ps); RECT r{};
        GetClientRect(h, &r); HBRUSH b = CreateSolidBrush(kCoverColor);
        FillRect(dc, &r, b); DeleteObject(b); EndPaint(h, &ps); return 0;
    }
    if (m == WM_CLOSE || m == WM_DESTROY) { DestroyWindow(h); return 0; }
    return DefWindowProcW(h, m, w, l);
}
struct WindowSearch { DWORD pid; const wchar_t* cls; HWND result; };
BOOL CALLBACK find_window(HWND h, LPARAM p) {
    auto* s = reinterpret_cast<WindowSearch*>(p); DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != s->pid) return TRUE;
    wchar_t name[128]{};
    if (GetClassNameW(h, name, 128) > 0 && wcscmp(name, s->cls) == 0) {
        s->result = h; return FALSE;
    }
    return TRUE;
}
HWND wait_window(DWORD pid, const wchar_t* cls, DWORD ms) {
    const ULONGLONG end = GetTickCount64() + ms;
    while (GetTickCount64() < end) {
        WindowSearch s{pid, cls, nullptr}; EnumWindows(find_window, reinterpret_cast<LPARAM>(&s));
        if (s.result) return s.result;
        Sleep(50);
    }
    return nullptr;
}
std::wstring quote(const std::wstring& s) { return L"\"" + s + L"\""; }
bool launch(const std::wstring& exe, const std::wstring& args, PROCESS_INFORMATION& p) {
    STARTUPINFOW si{}; si.cb = sizeof(si);
    std::wstring cmd = quote(exe) + L" " + args;
    std::vector<wchar_t> mutable_cmd(cmd.begin(), cmd.end()); mutable_cmd.push_back(0);
    return CreateProcessW(exe.c_str(), mutable_cmd.data(), nullptr, nullptr, FALSE,
        CREATE_UNICODE_ENVIRONMENT, nullptr, fs::path(exe).parent_path().c_str(), &si, &p) != FALSE;
}
uint64_t filetime_value(const FILETIME& value) {
    ULARGE_INTEGER result{};
    result.LowPart = value.dwLowDateTime;
    result.HighPart = value.dwHighDateTime;
    return result.QuadPart;
}
bool process_cpu_100ns(HANDLE process, uint64_t& total) {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return false;
    total = filetime_value(kernel) + filetime_value(user);
    return true;
}
bool process_memory(HANDLE process, SIZE_T& private_bytes, SIZE_T& working_set) {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (!GetProcessMemoryInfo(process,
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters))) return false;
    private_bytes = counters.PrivateUsage;
    working_set = counters.WorkingSetSize;
    return true;
}
struct PowerSnapshot { BYTE ac = 255; BYTE saver = 255; BYTE battery = 255; };
PowerSnapshot power_snapshot() {
    SYSTEM_POWER_STATUS status{};
    PowerSnapshot result{};
    if (GetSystemPowerStatus(&status)) {
        result.ac = status.ACLineStatus;
        result.saver = status.SystemStatusFlag;
        result.battery = status.BatteryLifePercent;
    }
    return result;
}
bool click(HWND parent, int id, DWORD timeout_ms = 30000) {
    HWND b = GetDlgItem(parent, id);
    if (!b || !IsWindowEnabled(b)) return false;
    DWORD_PTR ignored = 0;
    return SendMessageTimeoutW(b, BM_CLICK, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK,
        timeout_ms, &ignored) != 0;
}
bool wait_caption(HWND parent, int id, const wchar_t* expected, DWORD ms) {
    const ULONGLONG end = GetTickCount64() + ms;
    while (GetTickCount64() < end) {
        HWND control = GetDlgItem(parent, id);
        if (!IsWindow(parent) || !control) return false;
        wchar_t text[128]{};
        DWORD_PTR copied = 0;
        if (SendMessageTimeoutW(control, WM_GETTEXT, _countof(text),
                reinterpret_cast<LPARAM>(text), SMTO_ABORTIFHUNG | SMTO_BLOCK,
                1000, &copied) && wcscmp(text, expected) == 0) return true;
        Sleep(50);
    }
    return false;
}
bool wait_enabled(HWND parent, int id, bool enabled, DWORD ms) {
    const ULONGLONG end = GetTickCount64() + ms;
    while (GetTickCount64() < end) {
        HWND b = GetDlgItem(parent, id);
        if (!IsWindow(parent) || !b) return false;
        if ((IsWindowEnabled(b) != FALSE) == enabled) return true;
        Sleep(50);
    }
    return false;
}
struct Monitor { RECT rc; };
BOOL CALLBACK monitor_enum(HMONITOR, HDC, LPRECT rc, LPARAM p) {
    reinterpret_cast<std::vector<Monitor>*>(p)->push_back({*rc}); return TRUE;
}
HRGN make_secondary_display_region(int vx, int vy, int primary_width, int primary_height) {
    std::vector<Monitor> monitors;
    EnumDisplayMonitors(nullptr, nullptr, monitor_enum,
        reinterpret_cast<LPARAM>(&monitors));
    HRGN combined = CreateRectRgn(0, 0, 0, 0);
    if (!combined) return nullptr;
    for (const auto& monitor : monitors) {
        const bool primary = monitor.rc.left == 0 && monitor.rc.top == 0 &&
            monitor.rc.right == primary_width && monitor.rc.bottom == primary_height;
        if (primary) continue;
        HRGN display = CreateRectRgn(monitor.rc.left - vx, monitor.rc.top - vy,
            monitor.rc.right - vx, monitor.rc.bottom - vy);
        if (!display || CombineRgn(combined, combined, display, RGN_OR) == ERROR) {
            if (display) DeleteObject(display);
            DeleteObject(combined);
            return nullptr;
        }
        DeleteObject(display);
    }
    return combined;
}
bool cursor_covers_sample(int x, int y) {
    CURSORINFO cursor{};
    cursor.cbSize = sizeof(cursor);
    if (!GetCursorInfo(&cursor) || !(cursor.flags & CURSOR_SHOWING)) return false;
    int width = 48, height = 48, hot_x = 0, hot_y = 0;
    ICONINFO icon{};
    if (GetIconInfo(cursor.hCursor, &icon)) {
        hot_x = static_cast<int>(icon.xHotspot);
        hot_y = static_cast<int>(icon.yHotspot);
        BITMAP bitmap{};
        if (icon.hbmColor && GetObjectW(icon.hbmColor, sizeof(bitmap), &bitmap) == sizeof(bitmap)) {
            width = bitmap.bmWidth;
            height = bitmap.bmHeight;
        } else if (icon.hbmMask && GetObjectW(icon.hbmMask, sizeof(bitmap), &bitmap) == sizeof(bitmap)) {
            width = bitmap.bmWidth;
            height = (std::max)(1, static_cast<int>(bitmap.bmHeight / 2));
        }
        if (icon.hbmColor) DeleteObject(icon.hbmColor);
        if (icon.hbmMask) DeleteObject(icon.hbmMask);
    }
    const int left = cursor.ptScreenPos.x - hot_x - 2;
    const int top = cursor.ptScreenPos.y - hot_y - 2;
    return x >= left && x < left + width + 4 && y >= top && y < top + height + 4;
}

struct CoverageResult {
    bool ok = true;
    unsigned failure_code = 0;
    unsigned checked = 0;
    unsigned skipped_cursor = 0;
    bool has_mismatch = false;
    int mismatch_x = 0;
    int mismatch_y = 0;
    COLORREF expected = 0;
    COLORREF actual = 0;
    DWORD mismatch_window_pid = 0;
    std::wstring mismatch_window_class;
    bool z_order_recovery_attempted = false;
    bool z_order_recovery_succeeded = false;
};

bool check_pixel_color(HDC dc, int x, int y, COLORREF expected, CoverageResult& result) {
    if (cursor_covers_sample(x, y)) {
        ++result.skipped_cursor;
        return true;
    }
    const COLORREF actual = GetPixel(dc, x, y);
    ++result.checked;
    if (actual == CLR_INVALID || actual != expected) {
        result.ok = false;
        if (!result.has_mismatch) {
            result.has_mismatch = true;
            result.mismatch_x = x;
            result.mismatch_y = y;
            result.expected = expected;
            result.actual = actual;
            HWND hit = WindowFromPoint(POINT{x, y});
            if (hit) {
                HWND root = GetAncestor(hit, GA_ROOT);
                if (root) hit = root;
                GetWindowThreadProcessId(hit, &result.mismatch_window_pid);
                wchar_t class_name[128]{};
                const int class_length = GetClassNameW(hit, class_name, static_cast<int>(std::size(class_name)));
                if (class_length > 0) result.mismatch_window_class.assign(class_name, class_length);
            }
        }
    }
    return actual != CLR_INVALID && actual == expected;
}
void report_coverage(const wchar_t* stage, const CoverageResult& result) {
    if (result.has_mismatch) {
        std::wcerr << stage << L" coverage mismatch at (" << result.mismatch_x << L"," <<
            result.mismatch_y << L"): expected #" << std::hex << result.expected <<
            L" got #" << result.actual << std::dec << L"; checked=" << result.checked <<
            L" cursor_samples_skipped=" << result.skipped_cursor << L" hit_pid=" << result.mismatch_window_pid
            << L" hit_class=" << result.mismatch_window_class;
    }
    if (!result.ok) std::wcerr << stage << L" coverage_failure_code=" << result.failure_code;
    if (result.z_order_recovery_attempted)
        std::wcerr << stage << L" workload_z_order_recovery="
            << (result.z_order_recovery_succeeded ? L"succeeded" : L"failed");
    if (!result.ok || result.z_order_recovery_attempted) std::wcerr << L"\n";
}
bool verify_cover(CoverageResult& result) {
    const int pw = GetSystemMetrics(SM_CXSCREEN), ph = GetSystemMetrics(SM_CYSCREEN);
    HDC dc = GetDC(nullptr); if (!dc) { result.ok = false; result.failure_code = 5; return false; }
    std::vector<Monitor> monitors;
    EnumDisplayMonitors(nullptr, nullptr, monitor_enum,
        reinterpret_cast<LPARAM>(&monitors));
    size_t secondary_count = 0;
    for (const auto& monitor : monitors) {
        const bool primary = monitor.rc.left == 0 && monitor.rc.top == 0 &&
            monitor.rc.right == pw && monitor.rc.bottom == ph;
        if (primary) continue;
        ++secondary_count;
        const int width = monitor.rc.right - monitor.rc.left;
        const int height = monitor.rc.bottom - monitor.rc.top;
        for (int r = 0; r < 5; ++r) for (int c = 0; c < 5; ++c) {
            const int x = monitor.rc.left + (c == 0 ? 2 : (c == 4 ? width - 3 : c * width / 4));
            const int y = monitor.rc.top + (r == 0 ? 2 : (r == 4 ? height - 3 : r * height / 4));
            check_pixel_color(dc, x, y, kCoverColor, result);
        }
    }
    ReleaseDC(nullptr, dc);
    if (secondary_count > 0 && result.checked < secondary_count * 16) {
        result.ok = false;
        result.failure_code = 6;
    }
    return result.ok;
}
bool cover_window_is_at_point(HWND cover, int x, int y) {
    const HWND hit = WindowFromPoint(POINT{x, y});
    return hit == cover || (hit && GetAncestor(hit, GA_ROOT) == cover);
}

bool verify_workload_and_cover(HWND workload, HWND cover, CoverageResult& result,
                               bool motion_workload, bool avsync_workload,
                               bool reassert_topmost, bool flush_after_raise) {
    RECT wr{};
    if (!GetWindowRect(workload, &wr)) { result.ok = false; result.failure_code = 1; return false; }
    const int pw = GetSystemMetrics(SM_CXSCREEN), ph = GetSystemMetrics(SM_CYSCREEN);
    if (wr.left != 0 || wr.top != 0 || wr.right != pw || wr.bottom != ph) {
        result.ok = false; result.failure_code = 2;
        return false;
    }
    // Reassert the non-activating topmost position during the guard loop so
    // foreground browser and shell windows cannot cover the synthetic image.
    const bool topmost_style =
        (GetWindowLongPtrW(workload, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    const UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW;
    bool raised = !reassert_topmost ||
        SetWindowPos(workload, HWND_TOPMOST, 0, 0, 0, 0, flags) != FALSE;
    if (raised && flush_after_raise) raised = SUCCEEDED(DwmFlush());
    if (!topmost_style || !raised) {
        result.ok = false; result.failure_code = 3;
        return false;
    }
    std::vector<Monitor> monitors; EnumDisplayMonitors(nullptr, nullptr, monitor_enum,
        reinterpret_cast<LPARAM>(&monitors));
    const COLORREF primary_color = motion_workload || avsync_workload
        ? kMotionWorkloadColor : kWorkloadColor;
    const auto sample = [&](CoverageResult& sampled) {
        HDC dc = GetDC(nullptr); if (!dc) { sampled.ok = false; sampled.failure_code = 5; return false; }
        if (monitors.empty()) { sampled.ok = false; sampled.failure_code = 4; }
        for (const auto& monitor : monitors) {
            const bool primary = monitor.rc.left == 0 && monitor.rc.top == 0 &&
                monitor.rc.right == pw && monitor.rc.bottom == ph;
            for (int r = 0; r < 5; ++r) for (int c = 0; c < 5; ++c) {
                const int x = monitor.rc.left + (c == 0 ? 2 : c == 4 ? (monitor.rc.right-monitor.rc.left-3)
                    : c * (monitor.rc.right-monitor.rc.left) / 4);
                const int y = monitor.rc.top + (r == 0 ? 2 : r == 4 ? (monitor.rc.bottom-monitor.rc.top-3)
                    : r * (monitor.rc.bottom-monitor.rc.top) / 4);
                // AV marker flashes are confined to a small top-left region.
                // Moving content is confined vertically to the center band.
                // Skip only those known dynamic regions; stable primary pixels
                // and secondary privacy covers remain checked.
                if (primary && avsync_workload && x >= 16 && x < 112 && y >= 16 && y < 112)
                    continue;
                if (primary && (motion_workload || avsync_workload) &&
                    y >= ph / 2 - 160 && y <= ph / 2 + 160)
                    continue;
                check_pixel_color(dc, x, y, primary ? primary_color : kCoverColor, sampled);
            }
        }
        ReleaseDC(nullptr, dc);
        if (sampled.checked < monitors.size() * 16) { sampled.ok = false; sampled.failure_code = 6; }
        return sampled.ok;
    };
    sample(result);
    // A foreground window can cover a pixel even while the workload is in the
    // topmost band. On a mismatch in the expected stable primary image, make
    // one bounded non-activating repair and wait for DWM before sampling again.
    // Persistent non-synthetic pixels still fail closed.
    if (!result.ok && result.has_mismatch && result.expected == primary_color) {
        result.z_order_recovery_attempted = true;
        const UINT zorder_flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW;
        const bool workload_raised =
            SetWindowPos(workload, HWND_TOPMOST, 0, 0, 0, 0, zorder_flags) != FALSE;
        if (workload_raised && SUCCEEDED(DwmFlush())) {
            CoverageResult retried;
            retried.z_order_recovery_attempted = true;
            sample(retried);
            retried.z_order_recovery_succeeded = retried.ok;
            result = retried;
        } else {
            result.z_order_recovery_succeeded = false;
        }
    }
    // The recorder window is created while both the synthetic workload and
    // privacy cover are topmost. Windows can temporarily put the cover above
    // the workload in that shared z-order band. Recover only when the first
    // mismatch is exactly our own cover color and hit-testing confirms that
    // the cover owns that pixel. Raise the verified full-screen workload over
    // the cover; the cover remains topmost and still protects other displays.
    if (!result.ok && result.has_mismatch && result.expected == primary_color &&
        result.actual == kCoverColor && cover_window_is_at_point(cover, result.mismatch_x, result.mismatch_y)) {
        result.z_order_recovery_attempted = true;
        const UINT zorder_flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW;
        const bool cover_lowered = SetWindowPos(cover, workload, 0, 0, 0, 0, zorder_flags) != FALSE;
        const bool workload_raised = SetWindowPos(workload, HWND_TOPMOST, 0, 0, 0, 0, zorder_flags) != FALSE;
        if (cover_lowered && workload_raised && SUCCEEDED(DwmFlush())) {
            CoverageResult retried;
            retried.z_order_recovery_attempted = true;
            sample(retried);
            retried.z_order_recovery_succeeded = retried.ok;
            result = retried;
        }
    }
    return result.ok;
}

bool verify_workload_and_cover_tracked(HWND workload, HWND cover, CoverageResult& result,
                                      bool& recovery_attempted, bool& recovery_succeeded,
                                      bool motion_workload, bool avsync_workload,
                                      bool reassert_topmost = false,
                                      bool flush_after_raise = false) {
    const bool verified = verify_workload_and_cover(
        workload, cover, result, motion_workload, avsync_workload,
        reassert_topmost, flush_after_raise);
    if (result.z_order_recovery_attempted) {
        if (!recovery_attempted) recovery_succeeded = result.z_order_recovery_succeeded;
        else recovery_succeeded = recovery_succeeded && result.z_order_recovery_succeeded;
        recovery_attempted = true;
    }
    return verified;
}
void touch(const fs::path& p) { std::ofstream f(p, std::ios::binary | std::ios::trunc); f << "go"; }
void best_effort_stop(HWND app) {
    if (app && IsWindow(app) && IsWindowEnabled(GetDlgItem(app, kStopId))) {
        const bool clicked = click(app, kStopId, 5000);
        const bool idle = wait_enabled(app, kStartId, true, 45000);
        if (!clicked || !idle)
            std::wcerr << L"runner_cleanup_stop_complete=0 click_sent=" << clicked
                       << L" controller_idle=" << idle << L"\n";
    }
}

std::string field_value(const std::string& line, const char* key) {
    const std::string prefix = std::string(key) + "=";
    const size_t start = line.find(prefix);
    if (start == std::string::npos) return {};
    const size_t value_start = start + prefix.size();
    size_t end = line.find_first_of(" ,}", value_start);
    return line.substr(value_start, end == std::string::npos ? end : end - value_start);
}

std::string json_number_value(const std::string& line, const char* key) {
    const std::string token = std::string("\"") + key + "\":";
    const size_t start = line.find(token);
    if (start == std::string::npos) return {};
    const size_t value_start = start + token.size();
    const size_t end = line.find_first_not_of("0123456789", value_start);
    return line.substr(value_start, end == std::string::npos ? end : end - value_start);
}

bool validate_workload_events(const fs::path& path, std::string& reason,
                              bool require_continuous_motion) {
    std::ifstream input(path, std::ios::binary);
    if (!input) { reason = "event_log_unreadable"; return false; }
    std::string line, workload_summary, audio_summary;
    std::set<unsigned> visual_marker_ids, audio_marker_ids;
    while (std::getline(input, line)) {
        if (line.find("event=workload_summary ") != std::string::npos) workload_summary = line;
        if (line.find("event=avsync_summary ") != std::string::npos) audio_summary = line;
        try {
            if (line.find("event=avsync_visual_marker ") != std::string::npos)
                visual_marker_ids.insert(static_cast<unsigned>(std::stoul(field_value(line, "marker_id"))));
            if (line.find("event=avsync_audio_marker ") != std::string::npos)
                audio_marker_ids.insert(static_cast<unsigned>(std::stoul(field_value(line, "marker_id"))));
        } catch (...) { reason = "invalid_marker_identity"; return false; }
    }
    if (workload_summary.empty()) { reason = "workload_summary_missing"; return false; }
    const std::string expected_updates = require_continuous_motion ? "840" : "420";
    const std::string expected_fps = require_continuous_motion ? "60" : "30";
    if (field_value(workload_summary, "requested_updates") != expected_updates ||
        field_value(workload_summary, "generated_updates") != expected_updates ||
        field_value(workload_summary, "missed_updates") != "0" ||
        field_value(workload_summary, "workload_fps") != expected_fps ||
        field_value(workload_summary, "continuous_motion") != (require_continuous_motion ? "1" : "0")) {
        reason = "workload_update_accounting_failed"; return false;
    }
    try {
        const double elapsed = std::stod(field_value(workload_summary, "elapsed_seconds"));
        if (elapsed < 13.5 || elapsed > 14.5) {
            reason = "workload_duration_out_of_bounds"; return false;
        }
    } catch (...) { reason = "workload_duration_missing"; return false; }
    const std::set<unsigned> expected_ids{1, 2, 3, 4, 5, 6, 7};
    if (audio_summary.empty() || field_value(audio_summary, "tones_queued") != "7" ||
        field_value(audio_summary, "expected_markers") != "7" ||
        field_value(audio_summary, "missed_markers") != "0" ||
        field_value(audio_summary, "renderer_status") != "success" ||
        visual_marker_ids != expected_ids || audio_marker_ids != expected_ids) {
        reason = "avsync_event_accounting_failed"; return false;
    }
    reason = "complete";
    return true;
}

bool validate_performance_workload(const fs::path& path, unsigned duration_seconds,
                                   std::string& reason) {
    std::ifstream input(path, std::ios::binary);
    if (!input) { reason = "event_log_unreadable"; return false; }
    std::string line, summary, audio_summary;
    while (std::getline(input, line)) {
        if (line.find("event=workload_summary ") != std::string::npos) summary = line;
        if (line.find("event=benchmark_audio_summary ") != std::string::npos) audio_summary = line;
    }
    if (summary.empty()) { reason = "workload_summary_missing"; return false; }
    if (audio_summary.empty()) { reason = "continuous_pcm_accounting_failed"; return false; }
    try {
        const auto requested = std::stoull(field_value(summary, "requested_updates"));
        const auto generated = std::stoull(field_value(summary, "generated_updates"));
        const auto missed = std::stoull(field_value(summary, "missed_updates"));
        const auto fps = std::stoul(field_value(summary, "workload_fps"));
        const auto elapsed = std::stod(field_value(summary, "elapsed_seconds"));
        if (field_value(summary, "scenario") != "motion" || fps != 60 ||
            field_value(summary, "continuous_pcm") != "1" || missed != 0 ||
            requested != generated + missed || requested != duration_seconds * 60ULL ||
            generated != requested ||
            elapsed < static_cast<double>(duration_seconds) - 2.0 ||
            elapsed > static_cast<double>(duration_seconds) + 2.0) {
            reason = "motion_workload_accounting_failed"; return false;
        }
        const auto rendered = std::stoull(field_value(audio_summary, "rendered_frames"));
        if (field_value(audio_summary, "mode") != "continuous_low_level_pcm" || rendered == 0) {
            reason = "continuous_pcm_accounting_failed"; return false;
        }
    } catch (...) { reason = "workload_summary_invalid"; return false; }
    reason = "complete";
    return true;
}

bool validate_encoder_performance_workload(const fs::path& path, unsigned duration_seconds,
                                          std::string& reason) {
    std::ifstream input(path, std::ios::binary);
    if (!input) { reason = "event_log_unreadable"; return false; }
    std::string line, workload_summary, audio_summary;
    std::set<unsigned> visual_ids, audio_ids;
    while (std::getline(input, line)) {
        if (line.find("event=workload_summary ") != std::string::npos) workload_summary = line;
        if (line.find("event=avsync_summary ") != std::string::npos) audio_summary = line;
        try {
            if (line.find("event=avsync_visual_marker ") != std::string::npos)
                visual_ids.insert(static_cast<unsigned>(std::stoul(field_value(line, "marker_id"))));
            if (line.find("event=avsync_audio_marker ") != std::string::npos)
                audio_ids.insert(static_cast<unsigned>(std::stoul(field_value(line, "marker_id"))));
        } catch (...) { reason = "invalid_marker_identity"; return false; }
    }
    if (workload_summary.empty() || audio_summary.empty()) {
        reason = "marker_workload_summary_missing"; return false;
    }
    try {
        const auto requested = std::stoull(field_value(workload_summary, "requested_updates"));
        const auto generated = std::stoull(field_value(workload_summary, "generated_updates"));
        const auto missed = std::stoull(field_value(workload_summary, "missed_updates"));
        const auto fps = std::stoul(field_value(workload_summary, "workload_fps"));
        const auto elapsed = std::stod(field_value(workload_summary, "elapsed_seconds"));
        const auto queued = std::stoul(field_value(audio_summary, "tones_queued"));
        const auto expected = std::stoul(field_value(audio_summary, "expected_markers"));
        if (field_value(workload_summary, "scenario") != "av-sync" || fps != 60 ||
            field_value(workload_summary, "continuous_motion") != "1" ||
            missed != 0 || requested != duration_seconds * 60ULL || generated != requested ||
            elapsed < static_cast<double>(duration_seconds) - 2.0 ||
            elapsed > static_cast<double>(duration_seconds) + 2.0 ||
            field_value(audio_summary, "missed_markers") != "0" ||
            field_value(audio_summary, "renderer_status") != "success" ||
            expected == 0 || queued != expected || visual_ids.size() != expected ||
            audio_ids.size() != expected || visual_ids != audio_ids) {
            reason = "marker_motion_workload_accounting_failed"; return false;
        }
        for (unsigned id = 1; id <= expected; ++id) {
            if (!visual_ids.contains(id)) { reason = "marker_sequence_incomplete"; return false; }
        }
    } catch (...) { reason = "marker_workload_summary_invalid"; return false; }
    reason = "complete";
    return true;
}

std::wstring environment_value(const wchar_t* name) {
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0) return {};
    std::wstring value(required, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), required);
    if (written == 0 || written >= required) return {};
    value.resize(written);
    return value;
}

bool validate_recording_artifacts(const fs::path& root, bool expect_adaptive,
                                  bool require_audio_trace,
                                  bool& recording_mode_verified, bool& trace_required,
                                  bool& trace_complete, std::string& reason) {
    recording_mode_verified = false;
    trace_required = require_audio_trace;
    trace_complete = false;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec) || ec) continue;
        const auto path = it->path();
        if (path.extension() == L".txt" && path.filename().wstring().find(L".diagnostics") != std::wstring::npos) {
            std::ifstream input(path, std::ios::binary);
            std::string line;
            while (std::getline(input, line)) {
                const auto expected_mode = expect_adaptive
                    ? "event=recording_mode cadence=adaptive_experimental"
                    : "event=recording_mode cadence=fixed_fps";
                if (line.find(expected_mode) != std::string::npos) {
                    recording_mode_verified = true;
                    break;
                }
            }
        } else if (path.extension() == L".jsonl" &&
                   path.filename().wstring().find(L".audio-path-trace") != std::wstring::npos) {
            std::ifstream input(path, std::ios::binary);
            std::string summary;
            if (std::getline(input, summary) &&
                summary.find("\"type\":\"summary\"") != std::string::npos &&
                summary.find("\"complete\":true") != std::string::npos &&
                summary.find("\"dropped_records\":0") != std::string::npos) {
                const auto expected = json_number_value(summary, "expected_records");
                const auto exported = json_number_value(summary, "exported_records");
                trace_complete = !expected.empty() && expected == exported;
            }
        }
    }
    if (ec) { reason = "artifact_scan_failed"; return false; }
    if (!recording_mode_verified) {
        reason = expect_adaptive ? "adaptive_mode_not_verified" : "fixed_fps_mode_not_verified";
        return false;
    }
    if (!require_audio_trace) {
        reason = "audio_trace_not_required_for_performance_run";
        return true;
    }
    if (!trace_complete) { reason = "audio_trace_incomplete_or_missing"; return false; }
    reason = "complete";
    return true;
}
int wmain(int argc, wchar_t** argv) {
    if (argc < 5 || argc > 12) {
        std::wcerr << L"usage: runner.exe <ScreenRecorder.exe|ScreenRecorderPerfTest.exe|ScreenRecorderEncoderPerfTest.exe> <benchmark_workload.exe> <empty-output-dir> <loopback|both|both-muted> [pause] [--expect-fixed-fps] [--force-cover-zorder-race] [--performance-cfr|--performance-adaptive|--performance-cfr-markers --duration-seconds N] [--low-latency-on|--low-latency-off]\n";
        return 2;
    }
    const bool loopback_only = _wcsicmp(argv[4], L"loopback") == 0;
    const bool both_sources = _wcsicmp(argv[4], L"both") == 0 ||
        _wcsicmp(argv[4], L"both-muted") == 0;
    const bool mute_microphone = loopback_only || _wcsicmp(argv[4], L"both-muted") == 0;
    bool exercise_pause = false;
    bool force_cover_zorder_race = false;
    bool continuous_motion_workload = false;
    bool expect_adaptive = true;
    bool performance_mode = false;
    bool performance_mode_selected = false;
    bool encoder_cfr_markers = false;
    std::wstring encoder_low_latency;
    bool require_battery = false;
    unsigned performance_duration_seconds = 60;
    for (int i = 5; i < argc; ++i) {
        if (_wcsicmp(argv[i], L"pause") == 0) exercise_pause = true;
        else if (_wcsicmp(argv[i], L"--force-cover-zorder-race") == 0)
            force_cover_zorder_race = true;
        else if (_wcsicmp(argv[i], L"--expect-fixed-fps") == 0)
            expect_adaptive = false;
        else if (_wcsicmp(argv[i], L"--continuous-motion") == 0)
            continuous_motion_workload = true;
        else if (_wcsicmp(argv[i], L"--performance-cfr") == 0) {
            if (performance_mode_selected) return 2;
            performance_mode = true; performance_mode_selected = true; expect_adaptive = false;
        } else if (_wcsicmp(argv[i], L"--performance-adaptive") == 0) {
            if (performance_mode_selected) return 2;
            performance_mode = true; performance_mode_selected = true; expect_adaptive = true;
        } else if (_wcsicmp(argv[i], L"--performance-cfr-markers") == 0) {
            if (performance_mode_selected) return 2;
            performance_mode = true; performance_mode_selected = true;
            expect_adaptive = false; encoder_cfr_markers = true;
        } else if (_wcsicmp(argv[i], L"--low-latency-on") == 0) {
            if (!encoder_low_latency.empty()) return 2;
            encoder_low_latency = L"baseline";
        } else if (_wcsicmp(argv[i], L"--low-latency-off") == 0) {
            if (!encoder_low_latency.empty()) return 2;
            encoder_low_latency = L"low_latency_off";
        } else if (_wcsicmp(argv[i], L"--require-battery") == 0) {
            if (require_battery) return 2;
            require_battery = true;
        } else if (_wcsicmp(argv[i], L"--duration-seconds") == 0 && i + 1 < argc) {
            const long parsed = std::wcstol(argv[++i], nullptr, 10);
            if (parsed < 30 || parsed > 600) return 2;
            performance_duration_seconds = static_cast<unsigned>(parsed);
        }
        else return 2;
    }
    if (require_battery && !performance_mode) return 2;
    if (performance_mode && (exercise_pause || force_cover_zorder_race || continuous_motion_workload)) return 2;
    if ((!encoder_low_latency.empty()) != encoder_cfr_markers) return 2;
    if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) &&
        GetAwarenessFromDpiAwarenessContext(GetThreadDpiAwarenessContext()) !=
            DPI_AWARENESS_PER_MONITOR_AWARE) {
        std::wcerr << L"runner_preflight_rejected=dpi_awareness_unavailable\n";
        return 12;
    }
    const PowerSnapshot performance_power_start = power_snapshot();
    const std::wstring app_name = fs::path(argv[1]).filename().wstring();
    if (performance_mode && encoder_cfr_markers &&
        app_name.find(L"ScreenRecorderEncoderPerfTest") == std::wstring::npos) return 2;
    if (performance_mode && !encoder_cfr_markers &&
        app_name.find(L"ScreenRecorderPerfTest") == std::wstring::npos) return 2;
    const bool power_source_valid = require_battery
        ? performance_power_start.ac == 0 && performance_power_start.battery != 255 &&
            performance_power_start.battery >= 30
        : performance_power_start.ac == 1;
    if (performance_mode && (!power_source_valid || performance_power_start.saver != 0)) {
        std::wcerr << (require_battery
            ? L"performance_preflight_rejected=requires_battery_at_least_30_percent_and_windows_energy_saver_off\n"
            : L"performance_preflight_rejected=requires_ac_and_windows_energy_saver_off\n");
        return 11;
    }
    if (!loopback_only && !both_sources) return 2;
    const fs::path app = fs::absolute(argv[1]), workload_exe = fs::absolute(argv[2]);
    const fs::path out = fs::absolute(argv[3]);
    std::error_code ec;
    if (!fs::exists(app) || !fs::exists(workload_exe)) return 2;
    fs::create_directories(out, ec);
    if (ec || !fs::is_empty(out, ec) || ec) return 2;
    fs::path media_out = out;
    fs::path perf_settings;
    if (performance_mode) {
        media_out = out / L"media";
        perf_settings = out / L"performance-settings.ini";
        fs::create_directories(media_out, ec);
        if (ec || !WritePrivateProfileStringW(L"Video", L"fps", L"60", perf_settings.c_str()) ||
            !WritePrivateProfileStringW(L"Video", L"resolution_height", L"720", perf_settings.c_str()) ||
            !WritePrivateProfileStringW(L"Video", L"bitrate_bps", L"5000000", perf_settings.c_str()) ||
            !WritePrivateProfileStringW(L"Video", L"adaptive_recording",
                expect_adaptive ? L"1" : L"0", perf_settings.c_str()) ||
            !WritePrivateProfileStringW(L"Storage", L"output_dir", media_out.c_str(), perf_settings.c_str()) ||
            !WritePrivateProfileStringW(L"Camera", L"overlay_enabled", L"0", perf_settings.c_str())) {
            return 2;
        }
    }
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    WNDCLASSW wc{}; wc.lpfnWndProc = cover_proc; wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kCoverClass;
    if (!RegisterClassW(&wc)) return 3;
    HWND cover = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kCoverClass, L"Synthetic-only audio diagnostic cover", WS_POPUP,
        vx, vy, vw, vh, nullptr, nullptr, wc.hInstance, nullptr);
    if (!cover) return 4;
    // Keep the privacy cover off the primary display. The synthetic workload
    // must be the only window supplying primary-capture pixels; covering the
    // workload created a recurring topmost z-order race at edge sample points.
    HRGN secondary_region = make_secondary_display_region(
        vx, vy, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
    if (!secondary_region || !SetWindowRgn(cover, secondary_region, FALSE)) {
        if (secondary_region) DeleteObject(secondary_region);
        DestroyWindow(cover);
        UnregisterClassW(kCoverClass, wc.hInstance);
        return 4;
    }
    SetWindowPos(cover, HWND_TOPMOST, vx, vy, vw, vh, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    ShowWindow(cover, SW_SHOWNOACTIVATE); UpdateWindow(cover); Sleep(200);
    CoverageResult initial_cover;
    if (!verify_cover(initial_cover)) {
        report_coverage(L"initial cover", initial_cover);
        DestroyWindow(cover); return 5;
    }

    const fs::path ready = out / L"workload.ready", start = out / L"workload.start";
    const fs::path stop = out / L"workload.stop", done = out / L"workload.done";
    const fs::path events = out / L"workload-events.jsonl";
    bool coverage_z_order_recovery_attempted = false;
    bool coverage_z_order_recovery_succeeded = false;
    std::wstring workload_args = encoder_cfr_markers
        ? L"--scenario av-sync --fps 60 --duration " + std::to_wstring(performance_duration_seconds) + L" --continuous-motion"
        : performance_mode
        ? L"--scenario motion --fps 60 --duration " + std::to_wstring(performance_duration_seconds)
        : continuous_motion_workload
            ? L"--scenario av-sync --fps 60 --duration 14 --continuous-motion"
            : L"--scenario av-sync --fps 30 --duration 14";
    workload_args += L" --ready-file " + quote(ready.wstring()) +
        L" --start-file " + quote(start.wstring()) +
        L" --stop-file " + quote(stop.wstring()) + L" --events-file " + quote(events.wstring());
    if (performance_mode && !encoder_cfr_markers)
        workload_args += L" --continuous-pcm --done-file " + quote(done.wstring());
    PROCESS_INFORMATION wp{};
    if (!launch(workload_exe.wstring(), workload_args, wp)) { DestroyWindow(cover); return 6; }
    HWND workload = wait_window(wp.dwProcessId, kWorkloadClass, 15000);
    const ULONGLONG ready_deadline = GetTickCount64() + 20000;
    while (!fs::exists(ready) && GetTickCount64() < ready_deadline) Sleep(25);
    bool cover_zorder_race_injected = false;
    if (force_cover_zorder_race) {
        cover_zorder_race_injected = SetWindowPos(cover, HWND_TOPMOST, vx, vy, vw, vh,
            SWP_SHOWWINDOW | SWP_NOACTIVATE) != FALSE && SUCCEEDED(DwmFlush());
        if (!cover_zorder_race_injected) {
            touch(stop); WaitForSingleObject(wp.hProcess, 5000);
            CloseHandle(wp.hThread); CloseHandle(wp.hProcess); DestroyWindow(cover);
            return 7;
        }
    }
    const bool avsync_workload = !performance_mode || encoder_cfr_markers;
    CoverageResult initial_workload_cover;
    if (!workload || !fs::exists(ready) || !verify_workload_and_cover_tracked(
            workload, cover, initial_workload_cover, coverage_z_order_recovery_attempted,
            coverage_z_order_recovery_succeeded, performance_mode, avsync_workload, true, true)) {
        report_coverage(L"workload preflight", initial_workload_cover);
        touch(stop); WaitForSingleObject(wp.hProcess, 5000);
        CloseHandle(wp.hThread); CloseHandle(wp.hProcess); DestroyWindow(cover); return 7;
    }

    if (performance_mode) {
        SetEnvironmentVariableW(L"SR_LOCAL_SETTINGS_FILE", perf_settings.c_str());
        SetEnvironmentVariableW(L"SR_LOCAL_PERF_LOOPBACK_ONLY", L"1");
    }
    const fs::path codec_trace_path = out / L"encoder-codecapi.log";
    const std::wstring previous_codec_experiment = environment_value(L"SR_CODEC_EXPERIMENT");
    const std::wstring previous_codec_trace_path = environment_value(L"SR_LOCAL_CODEC_TRACE_PATH");
    if (encoder_cfr_markers) {
        SetEnvironmentVariableW(L"SR_CODEC_EXPERIMENT", encoder_low_latency.c_str());
        SetEnvironmentVariableW(L"SR_LOCAL_CODEC_TRACE_PATH", codec_trace_path.c_str());
    }
    const bool enable_audio_trace = expect_adaptive && !performance_mode;
    SetEnvironmentVariableW(L"SR_AUDIO_PATH_TRACE", enable_audio_trace ? L"1" : L"0");
    SetEnvironmentVariableW(L"SR_AUDIO_PATH_TRACE_LOOPBACK_ONLY", loopback_only ? L"1" : L"0");
    PROCESS_INFORMATION ap{};
    if (!launch(app.wstring(), L"", ap)) {
        if (encoder_cfr_markers) {
            SetEnvironmentVariableW(L"SR_CODEC_EXPERIMENT", previous_codec_experiment.empty() ? nullptr : previous_codec_experiment.c_str());
            SetEnvironmentVariableW(L"SR_LOCAL_CODEC_TRACE_PATH", previous_codec_trace_path.empty() ? nullptr : previous_codec_trace_path.c_str());
        }
        if (performance_mode) {
            SetEnvironmentVariableW(L"SR_LOCAL_SETTINGS_FILE", nullptr);
            SetEnvironmentVariableW(L"SR_LOCAL_PERF_LOOPBACK_ONLY", nullptr);
        }
        touch(stop); WaitForSingleObject(wp.hProcess, 5000);
        CloseHandle(wp.hThread); CloseHandle(wp.hProcess); DestroyWindow(cover); return 8;
    }
    if (performance_mode) {
        SetEnvironmentVariableW(L"SR_LOCAL_SETTINGS_FILE", nullptr);
        SetEnvironmentVariableW(L"SR_LOCAL_PERF_LOOPBACK_ONLY", nullptr);
    }
    if (encoder_cfr_markers) {
        SetEnvironmentVariableW(L"SR_CODEC_EXPERIMENT", previous_codec_experiment.empty() ? nullptr : previous_codec_experiment.c_str());
        SetEnvironmentVariableW(L"SR_LOCAL_CODEC_TRACE_PATH", previous_codec_trace_path.empty() ? nullptr : previous_codec_trace_path.c_str());
    }
    HWND recorder = wait_window(ap.dwProcessId, kRecorderClass, 20000);
    CoverageResult before_start_cover;
    const bool controls_ready = recorder &&
        verify_workload_and_cover_tracked(workload, cover, before_start_cover,
            coverage_z_order_recovery_attempted, coverage_z_order_recovery_succeeded,
            performance_mode, avsync_workload, true, true) &&
        wait_enabled(recorder, kStartId, true, 10000);
    if (!controls_ready) {
        report_coverage(L"before recording start", before_start_cover);
        best_effort_stop(recorder); touch(stop); WaitForSingleObject(wp.hProcess, 5000);
        if (recorder) PostMessageW(recorder, WM_CLOSE, 0, 0);
        WaitForSingleObject(ap.hProcess, 10000); CloseHandle(ap.hThread); CloseHandle(ap.hProcess);
        CloseHandle(wp.hThread); CloseHandle(wp.hProcess); DestroyWindow(cover); return 9;
    }

    uint64_t perf_cpu_start_100ns = 0, perf_cpu_end_100ns = 0;
    ULONGLONG perf_start_tick = 0, perf_end_tick = 0;
    SIZE_T perf_private_peak = 0, perf_working_set_peak = 0;
    bool perf_cpu_valid = false, perf_samples_valid = true;
    bool perf_power_consistent = true;
    ULONGLONG next_perf_sample_tick = 0;
    std::ofstream perf_samples;
    if (performance_mode) {
        perf_samples.open(out / L"resource-samples.csv", std::ios::trunc);
        if (!perf_samples) {
            PostMessageW(recorder, WM_CLOSE, 0, 0);
            WaitForSingleObject(ap.hProcess, 15000);
            touch(stop); WaitForSingleObject(wp.hProcess, 5000);
            CloseHandle(ap.hThread); CloseHandle(ap.hProcess);
            CloseHandle(wp.hThread); CloseHandle(wp.hProcess); DestroyWindow(cover);
            return 9;
        }
        perf_samples << "qpc_ticks,elapsed_seconds,cpu_seconds,private_bytes,working_set_bytes\n";
    }
    if (!click(recorder, kStartId) || !wait_enabled(recorder, kStopId, true, 30000)) {
        std::wcerr << L"runner_action_failed=start_recording\n";
        best_effort_stop(recorder); touch(stop); WaitForSingleObject(wp.hProcess, 5000);
        PostMessageW(recorder, WM_CLOSE, 0, 0); WaitForSingleObject(ap.hProcess, 15000);
        if (perf_samples.is_open()) perf_samples.close();
        CloseHandle(ap.hThread); CloseHandle(ap.hProcess);
        CloseHandle(wp.hThread); CloseHandle(wp.hProcess); DestroyWindow(cover);
        return 9;
    }
    // The workload is still waiting for its start token. Mute through the real
    // recorder control before marker audio begins; the microphone capture path
    // remains enabled and is included in the diagnostic trace.
    if (mute_microphone &&
        (!click(recorder, kMuteId) || !wait_caption(recorder, kMuteId, L"Unmute", 5000))) {
        std::wcerr << L"runner_action_failed=mute_microphone\n";
        best_effort_stop(recorder); touch(stop);
        WaitForSingleObject(wp.hProcess, 5000);
        if (IsWindow(recorder)) PostMessageW(recorder, WM_CLOSE, 0, 0);
        WaitForSingleObject(ap.hProcess, 10000);
        CloseHandle(ap.hThread); CloseHandle(ap.hProcess);
        CloseHandle(wp.hThread); CloseHandle(wp.hProcess); DestroyWindow(cover);
        return 9;
    }
    const auto collect_performance_sample = [&]() {
        if (!performance_mode) return;
        LARGE_INTEGER qpc{};
        SIZE_T private_bytes = 0, working_set = 0;
        uint64_t cpu_now_100ns = 0;
        QueryPerformanceCounter(&qpc);
        if (!process_memory(ap.hProcess, private_bytes, working_set) ||
            !process_cpu_100ns(ap.hProcess, cpu_now_100ns)) {
            perf_samples_valid = false;
            return;
        }
        perf_private_peak = (std::max)(perf_private_peak, private_bytes);
        perf_working_set_peak = (std::max)(perf_working_set_peak, working_set);
        const double elapsed = static_cast<double>(GetTickCount64() - perf_start_tick) / 1000.0;
        const double cpu_seconds = static_cast<double>(cpu_now_100ns - perf_cpu_start_100ns) / 10'000'000.0;
        perf_samples << qpc.QuadPart << ',' << std::fixed << std::setprecision(6)
            << elapsed << ',' << cpu_seconds << ',' << private_bytes << ',' << working_set << '\n';
        if (!perf_samples) perf_samples_valid = false;
    };
    if (performance_mode) {
        perf_cpu_valid = process_cpu_100ns(ap.hProcess, perf_cpu_start_100ns);
        if (!perf_cpu_valid) perf_samples_valid = false;
        perf_start_tick = GetTickCount64();
        next_perf_sample_tick = perf_start_tick + 1000;
        collect_performance_sample();
    }
    const auto check_performance_power = [&]() {
        if (!performance_mode) return;
        const PowerSnapshot current = power_snapshot();
        if (current.ac != performance_power_start.ac || current.saver != performance_power_start.saver)
            perf_power_consistent = false;
        if (require_battery && (current.battery == 255 || current.battery < 30))
            perf_power_consistent = false;
    };
    touch(start);
    DWORD workload_wait = WAIT_TIMEOUT; bool coverage_during = true;
    bool pause_passed = !exercise_pause;
    bool coverage_failure = false;
    std::string coverage_failure_detail = "none";
    CoverageResult coverage_failure_samples;
    const ULONGLONG workload_deadline = GetTickCount64() +
        (performance_mode ? static_cast<ULONGLONG>(performance_duration_seconds) * 1000 + 15000 : 25000);
    const ULONGLONG pause_deadline = GetTickCount64() + 5000;
    bool pause_attempted = false;
    bool workload_completion_signal_seen = false;
    bool stopped = false;
    bool stopped_immediately_on_coverage_failure = false;
    const auto stop_recording = [&]() {
        if (!stopped) stopped = click(recorder, kStopId) && wait_enabled(recorder, kStartId, true, 90000);
        if (performance_mode && stopped && perf_end_tick == 0) {
            perf_end_tick = GetTickCount64();
            perf_cpu_valid = process_cpu_100ns(ap.hProcess, perf_cpu_end_100ns) && perf_cpu_valid;
        }
    };
    while (GetTickCount64() < workload_deadline) {
        check_performance_power();
        workload_wait = WaitForSingleObject(wp.hProcess, 250);
        if (workload_wait == WAIT_OBJECT_0) break;
        if (workload_wait != WAIT_TIMEOUT) {
            coverage_during = false; coverage_failure = true;
            coverage_failure_detail = "workload_wait_failed";
            stop_recording();
            touch(stop); break;
        }
        if (performance_mode && GetTickCount64() >= next_perf_sample_tick) {
            collect_performance_sample();
            next_perf_sample_tick = GetTickCount64() + 1000;
        }
        if (performance_mode && fs::exists(done)) {
            workload_completion_signal_seen = true;
            stop_recording();
            touch(stop);
            workload_wait = WaitForSingleObject(wp.hProcess, 15000);
            break;
        }
        CoverageResult live_cover;
        if (!verify_workload_and_cover_tracked(workload, cover, live_cover,
                coverage_z_order_recovery_attempted, coverage_z_order_recovery_succeeded,
                performance_mode, avsync_workload, true)) {
            report_coverage(L"during recording", live_cover);
            coverage_during = false; coverage_failure = true;
            coverage_failure_samples = live_cover;
            coverage_failure_detail = "live_workload_coverage_failed";
            stop_recording();
            stopped_immediately_on_coverage_failure = stopped;
            touch(stop); break;
        }
        if (exercise_pause && !pause_attempted && GetTickCount64() >= pause_deadline) {
            pause_attempted = true;
            if (!click(recorder, kPauseId) || !wait_caption(recorder, kPauseId, L"Resume", 10000)) {
                coverage_failure = true; coverage_failure_detail = "pause_transition_failed";
                stop_recording();
                touch(stop); break;
            }
            const ULONGLONG resume_at = GetTickCount64() + 1500;
            while (GetTickCount64() < resume_at) {
                workload_wait = WaitForSingleObject(wp.hProcess, 150);
                if (workload_wait == WAIT_OBJECT_0) break;
                CoverageResult paused_cover;
                if (workload_wait != WAIT_TIMEOUT || !verify_workload_and_cover_tracked(
                        workload, cover, paused_cover, coverage_z_order_recovery_attempted,
                        coverage_z_order_recovery_succeeded, performance_mode, avsync_workload, true)) {
                    report_coverage(L"during pause", paused_cover);
                    coverage_during = false; coverage_failure = true;
                    coverage_failure_samples = paused_cover;
                    coverage_failure_detail = "paused_workload_coverage_failed";
                    stop_recording();
                    stopped_immediately_on_coverage_failure = stopped;
                    touch(stop); break;
                }
            }
            if (coverage_failure || workload_wait == WAIT_OBJECT_0) break;
            if (!click(recorder, kPauseId) || !wait_caption(recorder, kPauseId, L"Pause", 10000)) {
                coverage_failure = true; coverage_failure_detail = "resume_transition_failed";
                stop_recording();
                touch(stop); break;
            }
            pause_passed = true;
        }
    }
    if (workload_wait != WAIT_OBJECT_0) {
        touch(stop);
        workload_wait = WaitForSingleObject(wp.hProcess, 10000);
    }
    if (encoder_cfr_markers && workload_wait == WAIT_OBJECT_0)
        workload_completion_signal_seen = true;
    DWORD workload_exit = 0; GetExitCodeProcess(wp.hProcess, &workload_exit);
    CoverageResult final_cover;
    const bool covered_after = workload_wait == WAIT_OBJECT_0 && verify_cover(final_cover);
    if (!covered_after && workload_wait == WAIT_OBJECT_0) report_coverage(L"after workload", final_cover);
    CoverageResult coverage_report = !coverage_failure_samples.ok || coverage_failure_samples.has_mismatch || coverage_failure_samples.checked
        ? coverage_failure_samples : final_cover;
    coverage_report.z_order_recovery_attempted = coverage_z_order_recovery_attempted;
    coverage_report.z_order_recovery_succeeded = coverage_z_order_recovery_succeeded;
    std::string event_log_result;
    const bool event_log_valid = workload_wait == WAIT_OBJECT_0 && workload_exit == 0 &&
        (performance_mode
            ? (encoder_cfr_markers
                ? validate_encoder_performance_workload(events, performance_duration_seconds, event_log_result)
                : validate_performance_workload(events, performance_duration_seconds, event_log_result))
            : validate_workload_events(events, event_log_result, continuous_motion_workload));
    if (performance_mode) collect_performance_sample();
    if (!stopped) stop_recording();
    check_performance_power();
    if (IsWindow(recorder)) PostMessageW(recorder, WM_CLOSE, 0, 0);
    const DWORD app_wait = WaitForSingleObject(ap.hProcess, 15000);
    if (app_wait == WAIT_TIMEOUT) { best_effort_stop(recorder); TerminateProcess(ap.hProcess, 99); WaitForSingleObject(ap.hProcess, 5000); }
    if (perf_samples.is_open()) perf_samples.close();
    bool encoder_codecapi_trace_valid = !encoder_cfr_markers;
    if (encoder_cfr_markers) {
        std::ifstream trace(codec_trace_path, std::ios::binary);
        std::string trace_line;
        const std::string expected_request = encoder_low_latency == L"baseline" ? "requested=true" : "requested=false";
        const std::string expected_readback = encoder_low_latency == L"baseline" ? "readback=true" : "readback=false";
        while (std::getline(trace, trace_line)) {
            if (trace_line.find("event=encoder_low_latency is_hw=1 ") != std::string::npos &&
                trace_line.find(expected_request) != std::string::npos &&
                trace_line.find("set_hr=0x00000000") != std::string::npos &&
                trace_line.find("readback_hr=0x00000000") != std::string::npos &&
                trace_line.find(expected_readback) != std::string::npos) {
                encoder_codecapi_trace_valid = true;
                break;
            }
        }
    }
    const PowerSnapshot performance_power_end = power_snapshot();
    SYSTEM_INFO system_info{};
    GetSystemInfo(&system_info);
    const double performance_wall_seconds = perf_end_tick > perf_start_tick
        ? static_cast<double>(perf_end_tick - perf_start_tick) / 1000.0 : 0.0;
    const double performance_cpu_seconds = perf_cpu_valid && perf_cpu_end_100ns >= perf_cpu_start_100ns
        ? static_cast<double>(perf_cpu_end_100ns - perf_cpu_start_100ns) / 10'000'000.0 : 0.0;
    const double normalized_cpu_percent = performance_wall_seconds > 0.0 && system_info.dwNumberOfProcessors > 0
        ? 100.0 * performance_cpu_seconds /
            (performance_wall_seconds * static_cast<double>(system_info.dwNumberOfProcessors)) : 0.0;
    size_t mp4_count = 0;
    for (const auto& e : fs::directory_iterator(media_out, ec))
        if (e.is_regular_file() && e.path().extension() == L".mp4") ++mp4_count;
    bool recording_mode_verified = false, audio_trace_required = false, audio_trace_complete = false;
    std::string recording_artifact_result;
    const bool recording_artifacts_valid = validate_recording_artifacts(
        out, expect_adaptive, expect_adaptive && !performance_mode, recording_mode_verified, audio_trace_required,
        audio_trace_complete, recording_artifact_result);
    std::wofstream report(out / L"runner-report.txt", std::ios::trunc);
    report << L"workload_exit=" << workload_exit << L"\n"
           << L"workload_process_exited=" << (workload_wait == WAIT_OBJECT_0) << L"\n"
           << L"workload_event_log_valid=" << event_log_valid << L"\n"
           << L"workload_event_log_result=" << event_log_result.c_str() << L"\n"
           << L"expected_recording_mode=" << (expect_adaptive ? L"adaptive_experimental" : L"fixed_fps") << L"\n"
           << L"recording_mode_verified=" << recording_mode_verified << L"\n"
           << L"audio_trace_required=" << audio_trace_required << L"\n"
           << L"audio_trace_complete=" << audio_trace_complete << L"\n"
           << L"recording_artifact_result=" << recording_artifact_result.c_str() << L"\n"
           << L"pause_resume_requested=" << exercise_pause << L"\n"
           << L"pause_resume_passed=" << pause_passed << L"\n"
           << L"audio_mode=" << (loopback_only ? L"loopback_only" :
                (mute_microphone ? L"microphone_and_loopback_microphone_muted" : L"microphone_and_loopback")) << L"\n"
           << L"microphone_muted=" << (mute_microphone ? 1 : 0) << L"\n"
           << L"cover_zorder_race_injected=" << cover_zorder_race_injected << L"\n"
           << L"synthetic_workload_coverage_verified=" << covered_after << L"\n"
           << L"coverage_during_recording=" << coverage_during << L"\n"
           << L"coverage_failure=" << coverage_failure << L"\n"
           << L"coverage_failure_detail=" << coverage_failure_detail.c_str() << L"\n"
           << L"stopped_immediately_on_coverage_failure=" << stopped_immediately_on_coverage_failure << L"\n"
           << L"coverage_samples_checked=" << coverage_report.checked << L"\n"
           << L"coverage_failure_code=" << coverage_report.failure_code << L"\n"
           << L"coverage_cursor_samples_skipped=" << coverage_report.skipped_cursor << L"\n"
           << L"coverage_mismatch_present=" << coverage_report.has_mismatch << L"\n"
           << L"coverage_mismatch_x=" << coverage_report.mismatch_x << L"\n"
           << L"coverage_mismatch_y=" << coverage_report.mismatch_y << L"\n"
           << L"coverage_mismatch_expected=" << coverage_report.expected << L"\n"
           << L"coverage_mismatch_actual=" << coverage_report.actual << L"\n"
           << L"coverage_z_order_recovery_attempted=" << coverage_report.z_order_recovery_attempted << L"\n"
           << L"coverage_z_order_recovery_succeeded=" << coverage_report.z_order_recovery_succeeded << L"\n"
           << L"workload_completion_signal_seen=" << workload_completion_signal_seen << L"\n"
           << L"stop_returned_idle=" << stopped << L"\n"
           << L"app_exited=" << (app_wait == WAIT_OBJECT_0) << L"\n"
           << L"mp4_count=" << mp4_count << L"\n"
           << L"performance_mode=" << performance_mode << L"\n"
           << L"continuous_motion_workload=" << (continuous_motion_workload || encoder_cfr_markers) << L"\n"
           << L"performance_duration_seconds=" << (performance_mode ? performance_duration_seconds : 0) << L"\n"
           << L"performance_resolution=" << (performance_mode ? L"1280x720" : L"not_applicable") << L"\n"
           << L"performance_nominal_fps=" << (performance_mode ? 60 : 0) << L"\n"
           << L"performance_bitrate_bps=" << (performance_mode ? 5000000 : 0) << L"\n"
           << L"performance_audio=" << (performance_mode ? (encoder_cfr_markers ? L"loopback_only_scheduled_markers" : L"loopback_only_continuous_pcm") : L"not_applicable") << L"\n"
           << L"encoder_low_latency_requested=" << (encoder_cfr_markers ? (encoder_low_latency == L"baseline" ? L"on" : L"off") : L"not_applicable") << L"\n"
           << L"encoder_codecapi_trace_valid=" << encoder_codecapi_trace_valid << L"\n"
           << L"performance_required_power_source=" << (require_battery ? L"battery" : L"ac") << L"\n"
           << L"performance_camera_overlay=0\n"
           << L"performance_dirty_region_filtering=disabled_by_default_capture_path\n"
           << L"performance_ac_status_start=" << static_cast<unsigned>(performance_power_start.ac) << L"\n"
           << L"performance_energy_saver_start=" << static_cast<unsigned>(performance_power_start.saver) << L"\n"
           << L"performance_battery_percent_start=" << static_cast<unsigned>(performance_power_start.battery) << L"\n"
           << L"performance_ac_status_end=" << static_cast<unsigned>(performance_power_end.ac) << L"\n"
           << L"performance_energy_saver_end=" << static_cast<unsigned>(performance_power_end.saver) << L"\n"
           << L"performance_power_state_consistent=" << (!performance_mode || perf_power_consistent) << L"\n"
           << L"performance_battery_percent_end=" << static_cast<unsigned>(performance_power_end.battery) << L"\n"
           << L"performance_cpu_measurement_valid=" << (performance_mode && perf_cpu_valid) << L"\n"
           << L"performance_resource_samples_valid=" << (performance_mode && perf_samples_valid) << L"\n"
           << L"performance_cpu_seconds=" << std::fixed << std::setprecision(6) << performance_cpu_seconds << L"\n"
           << L"performance_wall_seconds=" << performance_wall_seconds << L"\n"
           << L"performance_logical_processors=" << system_info.dwNumberOfProcessors << L"\n"
           << L"performance_normalized_cpu_percent=" << normalized_cpu_percent << L"\n"
           << L"performance_peak_private_bytes=" << perf_private_peak << L"\n"
           << L"performance_peak_working_set_bytes=" << perf_working_set_peak << L"\n"
           << L"performance_resource_samples_file=" << (performance_mode ? L"resource-samples.csv" : L"none") << L"\n"
           << L"performance_media_directory=" << (performance_mode ? L"media" : L".") << L"\n";
    report.close();
    CloseHandle(ap.hThread); CloseHandle(ap.hProcess); CloseHandle(wp.hThread); CloseHandle(wp.hProcess);
    DestroyWindow(cover); UnregisterClassW(kCoverClass, wc.hInstance);
    return workload_exit == 0 && workload_wait == WAIT_OBJECT_0 && event_log_valid &&
        recording_artifacts_valid && coverage_during && !coverage_failure && covered_after && pause_passed && stopped &&
        app_wait == WAIT_OBJECT_0 && mp4_count == 1 && encoder_codecapi_trace_valid &&
        (!performance_mode || (performance_power_end.ac == (require_battery ? 0 : 1) &&
            performance_power_end.saver == 0 &&
            (!require_battery || (performance_power_end.battery != 255 && performance_power_end.battery >= 30)) &&
            perf_power_consistent && perf_cpu_valid && perf_samples_valid &&
            performance_wall_seconds >= performance_duration_seconds))
        ? 0 : 10;
}

