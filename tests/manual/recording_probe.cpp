// Local, opt-in end-to-end probe. Writes only to the directory supplied by the
// caller. The animated window makes capture progression visible in the MP4.
#include <windows.h>
#include <mfapi.h>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <charconv>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <vector>
#include "controller/session_controller.h"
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

static LRESULT CALLBACK probe_window(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_TIMER:
        InvalidateRect(window, nullptr, TRUE);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(window, &ps);
        RECT bounds{};
        GetClientRect(window, &bounds);
        FillRect(dc, &bounds, reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1));
        wchar_t text[128]{};
        swprintf_s(text, L"Screen recorder local diagnostic: %llu ms", GetTickCount64());
        TextOutW(dc, 20, 20, text, static_cast<int>(wcslen(text)));
        const int x = 20 + static_cast<int>((GetTickCount64() / 10) % 400);
        RECT marker{x, 70, x + 60, 130};
        FillRect(dc, &marker, reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        EndPaint(window, &ps);
        return 0;
    }
    case WM_CLOSE:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(window, message, wparam, lparam);
    }
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 3 || argc > 10) {
        std::fwprintf(stderr,
            L"Usage: recording_probe OUTPUT_DIRECTORY SECONDS [15] "
            L"[--pause-resume|--stop-paused] [--fps 30|60] "
            L"[--startup-delay-ms 1..1000] [--expect-drain-timeout]\n");
        return 2;
    }
    const int seconds = _wtoi(argv[2]);
    if (seconds < 1 || seconds > 3600) return 2;
    bool low_rate = false;
    bool pause_resume_test = false;
    bool stop_paused_test = false;
    bool fps_override = false;
    bool expect_drain_timeout = false;
    uint32_t requested_fps = 60;
    uint32_t startup_delay_ms = 0;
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
        } else {
            std::fwprintf(stderr, L"Invalid or repeated probe option: %ls\n", argv[i]);
            return 2;
        }
    }
    if ((low_rate && fps_override) || (pause_resume_test && stop_paused_test) ||
        ((pause_resume_test || stop_paused_test) && seconds < 6)) return 2;
#ifdef SR_LOCAL_RECORDING_PROBE
    wchar_t stall_value[2]{};
    const bool stall_requested =
        GetEnvironmentVariableW(L"SR_PROBE_STALL_AUDIO", stall_value, 2) == 1 &&
        stall_value[0] == L'1';
#else
    const bool stall_requested = false;
#endif
    if (expect_drain_timeout &&
        (!stall_requested || sr::probe_audio_stall_duration_ms() < 25'000)) {
        std::fwprintf(stderr,
            L"--expect-drain-timeout requires probe audio stall injection of at least 25000 ms.\n");
        return 2;
    }
    const bool startup_delay_requested = startup_delay_ms != 0;
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 3;
    WNDCLASSW cls{};
    cls.lpfnWndProc = probe_window;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpszClassName = L"ScreenRecorderLocalProbe";
    cls.hCursor = LoadCursor(nullptr, IDC_ARROW);
    if (!RegisterClassW(&cls)) return 4;
    HWND window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE,
                                  cls.lpszClassName, L"Screen recorder local diagnostic",
                                  WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, 640, 240,
                                  nullptr, nullptr, cls.hInstance, nullptr);
    if (!window) return 5;
    SetTimer(window, 1, 16, nullptr);
    std::atomic<bool> stop_requested{false};
    int result = 0;
    {
        sr::StorageManager storage;
        sr::SessionController controller;
        if (!storage.setOutputDirectory(argv[1]) ||
            !controller.initialize(&storage, nullptr,
                [](const std::wstring& error) { std::fwprintf(stderr, L"Error: %ls\n", error.c_str()); },
                [&stop_requested]() { stop_requested.store(true); })) return 6;
        sr::EncoderProfile profile{};
        profile.width = 1920; profile.height = 1080;
        profile.fps = requested_fps; profile.bitrate_bps = 10'000'000;
        if (low_rate) {
            profile.width = 640; profile.height = 360;
            profile.fps = 15; profile.bitrate_bps = 1'000'000;
        }
        controller.set_encoder_profile(profile, !low_rate);
        if (!controller.start()) return 7;
        std::fwprintf(stdout, L"Recording: %ls\n", controller.output_path().c_str());
        std::fflush(stdout);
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
        const auto outcome = controller.last_recording_outcome();
        const auto expected = expect_drain_timeout
            ? sr::RecordingOutcome::FailedPartialKept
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
    }
    DestroyWindow(window);
    MFShutdown();
    CoUninitialize();
    return result;
}
