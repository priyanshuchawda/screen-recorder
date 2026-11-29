// Synthetic full-screen desktop workload for controlled recorder measurements.
// It runs in a separate process so its CPU time can be reported independently.
#include <windows.h>
#include <mmsystem.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "build_info.h"

namespace {
enum class Scenario { Static, FineText, Cursor, Scrolling, Coding, Motion, AvSync };
Scenario g_scenario = Scenario::Static;
uint32_t g_fps = 0;
uint64_t g_update_index = 0;
uint64_t g_paint_count = 0;
LARGE_INTEGER g_frequency{};
std::wstring g_event_path;
bool g_avsync_flash_active = false;
uint64_t g_avsync_marker_id = 0;
uint64_t g_avsync_painted_marker_id = 0;
int64_t g_avsync_flash_end_qpc = 0;
std::vector<uint8_t> g_avsync_tone_wav;

std::wstring scenario_name() {
    switch (g_scenario) {
    case Scenario::Static: return L"static";
    case Scenario::FineText: return L"fine-text";
    case Scenario::Cursor: return L"cursor";
    case Scenario::Scrolling: return L"scrolling";
    case Scenario::Coding: return L"coding";
    case Scenario::Motion: return L"motion";
    case Scenario::AvSync: return L"av-sync";
    }
    return L"unknown";
}

bool exists(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

bool touch(const std::wstring& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    CloseHandle(file);
    return true;
}

void append_event(const std::wstring& text) {
    HANDLE file = CreateFileW(g_event_path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    const int bytes_needed = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (bytes_needed > 1) {
        std::vector<char> bytes(static_cast<size_t>(bytes_needed));
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, bytes.data(), bytes_needed, nullptr, nullptr);
        DWORD written = 0;
        WriteFile(file, bytes.data(), static_cast<DWORD>(bytes_needed - 1), &written, nullptr);
        WriteFile(file, "\r\n", 2, &written, nullptr);
    }
    CloseHandle(file);
}

void fill_background(HDC dc, const RECT& rect, COLORREF color) {
    HBRUSH brush = CreateSolidBrush(color);
    FillRect(dc, &rect, brush);
    DeleteObject(brush);
}

void draw_document(HDC dc, const RECT& rect, bool dark) {
    const COLORREF background = dark ? RGB(24, 27, 33) : RGB(248, 247, 242);
    const COLORREF foreground = dark ? RGB(215, 222, 230) : RGB(35, 40, 48);
    fill_background(dc, rect, background);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, foreground);
    HFONT title = CreateFontW(24, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    HFONT old = static_cast<HFONT>(SelectObject(dc, title));
    TextOutW(dc, 72, 48, L"M0 Deterministic Synthetic Workload", 36);
    SelectObject(dc, old);
    DeleteObject(title);
    const bool fine_text = g_scenario == Scenario::FineText;
    HFONT body = CreateFontW(fine_text ? 12 : 19, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, dark ? L"Consolas" : L"Segoe UI");
    old = static_cast<HFONT>(SelectObject(dc, body));
    const int scroll = g_scenario == Scenario::Scrolling
        ? static_cast<int>((g_update_index * 3) % 900) : 0;
    const int row_count = fine_text ? 64 : 38;
    const int row_step = fine_text ? 16 : 31;
    for (int row = 0; row < row_count; ++row) {
        wchar_t line[192]{};
        swprintf_s(line, L"%02d  Repeatable sample text: capture timing, color edges, and cache behavior.", row + 1);
        const int y = 108 + row * row_step - scroll;
        if (y >= 84 && y < rect.bottom - 12) TextOutW(dc, 76, y, line, static_cast<int>(wcslen(line)));
    }
    if ((g_scenario == Scenario::Cursor || g_scenario == Scenario::Coding) && (g_update_index % 2 == 0)) {
        HBRUSH caret = CreateSolidBrush(dark ? RGB(230, 230, 230) : RGB(35, 90, 190));
        RECT caret_rect{ 76, 142, 79, 169 };
        FillRect(dc, &caret_rect, caret);
        DeleteObject(caret);
    }
    SelectObject(dc, old);
    DeleteObject(body);
}

void build_avsync_tone() {
    constexpr uint32_t sample_rate = 48000;
    constexpr uint16_t channels = 2;
    constexpr uint16_t bits_per_sample = 16;
    constexpr uint32_t sample_count = sample_rate / 10; // 100 ms, low-level 1 kHz tone.
    constexpr uint32_t data_bytes = sample_count * channels * (bits_per_sample / 8);
    g_avsync_tone_wav.assign(44 + data_bytes, 0);
    auto put16 = [](std::vector<uint8_t>& out, size_t offset, uint16_t value) {
        out[offset] = static_cast<uint8_t>(value & 0xff);
        out[offset + 1] = static_cast<uint8_t>((value >> 8) & 0xff);
    };
    auto put32 = [](std::vector<uint8_t>& out, size_t offset, uint32_t value) {
        out[offset] = static_cast<uint8_t>(value & 0xff);
        out[offset + 1] = static_cast<uint8_t>((value >> 8) & 0xff);
        out[offset + 2] = static_cast<uint8_t>((value >> 16) & 0xff);
        out[offset + 3] = static_cast<uint8_t>((value >> 24) & 0xff);
    };
    std::memcpy(g_avsync_tone_wav.data(), "RIFF", 4);
    put32(g_avsync_tone_wav, 4, 36 + data_bytes);
    std::memcpy(g_avsync_tone_wav.data() + 8, "WAVEfmt ", 8);
    put32(g_avsync_tone_wav, 16, 16);
    put16(g_avsync_tone_wav, 20, 1);
    put16(g_avsync_tone_wav, 22, channels);
    put32(g_avsync_tone_wav, 24, sample_rate);
    put32(g_avsync_tone_wav, 28, sample_rate * channels * (bits_per_sample / 8));
    put16(g_avsync_tone_wav, 32, channels * (bits_per_sample / 8));
    put16(g_avsync_tone_wav, 34, bits_per_sample);
    std::memcpy(g_avsync_tone_wav.data() + 36, "data", 4);
    put32(g_avsync_tone_wav, 40, data_bytes);
    for (uint32_t i = 0; i < sample_count; ++i) {
        const auto sample = static_cast<int16_t>(2200.0 * std::sin(2.0 * 3.14159265358979323846 * 1000.0 * i / sample_rate));
        const uint16_t bits = static_cast<uint16_t>(sample);
        const size_t offset = 44 + static_cast<size_t>(i) * channels * 2;
        put16(g_avsync_tone_wav, offset, bits);
        put16(g_avsync_tone_wav, offset + 2, bits);
    }
}

void draw_avsync_marker(HDC dc) {
    RECT marker{ 16, 16, 112, 112 };
    HBRUSH brush = CreateSolidBrush(g_avsync_flash_active ? RGB(255, 255, 255) : RGB(16, 16, 16));
    FillRect(dc, &marker, brush);
    DeleteObject(brush);
    if (g_avsync_flash_active && g_avsync_painted_marker_id != g_avsync_marker_id) {
        LARGE_INTEGER painted{};
        QueryPerformanceCounter(&painted);
        wchar_t event[320]{};
        swprintf_s(event, L"event=avsync_visual_paint marker_id=%llu paint_completion_qpc=%lld qpc_frequency=%lld evidence=gdi_paint_completion_not_compositor_presentation",
            static_cast<unsigned long long>(g_avsync_marker_id), painted.QuadPart, g_frequency.QuadPart);
        append_event(event);
        g_avsync_painted_marker_id = g_avsync_marker_id;
    }
}

LRESULT CALLBACK workload_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rect{};
        GetClientRect(hwnd, &rect);
        if (g_scenario == Scenario::AvSync) {
            fill_background(dc, rect, RGB(16, 16, 16));
            draw_avsync_marker(dc);
        } else if (g_scenario == Scenario::Motion) {
            fill_background(dc, rect, RGB(24, 27, 33));
            const int width = (std::max)(1L, rect.right - rect.left);
            const int height = (std::max)(1L, rect.bottom - rect.top);
            const int x = static_cast<int>((g_update_index * 13) % static_cast<uint64_t>(width + 180)) - 90;
            const int y = height / 2 + static_cast<int>(80 * std::sin(static_cast<double>(g_update_index) / 19.0));
            HBRUSH marker = CreateSolidBrush(RGB(40, 160, 245));
            HBRUSH old = static_cast<HBRUSH>(SelectObject(dc, marker));
            Ellipse(dc, x, y - 70, x + 140, y + 70);
            SelectObject(dc, old);
            DeleteObject(marker);
        } else {
            draw_document(dc, rect, g_scenario == Scenario::Coding);
        }
        EndPaint(hwnd, &ps);
        ++g_paint_count;
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
}

bool parse_scenario(const std::wstring& value) {
    if (value == L"static") g_scenario = Scenario::Static;
    else if (value == L"fine-text") g_scenario = Scenario::FineText;
    else if (value == L"cursor") g_scenario = Scenario::Cursor;
    else if (value == L"scrolling") g_scenario = Scenario::Scrolling;
    else if (value == L"coding") g_scenario = Scenario::Coding;
    else if (value == L"motion") g_scenario = Scenario::Motion;
    else if (value == L"av-sync") g_scenario = Scenario::AvSync;
    else return false;
    return true;
}

bool parse_arg(int argc, wchar_t** argv, const wchar_t* name, std::wstring* value) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (wcscmp(argv[i], name) == 0) { *value = argv[i + 1]; return true; }
    }
    return false;
}
}

