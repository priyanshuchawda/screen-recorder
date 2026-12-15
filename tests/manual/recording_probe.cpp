// Local, opt-in end-to-end probe. Writes only to the directory supplied by the
// caller. The animated window makes capture progression visible in the MP4.
#include <windows.h>
#include <mfapi.h>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <charconv>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <vector>
#include <algorithm>
#include <cmath>
#include "controller/session_controller.h"
#include "build_info.h"
#include "storage/storage_manager.h"
#include "storage/probe_fault_injection.h"
#include "utils/session_diagnostics.h"

static bool parse_unsigned_field(const std::string& line, const char* name,
                                 uint64_t& value) {
    const std::string field = std::string(name) + '=';
    size_t position = 0;
    while ((position = line.find(field, position)) != std::string::npos) {
        if (position != 0 &&
            (std::isalnum(static_cast<unsigned char>(line[position - 1])) ||
             line[position - 1] == '_')) {
            position += field.size();
            continue;
        }
        const size_t begin = position + field.size();
        size_t end = begin;
        while (end < line.size() && line[end] >= '0' && line[end] <= '9') ++end;
        if (end == begin || (end < line.size() && !std::isspace(
                static_cast<unsigned char>(line[end])))) return false;
        const auto parsed = std::from_chars(line.data() + begin, line.data() + end, value);
        return parsed.ec == std::errc{} && parsed.ptr == line.data() + end;
    }
    return false;
}

static bool run_media_tool(const wchar_t* tool_name, const std::wstring& arguments,
                           DWORD& exit_code) {
    std::vector<wchar_t> executable(32768);
    const DWORD executable_length = SearchPathW(nullptr, tool_name, nullptr,
        static_cast<DWORD>(executable.size()), executable.data(), nullptr);
    if (executable_length == 0 || executable_length >= executable.size()) return false;

    std::wstring command = L"\"" + std::wstring(executable.data()) + L"\" " + arguments;
    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable.data(), mutable_command.data(), nullptr, nullptr,
                        FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
        return false;
    }
    const DWORD wait_result = WaitForSingleObject(process.hProcess, 120'000);
    if (wait_result != WAIT_OBJECT_0) {
        TerminateProcess(process.hProcess, ERROR_TIMEOUT);
        WaitForSingleObject(process.hProcess, INFINITE);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        return false;
    }
    const bool got_exit_code = GetExitCodeProcess(process.hProcess, &exit_code) != FALSE;
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return got_exit_code && exit_code == 0;
}

static bool verify_partial_media(const std::wstring& partial_path) {
    std::error_code error;
    const auto size = std::filesystem::file_size(std::filesystem::path(partial_path), error);
    if (error || size == 0) {
        std::fwprintf(stderr, L"FAIL: expected nonempty retained partial file: %ls\n",
                      partial_path.c_str());
        return false;
    }

    const std::wstring quoted_path = L"\"" + partial_path + L"\"";
    DWORD ffprobe_exit = (std::numeric_limits<DWORD>::max)();
    if (!run_media_tool(L"ffprobe.exe",
            L"-v error -select_streams v:0 -count_packets "
            L"-show_entries stream=codec_name,nb_read_packets "
            L"-of default=noprint_wrappers=1 " + quoted_path, ffprobe_exit)) {
        std::fwprintf(stderr,
            L"FAIL: FFprobe could not inspect the retained partial file (exit=%lu). "
            L"Install FFmpeg and ensure ffprobe.exe is on PATH.\n", ffprobe_exit);
        return false;
    }

    DWORD ffmpeg_exit = (std::numeric_limits<DWORD>::max)();
    if (!run_media_tool(L"ffmpeg.exe",
            L"-v error -xerror -i " + quoted_path + L" -f null NUL", ffmpeg_exit)) {
        std::fwprintf(stderr,
            L"FAIL: FFmpeg could not fully decode the retained partial file (exit=%lu). "
            L"Install FFmpeg and ensure ffmpeg.exe is on PATH.\n", ffmpeg_exit);
        return false;
    }
    std::fwprintf(stdout, L"Partial media verified: %llu bytes; FFprobe and full FFmpeg decode passed.\n",
                  static_cast<unsigned long long>(size));
    return true;
}

