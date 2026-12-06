#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include <windows.h>

namespace sr {

enum class PipelineWakeSource : std::size_t {
    CaptureFrame,
    MicrophoneAudio,
    LoopbackAudio,
    EncoderOutput,
    EncoderInputCapacity,
    EncoderFailure,
    Lifecycle,
    Count
};

// Shared wakeup for the recording consumer. Callers snapshot generation before
// inspecting queues, then wait for a change; this closes the check/sleep race.
class PipelineWakeSignal {
public:
#if defined(SR_PIPELINE_WAKE_TEST_HOOKS)
    bool waiter_active_for_test() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return waiter_active_;
    }
    explicit PipelineWakeSignal(bool simulate_timer_creation_failure = false) {
        notification_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!notification_event_) notification_event_create_error_ = GetLastError();
        if (!simulate_timer_creation_failure) {
            high_resolution_timer_ = CreateWaitableTimerExW(
                nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (!high_resolution_timer_) timer_create_error_ = GetLastError();
        } else {
            timer_create_error_ = ERROR_NOT_SUPPORTED;
        }
        high_resolution_available_ = notification_event_ != nullptr && high_resolution_timer_ != nullptr;
    }
#else
    PipelineWakeSignal() {
        notification_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!notification_event_) notification_event_create_error_ = GetLastError();
        high_resolution_timer_ = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!high_resolution_timer_) timer_create_error_ = GetLastError();
        high_resolution_available_ = notification_event_ != nullptr && high_resolution_timer_ != nullptr;
    }
#endif

    ~PipelineWakeSignal() {
        if (high_resolution_timer_) CloseHandle(high_resolution_timer_);
        if (notification_event_) CloseHandle(notification_event_);
    }

    PipelineWakeSignal(const PipelineWakeSignal&) = delete;
    PipelineWakeSignal& operator=(const PipelineWakeSignal&) = delete;

    bool high_resolution_probe_wait_available() const {
        return high_resolution_available_.load(std::memory_order_acquire);
    }

    DWORD timer_creation_error() const { return timer_create_error_; }
    DWORD notification_event_creation_error() const { return notification_event_create_error_; }
    uint64_t notification_signal_failure_count() const {
        return probe_notification_signal_failures_.load(std::memory_order_acquire);
    }
    DWORD last_notification_signal_error() const {
        return probe_last_notification_error_.load(std::memory_order_acquire);
    }

#if defined(SR_PIPELINE_WAKE_TEST_HOOKS)
    void fail_next_timer_arm_for_test() { probe_fail_next_timer_arm_.store(true); }
    void fail_next_wait_for_test() { probe_fail_next_wait_.store(true); }
    void fail_next_timer_cancel_for_test() { probe_fail_next_timer_cancel_.store(true); }
    void fail_next_notification_signal_for_test() {
        probe_fail_next_notification_signal_.store(true);
    }
    void notify_after_timer_selection_for_test() {
        probe_notify_after_timer_selection_.store(true);
    }
    bool signal_stale_notification_for_test() {
        return notification_event_ && SetEvent(notification_event_) != FALSE;
    }
    bool signal_stale_timer_for_test() {
        if (!high_resolution_timer_) return false;
        LARGE_INTEGER due{};
        due.QuadPart = -10'000; // 1 ms relative due time
        if (!SetWaitableTimerEx(high_resolution_timer_, &due, 0,
                                nullptr, nullptr, nullptr, 0)) return false;
        Sleep(5); // Let the one-shot timer signal without consuming it.
        return true;
    }