int wmain(int argc, wchar_t** argv) {
    std::wstring scenario, fps_text, duration_text, ready_path, start_path, stop_path;
    if (!parse_arg(argc, argv, L"--scenario", &scenario) || !parse_scenario(scenario) ||
        !parse_arg(argc, argv, L"--fps", &fps_text) ||
        !parse_arg(argc, argv, L"--duration", &duration_text) ||
        !parse_arg(argc, argv, L"--ready-file", &ready_path) ||
        !parse_arg(argc, argv, L"--start-file", &start_path) ||
        !parse_arg(argc, argv, L"--stop-file", &stop_path) ||
        !parse_arg(argc, argv, L"--events-file", &g_event_path)) return 2;
    const int fps = _wtoi(fps_text.c_str());
    const int duration_seconds = _wtoi(duration_text.c_str());
    if (fps < 0 || fps > 120 || duration_seconds < 2 || duration_seconds > 7200) return 2;
    if (((g_scenario == Scenario::Static || g_scenario == Scenario::FineText) && fps != 0) ||
        ((g_scenario != Scenario::Static && g_scenario != Scenario::FineText) && fps < 1)) return 2;
    g_fps = static_cast<uint32_t>(fps);

    QueryPerformanceFrequency(&g_frequency);
    if (g_frequency.QuadPart <= 0) return 3;
    if (g_scenario == Scenario::AvSync) build_avsync_tone();
    wchar_t build[4096]{};
    swprintf_s(build, L"event=hardware_build commit=%s working_tree=%s compiler=%s configuration=%s windows_sdk=%s target_arch=%s configured_flags=%s binary_role=benchmark_workload",
        SR_BUILD_COMMIT, SR_BUILD_TREE_STATE, SR_BUILD_COMPILER_TOKEN, SR_BUILD_CONFIGURATION,
        SR_WINDOWS_SDK, SR_BUILD_ARCH, SR_BUILD_FLAGS);
    append_event(build);

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW cls{};
    cls.lpfnWndProc = workload_proc;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.hCursor = LoadCursor(nullptr, IDC_ARROW);
    cls.lpszClassName = L"ScreenRecorderM0BenchmarkWorkload";
    if (!RegisterClassW(&cls)) return 4;
    const int width = GetSystemMetrics(SM_CXSCREEN);
    const int height = GetSystemMetrics(SM_CYSCREEN);
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE, cls.lpszClassName,
        L"Synthetic Screen Recorder Benchmark Workload", WS_POPUP | WS_VISIBLE,
        0, 0, width, height, nullptr, nullptr, cls.hInstance, nullptr);
    if (!hwnd) return 5;
    UpdateWindow(hwnd);
    if (!touch(ready_path)) { DestroyWindow(hwnd); return 6; }
    wchar_t event[512]{};
    swprintf_s(event, L"event=workload_ready pid=%lu scenario=%s workload_fps=%u display_pixels=%dx%d",
        GetCurrentProcessId(), scenario_name().c_str(), g_fps, width, height);
    append_event(event);

    const ULONGLONG ready_deadline = GetTickCount64() + 60000;
    while (!exists(start_path) && !exists(stop_path) && GetTickCount64() < ready_deadline) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        Sleep(10);
    }
    if (!exists(start_path)) { DestroyWindow(hwnd); append_event(L"event=workload_exit reason=start_timeout_or_cancel"); return 7; }
    append_event(L"event=workload_started clock=QPC");

    const uint64_t nominal_updates = g_fps ? static_cast<uint64_t>(g_fps) * duration_seconds : 1;
    uint64_t requested = nominal_updates, generated = 1, missed = 0;
    if (g_fps == 0) { requested = 1; generated = 1; }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    int64_t start_ticks = now.QuadPart;
    int64_t next_slot = 1;
    int64_t next_avsync_marker = start_ticks + g_frequency.QuadPart;
    uint64_t avsync_markers_submitted = 0;
    uint64_t avsync_markers_missed = 0;
    LARGE_INTEGER end_time{};
    end_time.QuadPart = start_ticks + static_cast<int64_t>(duration_seconds) * g_frequency.QuadPart;
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
    if (!timer) { DestroyWindow(hwnd); return 8; }
    bool finished = false;
    while (!finished) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { finished = true; break; }
            TranslateMessage(&msg); DispatchMessageW(&msg);
        }
        if (finished || exists(stop_path)) break;
        QueryPerformanceCounter(&now);
        if (now.QuadPart >= end_time.QuadPart) break;
        if (g_scenario == Scenario::AvSync) {
            if (g_avsync_flash_active && now.QuadPart >= g_avsync_flash_end_qpc) {
                g_avsync_flash_active = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            if (now.QuadPart >= next_avsync_marker) {
                const int64_t scheduled_qpc = next_avsync_marker;
                next_avsync_marker += 2 * g_frequency.QuadPart;
                ++g_avsync_marker_id;
                const int64_t lateness_ticks = now.QuadPart - scheduled_qpc;
                if (lateness_ticks <= g_frequency.QuadPart / 4) {
                    g_avsync_flash_active = true;
                    g_avsync_flash_end_qpc = now.QuadPart + (g_frequency.QuadPart * 150) / 1000;
                    const BOOL tone_submitted = PlaySoundW(
                        reinterpret_cast<LPCWSTR>(g_avsync_tone_wav.data()), nullptr,
                        SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
                    LARGE_INTEGER tone_submit_qpc{};
                    QueryPerformanceCounter(&tone_submit_qpc);
                    wchar_t marker_event[512]{};
                    swprintf_s(marker_event, L"event=avsync_marker marker_id=%llu scheduled_qpc=%lld trigger_qpc=%lld tone_submission_qpc=%lld qpc_frequency=%lld lateness_us=%lld tone_status=%s audio_api=PlaySound_default_render_endpoint",
                        static_cast<unsigned long long>(g_avsync_marker_id), scheduled_qpc, now.QuadPart,
                        tone_submit_qpc.QuadPart, g_frequency.QuadPart,
                        static_cast<long long>(lateness_ticks * 1'000'000LL / g_frequency.QuadPart),
                        tone_submitted ? L"submitted" : L"failed");
                    append_event(marker_event);
                    if (tone_submitted) ++avsync_markers_submitted;
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else {
                    ++avsync_markers_missed;
                    wchar_t marker_event[320]{};
                    swprintf_s(marker_event, L"event=avsync_marker_missed marker_id=%llu scheduled_qpc=%lld observed_qpc=%lld qpc_frequency=%lld lateness_us=%lld",
                        static_cast<unsigned long long>(g_avsync_marker_id), scheduled_qpc, now.QuadPart,
                        g_frequency.QuadPart,
                        static_cast<long long>(lateness_ticks * 1'000'000LL / g_frequency.QuadPart));
                    append_event(marker_event);
                }
            }
        }
        if (g_fps == 0) {
            LARGE_INTEGER due{};
            due.QuadPart = -10'000'000;
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            MsgWaitForMultipleObjectsEx(1, &timer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            continue;
        }
        const int64_t due_ticks = start_ticks + (next_slot * g_frequency.QuadPart) / g_fps;
        if (now.QuadPart >= due_ticks) {
            const int64_t slot_index = ((now.QuadPart - start_ticks) * static_cast<int64_t>(g_fps)) / g_frequency.QuadPart;
            const int64_t skipped = (std::max)(int64_t{ 0 }, slot_index - next_slot);
            missed += static_cast<uint64_t>(skipped);
            next_slot = slot_index + 1;
            ++g_update_index;
            ++generated;
            InvalidateRect(hwnd, nullptr, FALSE);
            UpdateWindow(hwnd);
            continue;
        }
        const int64_t remaining_ticks = due_ticks - now.QuadPart;
        const int64_t due_100ns = (remaining_ticks * 10'000'000LL) / g_frequency.QuadPart;
        LARGE_INTEGER due{};
        due.QuadPart = -(std::max)(int64_t{ 1 }, due_100ns);
        SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
        MsgWaitForMultipleObjectsEx(1, &timer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
    if (g_fps > 0 && !exists(stop_path) && !finished) {
        const int64_t last_due_slot = static_cast<int64_t>(nominal_updates) - 1;
        if (next_slot <= last_due_slot) missed += static_cast<uint64_t>(last_due_slot - next_slot + 1);
    }
    CancelWaitableTimer(timer);
    CloseHandle(timer);
    QueryPerformanceCounter(&now);
    const double elapsed = static_cast<double>(now.QuadPart - start_ticks) / g_frequency.QuadPart;
    swprintf_s(event, L"event=workload_summary pid=%lu scenario=%s workload_fps=%u requested_updates=%llu generated_updates=%llu paint_completions=%llu missed_updates=%llu elapsed_seconds=%.6f qpc_frequency=%lld timing=absolute_qpc_deadlines",
        GetCurrentProcessId(), scenario_name().c_str(), g_fps,
        static_cast<unsigned long long>(g_fps ? requested : nominal_updates),
        static_cast<unsigned long long>(generated), static_cast<unsigned long long>(g_paint_count),
        static_cast<unsigned long long>(missed), elapsed, g_frequency.QuadPart);
    append_event(event);
    if (g_scenario == Scenario::AvSync) {
        swprintf_s(event, L"event=avsync_summary submitted_tones=%llu missed_markers=%llu tone_frequency_hz=1000 tone_duration_ms=100 flash_duration_ms=150 marker_period_ms=2000 visual_evidence=gdi_paint_completion_not_presentation audio_evidence=PlaySound_submission_timestamps_not_device_clock",
            static_cast<unsigned long long>(avsync_markers_submitted),
            static_cast<unsigned long long>(avsync_markers_missed));
        append_event(event);
    }
    DestroyWindow(hwnd);
    UnregisterClassW(cls.lpszClassName, cls.hInstance);
    return 0;
}