namespace {
std::wstring g_scenario = L"motion";
ULONGLONG g_workload_started = 0;
ULONGLONG g_last_invalidate = 0;
uint64_t g_paint_count = 0;
int64_t g_paint_qpc_ticks = 0;
uint64_t g_paint_cpu_100ns = 0;
LARGE_INTEGER g_qpc_frequency{};
uint32_t g_target_fps = 60;

uint64_t filetime_value(const FILETIME& value) {
    ULARGE_INTEGER result{};
    result.LowPart = value.dwLowDateTime;
    result.HighPart = value.dwHighDateTime;
    return result.QuadPart;
}

void draw_document(HDC dc, const RECT& bounds, bool dark, bool scrolling, bool cursor) {
    const COLORREF background = dark ? RGB(24, 27, 33) : RGB(248, 247, 242);
    const COLORREF foreground = dark ? RGB(215, 222, 230) : RGB(35, 40, 48);
    HBRUSH brush = CreateSolidBrush(background);
    FillRect(dc, &bounds, brush);
    DeleteObject(brush);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, foreground);
    HFONT font = CreateFontW(24, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    HFONT old_font = static_cast<HFONT>(SelectObject(dc, font));
    TextOutW(dc, 72, 48, L"M0 Deterministic Recording Workload", 34);
    SelectObject(dc, old_font);
    DeleteObject(font);
    HFONT body = CreateFontW(19, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, dark ? L"Consolas" : L"Segoe UI");
    old_font = static_cast<HFONT>(SelectObject(dc, body));
    const int elapsed = static_cast<int>(GetTickCount64() - g_workload_started);
    const int scroll = scrolling ? (elapsed / 8) % 900 : 0;
    for (int row = 0; row < 28; ++row) {
        wchar_t line[192]{};
        swprintf_s(line, L"%02d  Deterministic sample text: capture timing, color edges, and repeatable motion.", row + 1);
        const int y = 108 + row * 31 - scroll;
        if (y >= 84 && y < bounds.bottom - 20) TextOutW(dc, 76, y, line, static_cast<int>(wcslen(line)));
    }
    if (cursor && ((elapsed / 500) % 2 == 0)) {
        HBRUSH caret = CreateSolidBrush(dark ? RGB(230, 230, 230) : RGB(35, 90, 190));
        RECT rect{ 76, 142, 79, 169 };
        FillRect(dc, &rect, caret);
        DeleteObject(caret);
    }
    SelectObject(dc, old_font);
    DeleteObject(body);
}

static LRESULT CALLBACK probe_window(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_TIMER:
        if (g_scenario == L"motion") {
            InvalidateRect(window, nullptr, FALSE);
        } else if (g_scenario == L"scrolling") {
            const ULONGLONG now = GetTickCount64();
            if (now - g_last_invalidate >= 33) { g_last_invalidate = now; InvalidateRect(window, nullptr, FALSE); }
        } else if (g_scenario == L"cursor" || g_scenario == L"coding") {
            const ULONGLONG now = GetTickCount64();
            if (now - g_last_invalidate >= 500) { g_last_invalidate = now; InvalidateRect(window, nullptr, FALSE); }
        }
        return 0;
    case WM_PAINT: {
        LARGE_INTEGER paint_begin{}, paint_end{};
        QueryPerformanceCounter(&paint_begin);
        FILETIME create_before{}, exit_before{}, kernel_before{}, user_before{};
        const bool have_cpu_before = GetThreadTimes(GetCurrentThread(), &create_before, &exit_before,
                                                     &kernel_before, &user_before) != FALSE;
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(window, &ps);
        RECT bounds{};
        GetClientRect(window, &bounds);
        const bool dark = g_scenario == L"coding";
        if (g_scenario == L"motion") {
            HBRUSH background = CreateSolidBrush(RGB(24, 27, 33));
            FillRect(dc, &bounds, background);
            DeleteObject(background);
            const int width = (std::max)(1L, bounds.right - bounds.left);
            const int height = (std::max)(1L, bounds.bottom - bounds.top);
            const ULONGLONG t = GetTickCount64() - g_workload_started;
            const int x = static_cast<int>((t * 2) % (static_cast<ULONGLONG>(width + 180))) - 90;
            const int y = height / 2 + static_cast<int>(80 * std::sin(static_cast<double>(t) / 430.0));
            HBRUSH marker = CreateSolidBrush(RGB(40, 160, 245));
            HBRUSH old = static_cast<HBRUSH>(SelectObject(dc, marker));
            Ellipse(dc, x, y - 70, x + 140, y + 70);
            SelectObject(dc, old); DeleteObject(marker);
        } else {
            draw_document(dc, bounds, dark, g_scenario == L"scrolling", g_scenario == L"cursor" || g_scenario == L"coding");
        }
        EndPaint(window, &ps);
        QueryPerformanceCounter(&paint_end);
        ++g_paint_count;
        g_paint_qpc_ticks += paint_end.QuadPart - paint_begin.QuadPart;
        FILETIME create_after{}, exit_after{}, kernel_after{}, user_after{};
        if (have_cpu_before && GetThreadTimes(GetCurrentThread(), &create_after, &exit_after,
                                               &kernel_after, &user_after)) {
            const uint64_t before = filetime_value(kernel_before) + filetime_value(user_before);
            const uint64_t after = filetime_value(kernel_after) + filetime_value(user_after);
            if (after >= before) g_paint_cpu_100ns += after - before;
        }
        return 0;
    }
    case WM_CLOSE:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(window, message, wparam, lparam);
    }
}
}