#endif

    struct ProbeSnapshot {
        uint64_t generation = 0;
        std::array<uint64_t, static_cast<std::size_t>(PipelineWakeSource::Count)> notifications{};
    };

    struct DeadlineWaitResult {
        bool changed = false;
        bool blocked = false;
        bool high_resolution_timer_available_at_entry = false;
        bool high_resolution_timer_available_at_return = false;
        bool used_high_resolution_timer = false;
        bool fallback_used = false;
        DWORD timer_create_error = ERROR_SUCCESS;
        DWORD notification_event_create_error = ERROR_SUCCESS;
        DWORD fallback_error = ERROR_SUCCESS;
        DWORD notification_signal_error = ERROR_SUCCESS;
        DWORD wait_error = ERROR_SUCCESS;
        DWORD timer_cancel_error = ERROR_SUCCESS;
        int64_t wait_entry_qpc = 0;
        int64_t wait_return_qpc = 0;
        uint64_t generation_at_return = 0;
        std::array<uint64_t, static_cast<std::size_t>(PipelineWakeSource::Count)> notifications{};
    };

    ProbeSnapshot probe_snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        ProbeSnapshot result{};
        result.generation = generation_;
        for (std::size_t i = 0; i < notification_counts_.size(); ++i) {
            result.notifications[i] = notification_counts_[i].load(std::memory_order_relaxed);
        }
        return result;
    }

    template <typename Rep, typename Period>
    DeadlineWaitResult wait_for_change_probe(
        const ProbeSnapshot& observed,
        std::chrono::duration<Rep, Period> timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        DeadlineWaitResult result{};
        LARGE_INTEGER entry{};
        QueryPerformanceCounter(&entry);
        result.wait_entry_qpc = entry.QuadPart;
        if (generation_ != observed.generation) {
            result.changed = true;
        } else {
            waiter_active_ = true;
            result.blocked = true;
            result.changed = cv_.wait_for(lock, timeout, [this, &observed]() {
                return generation_ != observed.generation;
            });
            waiter_active_ = false;
        }
        finish_probe_wait(result);
        return result;
    }

    // Use a QPC-domain absolute deadline; do not round the frame interval to
    // milliseconds before arming the one-shot high-resolution timer. This path
    // is shared by the production controller and the manual recording probe.
    DeadlineWaitResult wait_for_change_high_resolution_probe(
        const ProbeSnapshot& observed,
        int64_t deadline_qpc) {
        std::unique_lock<std::mutex> lock(mutex_);
        DeadlineWaitResult result{};
        result.high_resolution_timer_available_at_entry =
            high_resolution_available_.load(std::memory_order_acquire);
        result.timer_create_error = timer_create_error_;
        result.notification_event_create_error = notification_event_create_error_;
        LARGE_INTEGER entry{};
        if (!QueryPerformanceCounter(&entry)) {
            result.wait_error = GetLastError();
        } else {
            result.wait_entry_qpc = entry.QuadPart;
        }
        if (generation_ != observed.generation) {
            result.changed = true;
        } else {
            waiter_active_ = true;
            result.blocked = true;
            if (!high_resolution_available_.load(std::memory_order_acquire)) {
                result.fallback_used = true;
                result.fallback_error = notification_event_create_error_ != ERROR_SUCCESS
                    ? notification_event_create_error_
                    : (timer_create_error_ != ERROR_SUCCESS ? timer_create_error_
                        : high_resolution_disable_error_.load(std::memory_order_acquire));
                result.changed = wait_cv_until_qpc_deadline(lock, observed, deadline_qpc, result);
            } else {
                high_resolution_waiter_active_ = true;
                LARGE_INTEGER frequency{};
                LARGE_INTEGER now{};
                if (deadline_qpc <= 0 || !QueryPerformanceFrequency(&frequency) ||
                    !QueryPerformanceCounter(&now)) {
                    result.wait_error = result.wait_error == ERROR_SUCCESS
                        ? (deadline_qpc <= 0 ? ERROR_INVALID_PARAMETER : GetLastError())
                        : result.wait_error;
                    high_resolution_available_ = false;
                    high_resolution_waiter_active_ = false;
                    result.fallback_used = true;
                    result.fallback_error = result.wait_error;
                    result.changed = wait_cv_until_qpc_deadline(lock, observed, deadline_qpc, result);
                } else if (now.QuadPart >= deadline_qpc) {
                    result.changed = generation_ != observed.generation;
                } else {
                    const uint64_t signal_failures_at_entry =
                        probe_notification_signal_failures_.load(std::memory_order_acquire);

                    // Drain stale auto-reset event/timer signals before rearming.
                    const DWORD stale_event = WaitForSingleObject(notification_event_, 0);
                    const DWORD stale_timer = WaitForSingleObject(high_resolution_timer_, 0);
                    if (stale_event == WAIT_FAILED || stale_timer == WAIT_FAILED) {
                        result.wait_error = GetLastError();
                        high_resolution_available_ = false;
                        high_resolution_waiter_active_ = false;
                        result.fallback_used = true;
                        result.fallback_error = result.wait_error;
                        result.changed = wait_cv_until_qpc_deadline(lock, observed, deadline_qpc, result);
                    } else {
                        LARGE_INTEGER arm_now{};
                        if (!QueryPerformanceCounter(&arm_now)) {
                            result.wait_error = GetLastError();
                            high_resolution_available_ = false;
                            high_resolution_waiter_active_ = false;
                            result.fallback_used = true;
                            result.fallback_error = result.wait_error;
                            result.changed = wait_cv_until_qpc_deadline(lock, observed, deadline_qpc, result);
                        } else if (arm_now.QuadPart >= deadline_qpc) {
                            result.changed = generation_ != observed.generation;
                        } else {
                            const long double remaining_ticks =
                                static_cast<long double>(deadline_qpc - arm_now.QuadPart);
                            const long double due_100ns = remaining_ticks * 10'000'000.0L /
                                static_cast<long double>(frequency.QuadPart);
                            LARGE_INTEGER due{};
                            due.QuadPart = -static_cast<LONGLONG>((std::max)(1.0L, std::ceil(due_100ns)));
#if defined(SR_PIPELINE_WAKE_TEST_HOOKS)
                            const bool inject_arm_failure = probe_fail_next_timer_arm_.exchange(false);
                            const BOOL armed = !inject_arm_failure && SetWaitableTimerEx(
                                high_resolution_timer_, &due, 0, nullptr, nullptr, nullptr, 0);
#else
                            const BOOL armed = SetWaitableTimerEx(
                                high_resolution_timer_, &due, 0, nullptr, nullptr, nullptr, 0);
#endif
                            if (!armed) {
#if defined(SR_PIPELINE_WAKE_TEST_HOOKS)
                                result.wait_error = inject_arm_failure ? ERROR_INVALID_FUNCTION : GetLastError();
#else
                                result.wait_error = GetLastError();
#endif
                                high_resolution_available_ = false;
                                high_resolution_waiter_active_ = false;
                                result.fallback_used = true;
                                result.fallback_error = result.wait_error;
                                result.changed = wait_cv_until_qpc_deadline(lock, observed, deadline_qpc, result);
                            } else {
                                result.used_high_resolution_timer = true;
                                lock.unlock();
                                HANDLE handles[] = { notification_event_, high_resolution_timer_ };
                                bool wait_failed = false;
                                for (;;) {
#if defined(SR_PIPELINE_WAKE_TEST_HOOKS)
                                    const bool inject_wait_failure = probe_fail_next_wait_.exchange(false);
#else
                                    constexpr bool inject_wait_failure = false;
#endif
                                    const DWORD wait_result = inject_wait_failure
                                        ? WAIT_FAILED : WaitForMultipleObjects(2, handles, FALSE, INFINITE);
                                    if (wait_result == WAIT_OBJECT_0) {
                                        lock.lock();
                                        result.changed = generation_ != observed.generation;
                                        lock.unlock();
                                        if (result.changed) break;
                                        continue;
                                    }
                                    if (wait_result == WAIT_OBJECT_0 + 1) {
                                        lock.lock();
                                        result.changed = generation_ != observed.generation;
                                        lock.unlock();
#if defined(SR_PIPELINE_WAKE_TEST_HOOKS)
                                        if (probe_notify_after_timer_selection_.exchange(false)) {
                                            notify(PipelineWakeSource::Lifecycle);
                                        }
#endif
                                        break;
                                    }
                                    result.wait_error = inject_wait_failure
                                        ? ERROR_INVALID_FUNCTION : GetLastError();
                                    wait_failed = true;
                                    break;
                                }

                                const bool event_won = result.changed && !wait_failed;
                                if (event_won || wait_failed) {
#if defined(SR_PIPELINE_WAKE_TEST_HOOKS)
                                    const bool cancel_failed = probe_fail_next_timer_cancel_.exchange(false);
                                    const BOOL canceled = !cancel_failed &&
                                        CancelWaitableTimer(high_resolution_timer_);
#else
                                    const BOOL canceled = CancelWaitableTimer(high_resolution_timer_);
                                    const bool cancel_failed = canceled == FALSE;
#endif
                                    const DWORD cancel_error = canceled ? ERROR_SUCCESS
                                        : (cancel_failed ? ERROR_INVALID_FUNCTION : GetLastError());
                                    const DWORD drained = WaitForSingleObject(high_resolution_timer_, 0);
                                    if (!canceled && drained != WAIT_OBJECT_0) {
                                        result.timer_cancel_error = cancel_error;
                                        if (result.wait_error == ERROR_SUCCESS) result.wait_error = cancel_error;
                                        high_resolution_available_ = false;
                                    }
                                    if (drained == WAIT_FAILED) {
                                        result.timer_cancel_error = GetLastError();
                                        if (result.wait_error == ERROR_SUCCESS)
                                            result.wait_error = result.timer_cancel_error;
                                        high_resolution_available_ = false;
                                    }
                                }

                                lock.lock();
                                high_resolution_waiter_active_ = false;
                                if (wait_failed) {
                                    high_resolution_available_ = false;
                                    result.fallback_used = true;
                                    result.fallback_error = result.wait_error;
                                    result.changed = wait_cv_until_qpc_deadline(
                                        lock, observed, deadline_qpc, result);
                                }
                                const uint64_t signal_failures_after_wait =
                                    probe_notification_signal_failures_.load(std::memory_order_acquire);
                                if (signal_failures_after_wait != signal_failures_at_entry) {
                                    result.wait_error = probe_last_notification_error_.load(
                                        std::memory_order_acquire);
                                    result.notification_signal_error = result.wait_error;
                                    high_resolution_available_ = false;
                                    result.changed = generation_ != observed.generation;
                                }
                            }
                        }
                    }
                }
            }
            waiter_active_ = false;
            high_resolution_waiter_active_ = false;
        }
        // Reconcile once more under mutex_: a notification can race timer
        // expiry after WaitForMultipleObjects selects the timer handle.
        result.changed = generation_ != observed.generation;
        result.high_resolution_timer_available_at_return =
            high_resolution_available_.load(std::memory_order_acquire);
        if (!result.high_resolution_timer_available_at_return &&
            result.fallback_error == ERROR_SUCCESS) {
            result.fallback_error = result.notification_signal_error != ERROR_SUCCESS
                ? result.notification_signal_error
                : (result.timer_cancel_error != ERROR_SUCCESS ? result.timer_cancel_error
                    : result.wait_error);
        }
        if (result.fallback_error != ERROR_SUCCESS) {
            high_resolution_disable_error_.store(result.fallback_error, std::memory_order_release);
        }
        finish_probe_wait(result);
        return result;
    }
    uint64_t generation() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return generation_;
    }

    void notify(PipelineWakeSource source = PipelineWakeSource::Lifecycle) {
        const auto index = static_cast<std::size_t>(source);
        bool should_wake = false;
        bool should_signal_timer_waiter = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (index < notification_counts_.size()) {
                notification_counts_[index].fetch_add(1, std::memory_order_relaxed);
            }
            ++generation_;
            should_wake = waiter_active_;
            should_signal_timer_waiter = high_resolution_waiter_active_;
        }
        if (should_wake) cv_.notify_one();
        if (should_signal_timer_waiter && notification_event_) {
#if defined(SR_PIPELINE_WAKE_TEST_HOOKS)
            const bool inject_signal_failure = probe_fail_next_notification_signal_.exchange(false);
#else
            constexpr bool inject_signal_failure = false;
#endif
            if (inject_signal_failure || !SetEvent(notification_event_)) {
                const DWORD error = inject_signal_failure ? ERROR_INVALID_HANDLE : GetLastError();
                probe_last_notification_error_.store(error, std::memory_order_release);
                probe_notification_signal_failures_.fetch_add(1, std::memory_order_acq_rel);
            }
        }
    }

    template <typename Rep, typename Period>
    bool wait_for_change(uint64_t observed,
                         std::chrono::duration<Rep, Period> timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (generation_ != observed) return true;
        waiter_active_ = true;
        const bool changed = cv_.wait_for(lock, timeout, [this, observed]() {
            return generation_ != observed;
        });
        waiter_active_ = false;
        return changed;
    }

    DeadlineWaitResult wait_for_change_until_qpc_deadline(uint64_t observed_generation,
                                                          int64_t deadline_qpc) {
        ProbeSnapshot snapshot{};
        snapshot.generation = observed_generation;
        return wait_for_change_high_resolution_probe(snapshot, deadline_qpc);
    }

    uint64_t notification_count(PipelineWakeSource source) const {
        const auto index = static_cast<std::size_t>(source);
        return index < notification_counts_.size()
            ? notification_counts_[index].load(std::memory_order_relaxed) : 0;
    }

    void reset_notification_counts() {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& count : notification_counts_) count.store(0, std::memory_order_relaxed);
    }

