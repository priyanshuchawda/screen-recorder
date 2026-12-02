#include <windows.h>
#include <dwmapi.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>
#include <cwchar>
#include <iostream>

namespace fs = std::filesystem;
constexpr wchar_t kCoverClass[] = L"ScreenRecorderAudioTraceCover";
constexpr wchar_t kRecorderClass[] = L"ScreenRecorderClass";
constexpr wchar_t kWorkloadClass[] = L"ScreenRecorderM0BenchmarkWorkload";
constexpr COLORREF kCoverColor = RGB(48, 8, 80);
constexpr COLORREF kWorkloadColor = RGB(16, 16, 16);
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
bool click(HWND parent, int id) {
    HWND b = GetDlgItem(parent, id);
    if (!b || !IsWindowEnabled(b)) return false;
    DWORD_PTR ignored = 0;
    return SendMessageTimeoutW(b, BM_CLICK, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK,
        30000, &ignored) != 0;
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
    unsigned checked = 0;
    unsigned skipped_cursor = 0;
    bool has_mismatch = false;
    int mismatch_x = 0;
    int mismatch_y = 0;
    COLORREF expected = 0;
    COLORREF actual = 0;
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
        }
    }
    return actual != CLR_INVALID && actual == expected;
}
void report_coverage(const wchar_t* stage, const CoverageResult& result) {
    if (result.has_mismatch) {
        std::wcerr << stage << L" coverage mismatch at (" << result.mismatch_x << L"," <<
            result.mismatch_y << L"): expected #" << std::hex << result.expected <<
            L" got #" << result.actual << std::dec << L"; checked=" << result.checked <<
            L" cursor_samples_skipped=" << result.skipped_cursor;
    }
    if (result.z_order_recovery_attempted)
        std::wcerr << stage << L" workload_z_order_recovery="
            << (result.z_order_recovery_succeeded ? L"succeeded" : L"failed");
    if (result.has_mismatch || result.z_order_recovery_attempted) std::wcerr << L"\n";
}
bool verify_cover(CoverageResult& result) {
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    HDC dc = GetDC(nullptr); if (!dc) return false;
    for (int r = 0; r < 5; ++r) for (int c = 0; c < 5; ++c) {
        const int x = c == 0 ? vx + 2 : (c == 4 ? vx + vw - 3 : vx + c * vw / 4);
        const int y = r == 0 ? vy + 2 : (r == 4 ? vy + vh - 3 : vy + r * vh / 4);
        check_pixel_color(dc, x, y, kCoverColor, result);
    }
    ReleaseDC(nullptr, dc);
    if (result.checked < 16) result.ok = false;
    return result.ok;
}
bool cover_window_is_at_point(HWND cover, int x, int y) {
    const HWND hit = WindowFromPoint(POINT{x, y});
    return hit == cover || (hit && GetAncestor(hit, GA_ROOT) == cover);
}