int wmain(int argc, wchar_t** argv) {
    std::wprintf(L"event=hardware_build commit=%s working_tree=%s compiler=%s configuration=%s windows_sdk=%s target_arch=%s configured_flags=%s binary_role=recording_probe\n",
        SR_BUILD_COMMIT, SR_BUILD_TREE_STATE, SR_BUILD_COMPILER_TOKEN,
        SR_BUILD_CONFIGURATION, SR_WINDOWS_SDK, SR_BUILD_ARCH, SR_BUILD_FLAGS);
    if (argc < 3 || argc > 16) {
        std::fwprintf(stderr,
            L"Usage: recording_probe OUTPUT_DIRECTORY SECONDS [15] "
            L"[--pause-resume|--stop-paused] [--fps 30|60] "
            L"[--startup-delay-ms 1..1000] [--expect-drain-timeout] "
            L"[--expect-startup-failure] [--same-controller-second-session] "
            L"[--profile WIDTHxHEIGHT@FPS@BITRATE_BPS] "
            L"[--scenario static|fine-text|cursor|scrolling|coding|motion|av-sync] "
            L"[--audio-mode both|loopback-only|microphone-only|none] "
            L"[--external-workload --workload-start-signal PATH]\n");
        return 2;
    }
    const int seconds = _wtoi(argv[2]);
    if (seconds < 1 || seconds > 3600) return 2;
    bool low_rate = false;
    uint32_t requested_width = 1920, requested_height = 1080, requested_fps = 60, requested_bitrate = 10'000'000;
    bool pause_resume_test = false;
    bool stop_paused_test = false;
    bool fps_override = false;
    bool expect_drain_timeout = false;
    bool expect_startup_failure = false;
    bool same_controller_second_session = false;
    uint32_t startup_delay_ms = 0;
    bool external_workload = false;
    bool microphone_enabled = true;
    bool loopback_enabled = true;
    bool audio_mode_set = false;
    std::wstring workload_start_signal;
    for (int i = 3; i < argc; ++i) {
        if (wcscmp(argv[i], L"15") == 0 && !low_rate) {
            low_rate = true;
        } else if (wcscmp(argv[i], L"--pause-resume") == 0 && !pause_resume_test) {
            pause_resume_test = true;
        } else if (wcscmp(argv[i], L"--stop-paused") == 0 && !stop_paused_test) {
            stop_paused_test = true;
        } else if (wcscmp(argv[i], L"--fps") == 0 && !fps_override && i + 1 < argc) {
            const long fps = _wtol(argv[++i]);
            if (fps != 30 && fps != 60) return 2;
            requested_fps = static_cast<uint32_t>(fps);
            fps_override = true;
        } else if (wcscmp(argv[i], L"--startup-delay-ms") == 0 &&
                   startup_delay_ms == 0 && i + 1 < argc) {
            const long delay = _wtol(argv[++i]);
            if (delay < 1 || delay > 1'000) return 2;
            startup_delay_ms = static_cast<uint32_t>(delay);
            wchar_t delay_text[16]{};
            swprintf_s(delay_text, L"%u", startup_delay_ms);
            if (!SetEnvironmentVariableW(
                    L"SR_PROBE_STARTUP_CONVERSION_DELAY_MS", delay_text)) return 2;
        } else if (wcscmp(argv[i], L"--expect-drain-timeout") == 0 &&
                   !expect_drain_timeout) {
            expect_drain_timeout = true;
        } else if (wcscmp(argv[i], L"--expect-startup-failure") == 0 &&
                   !expect_startup_failure) {
            expect_startup_failure = true;
        } else if (wcscmp(argv[i], L"--same-controller-second-session") == 0 &&
                   !same_controller_second_session) {
            same_controller_second_session = true;
        } else if (wcscmp(argv[i], L"--external-workload") == 0 && !external_workload) {
            external_workload = true;
        } else if (wcscmp(argv[i], L"--workload-start-signal") == 0 && i + 1 < argc && workload_start_signal.empty()) {
            workload_start_signal = argv[++i];
        } else if (wcscmp(argv[i], L"--scenario") == 0 && i + 1 < argc) {
            g_scenario = argv[++i];
            if (g_scenario != L"static" && g_scenario != L"fine-text" && g_scenario != L"cursor" && g_scenario != L"scrolling" &&
                g_scenario != L"coding" && g_scenario != L"motion" && g_scenario != L"av-sync") return 2;
        } else if (wcscmp(argv[i], L"--audio-mode") == 0 && !audio_mode_set && i + 1 < argc) {
            const std::wstring mode = argv[++i];
            if (mode == L"both") {
                microphone_enabled = true;
                loopback_enabled = true;
            } else if (mode == L"loopback-only") {
                microphone_enabled = false;
                loopback_enabled = true;
            } else if (mode == L"microphone-only") {
                microphone_enabled = true;
                loopback_enabled = false;
            } else if (mode == L"none") {
                microphone_enabled = false;
                loopback_enabled = false;
            } else {
                std::fwprintf(stderr, L"Invalid audio mode: %ls\n", mode.c_str());
                return 2;
            }
            audio_mode_set = true;
        } else if (wcscmp(argv[i], L"--profile") == 0 && i + 1 < argc) {
            if (swscanf_s(argv[++i], L"%ux%u@%u@%u", &requested_width, &requested_height,
                          &requested_fps, &requested_bitrate) != 4) return 2;
        } else {
            std::fwprintf(stderr, L"Invalid or repeated probe option: %ls\n", argv[i]);
            return 2;
        }
    }
    if ((low_rate && fps_override) || (pause_resume_test && stop_paused_test) ||
        ((pause_resume_test || stop_paused_test) && seconds < 6)) return 2;
    if (requested_width < 320 || requested_width > 7680 || requested_height < 240 || requested_height > 4320 ||
        requested_fps < 1 || requested_fps > 120 || requested_bitrate < 100'000 || requested_bitrate > 100'000'000) return 2;
    g_target_fps = requested_fps;
    if ((pause_resume_test && stop_paused_test) ||
        ((pause_resume_test || stop_paused_test) && seconds < 6) ||
        (external_workload && workload_start_signal.empty()) ||
        (!external_workload && !workload_start_signal.empty())) return 2;
    const BOOL dpi_aware = SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#ifdef SR_LOCAL_RECORDING_PROBE
    wchar_t stall_value[2]{};
    const bool stall_requested =
        GetEnvironmentVariableW(L"SR_PROBE_STALL_AUDIO", stall_value, 2) == 1 &&
        stall_value[0] == L'1';
#else
    const bool stall_requested = false;
#endif
    if (expect_drain_timeout &&
        (!stall_requested || sr::probe_audio_stall_duration_ms() < 18'000)) {
        std::fwprintf(stderr,
            L"--expect-drain-timeout requires probe audio stall injection of at least 18000 ms.\n");
        return 2;
    }
    const bool startup_delay_requested = startup_delay_ms != 0;
#ifdef SR_LOCAL_RECORDING_PROBE
    wchar_t suppress_capture_value[2]{};
    const bool suppress_capture_requested =
        GetEnvironmentVariableW(L"SR_PROBE_SUPPRESS_CAPTURE_FRAMES", suppress_capture_value, 2) == 1 &&
        suppress_capture_value[0] == L'1';
#else
    const bool suppress_capture_requested = false;
#endif
    if (expect_startup_failure != suppress_capture_requested ||
        (expect_startup_failure && (expect_drain_timeout || startup_delay_requested ||
                                    pause_resume_test || stop_paused_test)) ||
        (same_controller_second_session && expect_drain_timeout) ||
        (same_controller_second_session && expect_startup_failure && seconds < 21)) {
        std::fwprintf(stderr,
            L"--expect-startup-failure requires SR_PROBE_SUPPRESS_CAPTURE_FRAMES=1 "
            L"and excludes drain-timeout, startup-delay and pause scenarios; "
            L"failure recovery needs at least 21 seconds.\n");
        return 2;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 3;
    QueryPerformanceFrequency(&g_qpc_frequency);
    g_workload_started = GetTickCount64();
    g_last_invalidate = g_workload_started;
    const int screen_width = GetSystemMetrics(SM_CXSCREEN);
    const int screen_height = GetSystemMetrics(SM_CYSCREEN);
    HWND window = nullptr;
    if (!external_workload) {
        WNDCLASSW cls{};
        cls.lpfnWndProc = probe_window;
        cls.hInstance = GetModuleHandleW(nullptr);
        cls.lpszClassName = L"ScreenRecorderLocalProbe";
        cls.hCursor = LoadCursor(nullptr, IDC_ARROW);
        if (!RegisterClassW(&cls)) return 4;
        window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE,
                                 cls.lpszClassName, L"M0 deterministic recording workload",
                                 WS_POPUP | WS_VISIBLE, 0, 0, screen_width, screen_height,
                                 nullptr, nullptr, cls.hInstance, nullptr);
        if (!window) return 5;
        SetTimer(window, 1, (std::max)(1u, 1000u / g_target_fps), nullptr);
    }
    std::atomic<bool> stop_requested{false};
    int result = 0;
    {
        sr::StorageManager storage;
        sr::SessionController controller;
        if (!storage.setOutputDirectory(argv[1]) ||
            !controller.initialize(&storage, nullptr,
                [](const std::wstring& error) { std::fwprintf(stderr, L"Error: %ls\n", error.c_str()); },
                [&stop_requested]() { stop_requested.store(true); })) return 6;
        if (!controller.set_audio_sources_enabled(microphone_enabled, loopback_enabled)) return 6;
        sr::EncoderProfile profile{};
        profile.width = requested_width; profile.height = requested_height;
        profile.fps = requested_fps; profile.bitrate_bps = requested_bitrate;
        if (low_rate) {
            profile.width = 640; profile.height = 360;
            profile.fps = 15; profile.bitrate_bps = 1'000'000;
        }
        controller.set_encoder_profile(profile, !low_rate);
        if (!controller.start()) return 7;
        std::fwprintf(stdout, L"Recording: %ls\n", controller.output_path().c_str());
        std::fwprintf(stdout, L"event=benchmark_workload scenario=%ls external=%u profile=%ux%u@%u@%u display_pixels=%dx%d per_monitor_dpi_aware=%u qpc_frequency=%lld\n",
            g_scenario.c_str(), external_workload ? 1u : 0u, profile.width, profile.height, profile.fps, profile.bitrate_bps,
        screen_width, screen_height, dpi_aware ? 1u : 0u, g_qpc_frequency.QuadPart);
        std::fflush(stdout);
        if (external_workload) {
            HANDLE signal = CreateFileW(workload_start_signal.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (signal == INVALID_HANDLE_VALUE) { controller.stop(); return 12; }
            CloseHandle(signal);
            std::fwprintf(stdout, L"event=benchmark_workload_start_signal path_written=1\n");
            std::fflush(stdout);
        }
        const ULONGLONG test_started = GetTickCount64();
        const ULONGLONG deadline = test_started + static_cast<ULONGLONG>(seconds) * 1000;
        ULONGLONG pause_started = 0;
        bool did_pause = false;
        bool did_resume = false;
        bool resume_attempted = false;
        bool stop_while_paused = false;
        bool quit = false;
        while (!quit && !stop_requested.load() && GetTickCount64() < deadline) {
            const ULONGLONG now = GetTickCount64();
            const ULONGLONG elapsed = now - test_started;
            if (pause_resume_test && !did_pause && elapsed >=
                static_cast<ULONGLONG>(seconds) * 1000 / 3) {
                did_pause = controller.pause();
                pause_started = now;
                std::fwprintf(stdout, L"Pause test: paused=%u\n", did_pause ? 1u : 0u);
            }
            if (pause_resume_test && did_pause && !resume_attempted && now - pause_started >= 3000) {
                resume_attempted = true;
                did_resume = controller.resume();
                std::fwprintf(stdout, L"Pause test: resumed=%u\n", did_resume ? 1u : 0u);
            }
            if (stop_paused_test && elapsed >=
                static_cast<ULONGLONG>(seconds) * 2 * 1000 / 3) {
                stop_while_paused = controller.pause();
                std::fwprintf(stdout, L"Stop-paused test: paused=%u; requesting stop\n",
                              stop_while_paused ? 1u : 0u);
                break;
            }
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) { quit = true; break; }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            Sleep(10);
        }
        if ((pause_resume_test && (!did_pause || !did_resume)) ||
            (stop_paused_test && !stop_while_paused)) {
            std::fwprintf(stderr, L"FAIL: requested pause scenario did not complete.\n");
            result = 11;
        }
        if (!controller.stop()) result = 8;
        wchar_t wait_asr[8]{};
        const DWORD wait_asr_length = GetEnvironmentVariableW(
            L"SR_PROBE_WAIT_FOR_TRANSCRIPTION", wait_asr,
            static_cast<DWORD>(std::size(wait_asr)));
        if (wait_asr_length == 1 && wait_asr[0] == L'1') {
            const bool finished = controller.wait_for_transcription(std::chrono::minutes(5));
            std::fwprintf(stdout, L"event=probe_transcription_wait completed=%u\n",
                          finished ? 1u : 0u);
            if (!finished) result = 13;
        }
        const auto outcome = controller.last_recording_outcome();
        const auto expected = expect_drain_timeout
            ? sr::RecordingOutcome::FailedPartialKept
            : expect_startup_failure ? sr::RecordingOutcome::FailedPartialKept
            : stall_requested ? sr::RecordingOutcome::Incomplete
                              : sr::RecordingOutcome::Complete;
        if (outcome != expected) {
            std::fwprintf(stderr, L"FAIL: expected recording outcome %ls, got %ls.\n",
                          sr::recording_outcome_name(expected),
                          sr::recording_outcome_name(outcome));
            result = 10;
        }
        if (stall_requested && !sr::probe_audio_stall_was_triggered()) {
            std::fwprintf(stderr, L"FAIL: requested audio writer stall was not triggered.\n");
            result = 9;
        }
        if (startup_delay_requested &&
            !sr::probe_startup_conversion_delay_was_triggered()) {
            std::fwprintf(stderr, L"FAIL: requested startup conversion delay was not triggered.\n");
            result = 12;
        }
        if (expect_startup_failure) {
            const auto diagnostics_path = sr::SessionDiagnostics::path_for_output(
                controller.output_path());
            std::ifstream diagnostics{std::filesystem::path(diagnostics_path), std::ios::binary};
            std::string line;
            bool initial_video_timeout_seen = false;
            bool audio_queue_loss_seen = false;
            uint64_t request_to_watchdog_ms = 0;
            uint64_t monitor_elapsed_ms = 0;
            uint64_t active_session_elapsed_ms = 0;
            uint64_t timeout_active_ms = 0;
            uint64_t audio_drops = 0;
            while (std::getline(diagnostics, line)) {
                if (line.find("event=recording_loss stage=watchdog_initial_video_timeout") !=
                    std::string::npos) {
                    initial_video_timeout_seen =
                        parse_unsigned_field(line, "request_to_watchdog_ms", request_to_watchdog_ms) &&
                        parse_unsigned_field(line, "monitor_elapsed_ms", monitor_elapsed_ms) &&
                        parse_unsigned_field(line, "active_session_elapsed_ms", active_session_elapsed_ms) &&
                        parse_unsigned_field(line, "timeout_active_ms", timeout_active_ms);
                } else if (line.find("event=recording_loss stage=watchdog_audio_queue_loss") !=
                           std::string::npos) {
                    audio_queue_loss_seen = parse_unsigned_field(line, "audio_drops", audio_drops);
                }
            }
            const uint64_t suppressed = sr::probe_suppressed_capture_frames();
            auto partial_path = std::filesystem::path(controller.output_path());
            partial_path.replace_extension(L".partial.mp4");
            const bool partial_exists = std::filesystem::exists(partial_path);
            std::fwprintf(stdout,
                L"event=probe_startup_failure suppressed_capture_callbacks=%llu "
                L"initial_video_timeout_seen=%u audio_queue_loss_seen=%u audio_drops=%llu "
                L"request_to_watchdog_ms=%llu monitor_elapsed_ms=%llu active_session_elapsed_ms=%llu "
                L"timeout_active_ms=%llu partial_exists=%u diagnostics=%ls\n",
                static_cast<unsigned long long>(suppressed), initial_video_timeout_seen ? 1u : 0u,
                audio_queue_loss_seen ? 1u : 0u, static_cast<unsigned long long>(audio_drops),
                static_cast<unsigned long long>(request_to_watchdog_ms),
                static_cast<unsigned long long>(monitor_elapsed_ms),
                static_cast<unsigned long long>(active_session_elapsed_ms),
                static_cast<unsigned long long>(timeout_active_ms), partial_exists ? 1u : 0u,
                diagnostics_path.c_str());
            const bool initial_timeout_timing_valid = initial_video_timeout_seen &&
                timeout_active_ms == 20'000 && active_session_elapsed_ms >= timeout_active_ms &&
                monitor_elapsed_ms != 0 && request_to_watchdog_ms >= monitor_elapsed_ms;
            if (suppressed == 0 || (!initial_timeout_timing_valid &&
                                    !(audio_queue_loss_seen && audio_drops > 0)) ||
                !partial_exists) {
                std::fwprintf(stderr,
                    L"FAIL: expected startup watchdog or audio-queue failure, suppressed WGC frames, "
                    L"and a preserved partial.\n");
                result = 13;
            }
        }
        if (expect_drain_timeout) {
            const auto diagnostics_path = sr::SessionDiagnostics::path_for_output(
                controller.output_path());
            std::ifstream diagnostics{std::filesystem::path(diagnostics_path), std::ios::binary};
            std::string line;
            bool drain_timeout_seen = false;
            bool final_event_seen = false;
            uint64_t accepted = 0;
            uint64_t written = 0;
            uint64_t discarded = 0;
            uint64_t video_written = 0;
            uint64_t audio_written = 0;
            while (std::getline(diagnostics, line)) {
                if (line.find("writer_drain_timed_out=1") != std::string::npos) {
                    drain_timeout_seen = true;
                }
                if (line.find("event=writer_final") != std::string::npos) {
                    final_event_seen = parse_unsigned_field(line, "accepted", accepted) &&
                        parse_unsigned_field(line, "written", written) &&
                        parse_unsigned_field(line, "discarded", discarded) &&
                        parse_unsigned_field(line, "video_written", video_written) &&
                        parse_unsigned_field(line, "audio_written", audio_written);
                }
            }
            const bool reconciled = final_event_seen && written <= accepted &&
                discarded == accepted - written &&
                video_written <= (std::numeric_limits<uint64_t>::max)() - audio_written &&
                written == video_written + audio_written && video_written > 0;
            if (!drain_timeout_seen || !reconciled) {
                std::fwprintf(stderr,
                    L"FAIL: expected writer drain timeout and exact packet accounting "
                    L"accepted=written+discarded, written=video+audio, video_written>0 "
                    L"in %ls (accepted=%llu written=%llu discarded=%llu "
                    L"video_written=%llu audio_written=%llu)\n",
                    diagnostics_path.c_str(),
                    static_cast<unsigned long long>(accepted),
                    static_cast<unsigned long long>(written),
                    static_cast<unsigned long long>(discarded),
                    static_cast<unsigned long long>(video_written),
                    static_cast<unsigned long long>(audio_written));
                result = 13;
            }

            std::wstring partial_path = controller.output_path();
            constexpr wchar_t final_extension[] = L".mp4";
            const size_t extension_position = partial_path.rfind(final_extension);
            if (extension_position == std::wstring::npos ||
                extension_position + std::size(final_extension) - 1 != partial_path.size()) {
                std::fwprintf(stderr, L"FAIL: could not derive partial media path from %ls\n",
                              controller.output_path().c_str());
                result = 14;
            } else {
                partial_path.replace(extension_position, std::size(final_extension) - 1,
                                     L".partial.mp4");
                if (!verify_partial_media(partial_path)) result = 15;
            }
        }
        if (same_controller_second_session) {
            const std::wstring first_session_path = controller.output_path();
            const auto first_session_outcome = controller.last_recording_outcome();
            const bool first_outcome_valid = expect_startup_failure
                ? first_session_outcome == sr::RecordingOutcome::FailedPartialKept
                : first_session_outcome == sr::RecordingOutcome::Complete;
            std::fwprintf(stdout,
                L"event=same_controller_session index=1 outcome=%ls path=%ls\n",
                sr::recording_outcome_name(first_session_outcome), first_session_path.c_str());
            if (!first_outcome_valid) {
                std::fwprintf(stderr, L"FAIL: first session outcome was not as expected for recovery.\n");
                result = 16;
            }
            if (expect_startup_failure && !SetEnvironmentVariableW(
                    L"SR_PROBE_SUPPRESS_CAPTURE_FRAMES", nullptr)) {
                std::fwprintf(stderr, L"FAIL: could not disable first-session capture suppression.\n");
                result = 17;
            }

            stop_requested.store(false, std::memory_order_release);
            if (!controller.start()) {
                std::fwprintf(stderr, L"FAIL: same-controller second session did not start.\n");
                result = 18;
            } else {
                const std::wstring second_session_path = controller.output_path();
                std::fwprintf(stdout, L"event=same_controller_session index=2 state=started path=%ls\n",
                              second_session_path.c_str());
                const ULONGLONG second_deadline = GetTickCount64() +
                    static_cast<ULONGLONG>(seconds) * 1000;
                bool second_quit = false;
                while (!second_quit && !stop_requested.load(std::memory_order_acquire) &&
                       GetTickCount64() < second_deadline) {
                    MSG msg{};
                    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                        if (msg.message == WM_QUIT) { second_quit = true; break; }
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                    }
                    Sleep(10);
                }
                if (!controller.stop()) {
                    std::fwprintf(stderr, L"FAIL: same-controller second session did not stop.\n");
                    result = 19;
                }
                const auto second_outcome = controller.last_recording_outcome();
                const auto second_diagnostics = sr::SessionDiagnostics::path_for_output(
                    controller.output_path());
                const bool diagnostics_present = std::filesystem::exists(
                    std::filesystem::path(second_diagnostics));
                const bool media_present = std::filesystem::exists(
                    std::filesystem::path(second_session_path));
                std::fwprintf(stdout,
                    L"event=same_controller_session index=2 outcome=%ls media_present=%u diagnostics_present=%u path=%ls\n",
                    sr::recording_outcome_name(second_outcome), media_present ? 1u : 0u,
                    diagnostics_present ? 1u : 0u, second_session_path.c_str());
                if (second_outcome != sr::RecordingOutcome::Complete || !media_present ||
                    !diagnostics_present ||
                    second_session_path == first_session_path) {
                    std::fwprintf(stderr,
                        L"FAIL: second same-controller session did not independently complete.\n");
                    result = 20;
                }
            }
        }
        std::fwprintf(stdout,
                      L"Stopped; outcome=%ls startup_delay_ms=%u startup_delay_triggered=%u "
                      L"expected_drain_timeout=%u "
                      L"captured=%u encoded=%u dropped=%u audio_packets=%u\n",
                      sr::recording_outcome_name(outcome),
                      startup_delay_ms,
                      sr::probe_startup_conversion_delay_was_triggered() ? 1u : 0u,
                      expect_drain_timeout ? 1u : 0u,
                      controller.frames_captured(), controller.frames_encoded(),
                      controller.frames_dropped(), controller.audio_packets_written());
        std::fwprintf(stdout, L"event=benchmark_workload_summary scenario=%ls external=%u paints=%llu paint_cpu_ms=%.3f paint_wall_ms=%.3f paint_cpu_status=%ls elapsed_ms=%llu\n",
            g_scenario.c_str(), external_workload ? 1u : 0u, static_cast<unsigned long long>(g_paint_count),
            static_cast<double>(g_paint_cpu_100ns) / 10000.0,
            g_qpc_frequency.QuadPart > 0 ? 1000.0 * static_cast<double>(g_paint_qpc_ticks) / static_cast<double>(g_qpc_frequency.QuadPart) : 0.0,
            g_paint_count >= 10 ? L"quantized_sample_count_ok" : L"insufficient_samples_for_cpu_timing",
            static_cast<unsigned long long>(GetTickCount64() - g_workload_started));
    }
    if (window) DestroyWindow(window);
    MFShutdown();
    CoUninitialize();
    return result;
}