private:
    bool wait_cv_until_qpc_deadline(std::unique_lock<std::mutex>& lock,
                                    const ProbeSnapshot& observed,
                                    int64_t deadline_qpc,
                                    DeadlineWaitResult& result) {
        LARGE_INTEGER frequency{};
        LARGE_INTEGER now{};
        if (deadline_qpc <= 0 || !QueryPerformanceFrequency(&frequency) ||
            !QueryPerformanceCounter(&now)) {
            if (result.wait_error == ERROR_SUCCESS) {
                result.wait_error = deadline_qpc <= 0 ? ERROR_INVALID_PARAMETER : GetLastError();
            }
            return generation_ != observed.generation;
        }
        if (now.QuadPart >= deadline_qpc) return generation_ != observed.generation;
        const long double ns = static_cast<long double>(deadline_qpc - now.QuadPart) *
            1'000'000'000.0L / static_cast<long double>(frequency.QuadPart);
        const auto remaining = std::chrono::nanoseconds(static_cast<int64_t>(std::ceil(ns)));
        return cv_.wait_for(lock, remaining, [this, &observed]() {
            return generation_ != observed.generation;
        });
    }

    void finish_probe_wait(DeadlineWaitResult& result) const {
        LARGE_INTEGER returned{};
        if (QueryPerformanceCounter(&returned)) result.wait_return_qpc = returned.QuadPart;
        result.generation_at_return = generation_;
        for (std::size_t i = 0; i < notification_counts_.size(); ++i) {
            result.notifications[i] = notification_counts_[i].load(std::memory_order_relaxed);
        }
    }