bool verify_workload_and_cover(HWND workload, HWND cover, CoverageResult& result) {
    RECT wr{}; if (!GetWindowRect(workload, &wr)) return false;
    const int pw = GetSystemMetrics(SM_CXSCREEN), ph = GetSystemMetrics(SM_CYSCREEN);
    if (wr.left != 0 || wr.top != 0 || wr.right != pw || wr.bottom != ph ||
        !(GetWindowLongPtrW(workload, GWL_EXSTYLE) & WS_EX_TOPMOST)) {
        result.ok = false;
        return false;
    }
    std::vector<Monitor> monitors; EnumDisplayMonitors(nullptr, nullptr, monitor_enum,
        reinterpret_cast<LPARAM>(&monitors));
    const auto sample = [&](CoverageResult& sampled) {
        HDC dc = GetDC(nullptr); if (!dc) { sampled.ok = false; return false; }
        if (monitors.empty()) sampled.ok = false;
        for (const auto& monitor : monitors) {
            const bool primary = monitor.rc.left == 0 && monitor.rc.top == 0 &&
                monitor.rc.right == pw && monitor.rc.bottom == ph;
            for (int r = 0; r < 5; ++r) for (int c = 0; c < 5; ++c) {
                const int x = monitor.rc.left + (c == 0 ? 2 : c == 4 ? (monitor.rc.right-monitor.rc.left-3)
                    : c * (monitor.rc.right-monitor.rc.left) / 4);
                const int y = monitor.rc.top + (r == 0 ? 2 : r == 4 ? (monitor.rc.bottom-monitor.rc.top-3)
                    : r * (monitor.rc.bottom-monitor.rc.top) / 4);
                // The AV workload flashes only in this rectangle. All other
                // primary samples must show its synthetic background, while
                // secondary monitors remain behind the opaque privacy cover.
                if (primary && x >= 16 && x < 112 && y >= 16 && y < 112) continue;
                check_pixel_color(dc, x, y, primary ? kWorkloadColor : kCoverColor, sampled);
            }
        }
        ReleaseDC(nullptr, dc);
        if (sampled.checked < monitors.size() * 16) sampled.ok = false;
        return sampled.ok;
    };
    sample(result);
    // The recorder window is created while both the synthetic workload and
    // privacy cover are topmost. Windows can temporarily put the cover above
    // the workload in that shared z-order band. Recover only when the first
    // mismatch is exactly our own cover color and hit-testing confirms that
    // the cover owns that pixel. Place the cover behind the workload in the
    // topmost band so it still protects secondary displays; all other
    // mismatches remain strict failures.
    if (!result.ok && result.has_mismatch && result.expected == kWorkloadColor &&
        result.actual == kCoverColor && cover_window_is_at_point(cover, result.mismatch_x, result.mismatch_y)) {
        result.z_order_recovery_attempted = true;
        if (SetWindowPos(cover, workload, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW) && SUCCEEDED(DwmFlush())) {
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
                                      bool& recovery_attempted, bool& recovery_succeeded) {
    const bool verified = verify_workload_and_cover(workload, cover, result);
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
        click(app, kStopId); wait_enabled(app, kStartId, true, 90000);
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

bool validate_workload_events(const fs::path& path, std::string& reason) {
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
    if (field_value(workload_summary, "requested_updates") != "420" ||
        field_value(workload_summary, "generated_updates") != "420" ||
        field_value(workload_summary, "missed_updates") != "0" ||
        field_value(workload_summary, "workload_fps") != "30") {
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

bool validate_recording_artifacts(const fs::path& root, bool expect_adaptive,
                                  bool& recording_mode_verified, bool& trace_required,
                                  bool& trace_complete, std::string& reason) {
    recording_mode_verified = false;
    trace_required = expect_adaptive;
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
    if (!expect_adaptive) {
        reason = "audio_trace_not_required_for_fixed_fps";
        return true;
    }
    if (!trace_complete) { reason = "audio_trace_incomplete_or_missing"; return false; }
    reason = "complete";
    return true;
}
int wmain(int argc, wchar_t** argv) {
    if (argc < 5 || argc > 8) {
        std::wcerr << L"usage: runner.exe <ScreenRecorder.exe> <benchmark_workload.exe> <empty-output-dir> <loopback|both|both-muted> [pause] [--expect-fixed-fps] [--force-cover-zorder-race]\n";
        return 2;
    }
    const bool loopback_only = _wcsicmp(argv[4], L"loopback") == 0;
    const bool both_sources = _wcsicmp(argv[4], L"both") == 0 ||
        _wcsicmp(argv[4], L"both-muted") == 0;
    const bool mute_microphone = loopback_only || _wcsicmp(argv[4], L"both-muted") == 0;
    bool exercise_pause = false;
    bool force_cover_zorder_race = false;
    bool expect_adaptive = true;
    for (int i = 5; i < argc; ++i) {
        if (_wcsicmp(argv[i], L"pause") == 0) exercise_pause = true;
        else if (_wcsicmp(argv[i], L"--force-cover-zorder-race") == 0)
            force_cover_zorder_race = true;
        else if (_wcsicmp(argv[i], L"--expect-fixed-fps") == 0)
            expect_adaptive = false;
        else return 2;
    }
    if (!loopback_only && !both_sources) return 2;
    const fs::path app = fs::absolute(argv[1]), workload_exe = fs::absolute(argv[2]);
    const fs::path out = fs::absolute(argv[3]);
    std::error_code ec;
    if (!fs::exists(app) || !fs::exists(workload_exe)) return 2;
    fs::create_directories(out, ec);
    if (ec || !fs::is_empty(out, ec) || ec) return 2;
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    WNDCLASSW wc{}; wc.lpfnWndProc = cover_proc; wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kCoverClass;
    if (!RegisterClassW(&wc)) return 3;
    HWND cover = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kCoverClass, L"Synthetic-only audio diagnostic cover", WS_POPUP,
        vx, vy, vw, vh, nullptr, nullptr, wc.hInstance, nullptr);
    if (!cover) return 4;
    SetWindowPos(cover, HWND_TOPMOST, vx, vy, vw, vh, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    ShowWindow(cover, SW_SHOWNOACTIVATE); UpdateWindow(cover); Sleep(200);
    CoverageResult initial_cover;
    if (!verify_cover(initial_cover)) {
        report_coverage(L"initial cover", initial_cover);
        DestroyWindow(cover); return 5;
    }

    const fs::path ready = out / L"workload.ready", start = out / L"workload.start";
    const fs::path stop = out / L"workload.stop", events = out / L"workload-events.jsonl";
    bool coverage_z_order_recovery_attempted = false;
    bool coverage_z_order_recovery_succeeded = false;
    const std::wstring workload_args = L"--scenario av-sync --fps 30 --duration 14 --ready-file " +
        quote(ready.wstring()) + L" --start-file " + quote(start.wstring()) +
        L" --stop-file " + quote(stop.wstring()) + L" --events-file " + quote(events.wstring());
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
    CoverageResult initial_workload_cover;
    if (!workload || !fs::exists(ready) || !verify_workload_and_cover_tracked(
            workload, cover, initial_workload_cover, coverage_z_order_recovery_attempted,
            coverage_z_order_recovery_succeeded)) {
        report_coverage(L"workload preflight", initial_workload_cover);
        touch(stop); WaitForSingleObject(wp.hProcess, 5000);
        CloseHandle(wp.hThread); CloseHandle(wp.hProcess); DestroyWindow(cover); return 7;
    }

    SetEnvironmentVariableW(L"SR_AUDIO_PATH_TRACE", expect_adaptive ? L"1" : L"0");
    SetEnvironmentVariableW(L"SR_AUDIO_PATH_TRACE_LOOPBACK_ONLY", loopback_only ? L"1" : L"0");
    PROCESS_INFORMATION ap{};
    if (!launch(app.wstring(), L"", ap)) {
        touch(stop); WaitForSingleObject(wp.hProcess, 5000);
        CloseHandle(wp.hThread); CloseHandle(wp.hProcess); DestroyWindow(cover); return 8;
    }
    HWND recorder = wait_window(ap.dwProcessId, kRecorderClass, 20000);
    CoverageResult before_start_cover;
    if (!recorder || !verify_workload_and_cover_tracked(workload, cover, before_start_cover,
            coverage_z_order_recovery_attempted, coverage_z_order_recovery_succeeded) ||
        !wait_enabled(recorder, kStartId, true, 10000) || !click(recorder, kStartId) ||
        !wait_enabled(recorder, kStopId, true, 30000)) {
        report_coverage(L"before recording start", before_start_cover);
        best_effort_stop(recorder); touch(stop); WaitForSingleObject(wp.hProcess, 5000);
        if (recorder) PostMessageW(recorder, WM_CLOSE, 0, 0);
        WaitForSingleObject(ap.hProcess, 10000); CloseHandle(ap.hThread); CloseHandle(ap.hProcess);
        CloseHandle(wp.hThread); CloseHandle(wp.hProcess); DestroyWindow(cover); return 9;
    }
    // The workload is still waiting for its start token. Mute through the real
    // recorder control before marker audio begins; the microphone capture path
    // remains enabled and is included in the diagnostic trace.
    if (mute_microphone &&
        (!click(recorder, kMuteId) || !wait_caption(recorder, kMuteId, L"Unmute", 5000))) {
        best_effort_stop(recorder); touch(stop);
        WaitForSingleObject(wp.hProcess, 5000);
        if (IsWindow(recorder)) PostMessageW(recorder, WM_CLOSE, 0, 0);
        WaitForSingleObject(ap.hProcess, 10000);
        CloseHandle(ap.hThread); CloseHandle(ap.hProcess);
        CloseHandle(wp.hThread); CloseHandle(wp.hProcess); DestroyWindow(cover);
        return 9;
    }
    touch(start);
    DWORD workload_wait = WAIT_TIMEOUT; bool coverage_during = true;
    bool pause_passed = !exercise_pause;
    bool coverage_failure = false;
    std::string coverage_failure_detail = "none";
    CoverageResult coverage_failure_samples;
    const ULONGLONG workload_deadline = GetTickCount64() + 25000;
    const ULONGLONG pause_deadline = GetTickCount64() + 5000;
    bool pause_attempted = false;
    bool stopped = false;
    bool stopped_immediately_on_coverage_failure = false;
    const auto stop_recording = [&]() {
        if (!stopped) stopped = click(recorder, kStopId) && wait_enabled(recorder, kStartId, true, 90000);
    };
    while (GetTickCount64() < workload_deadline) {
        workload_wait = WaitForSingleObject(wp.hProcess, 250);
        if (workload_wait == WAIT_OBJECT_0) break;
        if (workload_wait != WAIT_TIMEOUT) {
            coverage_during = false; coverage_failure = true;
            coverage_failure_detail = "workload_wait_failed";
            stop_recording();
            touch(stop); break;
        }
        CoverageResult live_cover;
        if (!verify_workload_and_cover_tracked(workload, cover, live_cover,
                coverage_z_order_recovery_attempted, coverage_z_order_recovery_succeeded)) {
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
                        coverage_z_order_recovery_succeeded)) {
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
    DWORD workload_exit = 0; GetExitCodeProcess(wp.hProcess, &workload_exit);
    CoverageResult final_cover;
    const bool covered_after = workload_wait == WAIT_OBJECT_0 && verify_cover(final_cover);
    if (!covered_after && workload_wait == WAIT_OBJECT_0) report_coverage(L"after workload", final_cover);
    CoverageResult coverage_report = coverage_failure_samples.has_mismatch || coverage_failure_samples.checked
        ? coverage_failure_samples : final_cover;
    coverage_report.z_order_recovery_attempted = coverage_z_order_recovery_attempted;
    coverage_report.z_order_recovery_succeeded = coverage_z_order_recovery_succeeded;
    std::string event_log_result;
    const bool event_log_valid = workload_wait == WAIT_OBJECT_0 && workload_exit == 0 &&
        validate_workload_events(events, event_log_result);
    if (!stopped) stop_recording();
    if (IsWindow(recorder)) PostMessageW(recorder, WM_CLOSE, 0, 0);
    const DWORD app_wait = WaitForSingleObject(ap.hProcess, 15000);
    if (app_wait == WAIT_TIMEOUT) { best_effort_stop(recorder); TerminateProcess(ap.hProcess, 99); WaitForSingleObject(ap.hProcess, 5000); }
    size_t mp4_count = 0;
    for (const auto& e : fs::directory_iterator(out, ec))
        if (e.is_regular_file() && e.path().extension() == L".mp4") ++mp4_count;
    bool recording_mode_verified = false, audio_trace_required = false, audio_trace_complete = false;
    std::string recording_artifact_result;
    const bool recording_artifacts_valid = validate_recording_artifacts(
        out, expect_adaptive, recording_mode_verified, audio_trace_required,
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
           << L"coverage_cursor_samples_skipped=" << coverage_report.skipped_cursor << L"\n"
           << L"coverage_mismatch_present=" << coverage_report.has_mismatch << L"\n"
           << L"coverage_mismatch_x=" << coverage_report.mismatch_x << L"\n"
           << L"coverage_mismatch_y=" << coverage_report.mismatch_y << L"\n"
           << L"coverage_mismatch_expected=" << coverage_report.expected << L"\n"
           << L"coverage_mismatch_actual=" << coverage_report.actual << L"\n"
           << L"coverage_z_order_recovery_attempted=" << coverage_report.z_order_recovery_attempted << L"\n"
           << L"coverage_z_order_recovery_succeeded=" << coverage_report.z_order_recovery_succeeded << L"\n"
           << L"stop_returned_idle=" << stopped << L"\n"
           << L"app_exited=" << (app_wait == WAIT_OBJECT_0) << L"\n"
           << L"mp4_count=" << mp4_count << L"\n";
    report.close();
    CloseHandle(ap.hThread); CloseHandle(ap.hProcess); CloseHandle(wp.hThread); CloseHandle(wp.hProcess);
    DestroyWindow(cover); UnregisterClassW(kCoverClass, wc.hInstance);
    return workload_exit == 0 && workload_wait == WAIT_OBJECT_0 && event_log_valid &&
        recording_artifacts_valid && coverage_during && !coverage_failure && covered_after && pause_passed && stopped &&
        app_wait == WAIT_OBJECT_0 && mp4_count == 1 ? 0 : 10;
}

