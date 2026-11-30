#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

namespace {

enum class WaitKind { ConditionVariable, WaitableTimer, HighResolutionTimer };
std::mutex g_wait_mutex;
std::condition_variable g_wait_cv;

const wchar_t* name(WaitKind kind) {
    switch (kind) {
    case WaitKind::ConditionVariable: return L"condition_variable_ceil_ms";
    case WaitKind::WaitableTimer: return L"waitable_timer";
    case WaitKind::HighResolutionTimer: return L"high_resolution_waitable_timer";
    }
    return L"unknown";
}

uint64_t qpc_now() {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return static_cast<uint64_t>(value.QuadPart);
}

uint64_t qpc_frequency() {
    LARGE_INTEGER value{};
    QueryPerformanceFrequency(&value);
    return static_cast<uint64_t>(value.QuadPart);
}

double quantile_us(const std::vector<double>& sorted, double q) {
    if (sorted.empty()) return 0.0;
    const size_t index = static_cast<size_t>(std::ceil(q * sorted.size())) - 1;
    return sorted[std::min(index, sorted.size() - 1)];
}

uint64_t thread_cpu_100ns() {
    FILETIME creation{}, exit{}, kernel{}, user{};
    if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user)) return 0;
    ULARGE_INTEGER k{}, u{};
    k.LowPart = kernel.dwLowDateTime; k.HighPart = kernel.dwHighDateTime;
    u.LowPart = user.dwLowDateTime; u.HighPart = user.dwHighDateTime;
    return k.QuadPart + u.QuadPart;
}

bool wait_until(WaitKind kind, HANDLE timer, uint64_t deadline, uint64_t frequency) {
    for (;;) {
        const uint64_t now = qpc_now();
        if (now >= deadline) return true;
        const uint64_t remaining = deadline - now;
        if (kind == WaitKind::ConditionVariable) {
            const double ms = std::ceil((static_cast<double>(remaining) * 1000.0) / frequency);
            const auto duration = std::chrono::milliseconds(static_cast<int64_t>((std::max)(1.0, ms)));
            std::unique_lock<std::mutex> lock(g_wait_mutex);
            g_wait_cv.wait_for(lock, duration);
            continue;
        }

        // A relative due time is recomputed from the absolute QPC deadline on
        // every arm, so rounding or an early wake cannot accumulate drift.
        const double ticks100ns = std::ceil((static_cast<double>(remaining) * 10000000.0) / frequency);
        const LONGLONG due = -static_cast<LONGLONG>((std::max)(1.0, ticks100ns));
        if (!SetWaitableTimerEx(timer, reinterpret_cast<const LARGE_INTEGER*>(&due), 0,
                nullptr, nullptr, nullptr, 0)) return false;
        const DWORD result = WaitForSingleObject(timer, INFINITE);
        if (result != WAIT_OBJECT_0) return false;
    }
}

int run(WaitKind kind, int fps, int seconds, int repetition) {
    const uint64_t frequency = qpc_frequency();
    HANDLE timer = nullptr;
    if (kind != WaitKind::ConditionVariable) {
        const DWORD flags = kind == WaitKind::HighResolutionTimer ? 0x00000002u : 0u;
        timer = CreateWaitableTimerExW(nullptr, nullptr, flags, TIMER_ALL_ACCESS);
        if (!timer) {
            std::wcerr << L"timer_create_failed kind=" << name(kind)
                       << L" win32_error=" << GetLastError() << L"\n";
            return 2;
        }
    }

    const uint64_t start = qpc_now() + frequency / 4;
    std::vector<double> lateness;
    lateness.reserve(static_cast<size_t>(fps) * seconds);
    uint64_t missed = 0;
    uint64_t completed = 0;
    const uint64_t cpu_start = thread_cpu_100ns();

    for (uint64_t slot = 1; slot <= static_cast<uint64_t>(fps) * seconds;) {
        const uint64_t deadline = start + (slot * frequency) / static_cast<uint64_t>(fps);
        if (!wait_until(kind, timer, deadline, frequency)) {
            std::wcerr << L"wait_failed kind=" << name(kind) << L" win32_error=" << GetLastError() << L"\n";
            if (timer) CloseHandle(timer);
            return 3;
        }
        const uint64_t now = qpc_now();
        const double late_us = (static_cast<double>(now) - static_cast<double>(deadline)) * 1000000.0 / frequency;
        lateness.push_back(late_us);
        ++completed;
        const uint64_t elapsed_ticks = now - deadline;
        const uint64_t skipped = (elapsed_ticks * static_cast<uint64_t>(fps)) / frequency;
        if (skipped > 0) {
            missed += skipped;
            slot += skipped + 1;
        } else {
            ++slot;
        }
    }

    const uint64_t cpu_end = thread_cpu_100ns();
    if (timer) {
        CancelWaitableTimer(timer);
        CloseHandle(timer);
    }
    std::sort(lateness.begin(), lateness.end());
    const double cpu_seconds = static_cast<double>(cpu_end - cpu_start) / 10000000.0;
    std::wcout << L"{\"kind\":\"" << name(kind) << L"\",\"fps\":" << fps
               << L",\"seconds\":" << seconds << L",\"repetition\":" << repetition
               << L",\"completed_deadlines\":" << completed
               << L",\"missed_intervals\":" << missed
               << L",\"wake_late_us_p50\":" << quantile_us(lateness, .50)
               << L",\"wake_late_us_p95\":" << quantile_us(lateness, .95)
               << L",\"wake_late_us_p99\":" << quantile_us(lateness, .99)
               << L",\"wake_late_us_max\":" << (lateness.empty() ? 0.0 : lateness.back())
               << L",\"thread_cpu_seconds\":" << cpu_seconds
               << L",\"thread_cpu_per_wall_percent\":" << (100.0 * cpu_seconds / seconds)
               << L"}\n";
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 5) {
        std::wcerr << L"Usage: scheduler_wait_probe.exe <cv|timer|highres> <fps:15|30|60> <seconds> <repetition>\n";
        return 64;
    }
    const std::wstring mode = argv[1];
    const int fps = _wtoi(argv[2]);
    const int seconds = _wtoi(argv[3]);
    const int repetition = _wtoi(argv[4]);
    if ((fps != 15 && fps != 30 && fps != 60) || seconds < 1 || seconds > 120 || repetition < 1) {
        std::wcerr << L"invalid_arguments\n";
        return 64;
    }
    WaitKind kind;
    if (mode == L"cv") kind = WaitKind::ConditionVariable;
    else if (mode == L"timer") kind = WaitKind::WaitableTimer;
    else if (mode == L"highres") kind = WaitKind::HighResolutionTimer;
    else {
        std::wcerr << L"unknown_mode\n";
        return 64;
    }
    return run(kind, fps, seconds, repetition);
}