#if defined(SR_PIPELINE_WAKE_TEST_HOOKS)
    mutable std::atomic<bool> probe_fail_next_timer_arm_{false};
    std::atomic<bool> probe_fail_next_wait_{false};
    std::atomic<bool> probe_fail_next_timer_cancel_{false};
    std::atomic<bool> probe_fail_next_notification_signal_{false};
    std::atomic<bool> probe_notify_after_timer_selection_{false};
#endif
    std::atomic<uint64_t> probe_notification_signal_failures_{0};
    std::atomic<DWORD> probe_last_notification_error_{ERROR_SUCCESS};
    HANDLE notification_event_ = nullptr;
    HANDLE high_resolution_timer_ = nullptr;
    DWORD notification_event_create_error_ = ERROR_SUCCESS;
    DWORD timer_create_error_ = ERROR_SUCCESS;
    std::atomic<bool> high_resolution_available_{ false };
    std::atomic<DWORD> high_resolution_disable_error_{ ERROR_SUCCESS };
    bool high_resolution_waiter_active_ = false;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    uint64_t generation_ = 0;
    bool waiter_active_ = false;
    std::array<std::atomic<uint64_t>, static_cast<std::size_t>(PipelineWakeSource::Count)>
        notification_counts_{};
};

} // namespace sr
