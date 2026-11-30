#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <array>
#include <mutex>
#include <memory>
#if defined(SR_LOCAL_RECORDING_PROBE)
#include <windows.h>
#endif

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
#if defined(SR_LOCAL_RECORDING_PROBE)
    PipelineWakeSignal() {
        probe_notification_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        probe_high_resolution_timer_ = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        probe_high_resolution_available_ =
            probe_notification_event_ != nullptr && probe_high_resolution_timer_ != nullptr;
    }

    ~PipelineWakeSignal() {
        if (probe_high_resolution_timer_) CloseHandle(probe_high_resolution_timer_);
        if (probe_notification_event_) CloseHandle(probe_notification_event_);
    }

    bool high_resolution_probe_wait_available() const {
        return probe_high_resolution_available_;
    }

    struct ProbeSnapshot {
        uint64_t generation = 0;
        std::array<uint64_t, static_cast<std::size_t>(PipelineWakeSource::Count)> notifications{};
    };

    struct ProbeWaitResult {
        bool changed = false;
        bool blocked = false;
        DWORD wait_error = ERROR_SUCCESS;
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
    ProbeWaitResult wait_for_change_probe(
        const ProbeSnapshot& observed,
        std::chrono::duration<Rep, Period> timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        ProbeWaitResult result{};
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
        LARGE_INTEGER returned{};
        QueryPerformanceCounter(&returned);
        result.wait_return_qpc = returned.QuadPart;
        result.generation_at_return = generation_;
        for (std::size_t i = 0; i < notification_counts_.size(); ++i) {
            result.notifications[i] = notification_counts_[i].load(std::memory_order_relaxed);
        }
        return result;
    }

    template <typename Rep, typename Period>
    ProbeWaitResult wait_for_change_high_resolution_probe(
        const ProbeSnapshot& observed,
        std::chrono::duration<Rep, Period> timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        ProbeWaitResult result{};
        LARGE_INTEGER entry{};
        QueryPerformanceCounter(&entry);
        result.wait_entry_qpc = entry.QuadPart;
        if (generation_ != observed.generation) {
            result.changed = true;
        } else if (!probe_high_resolution_available_) {
            result.blocked = true;
            result.changed = cv_.wait_for(lock, timeout, [this, &observed]() {
                return generation_ != observed.generation;
            });
        } else {
            waiter_active_ = true;
            result.blocked = true;
            const auto timeout_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(timeout).count();
            const long double due_100ns = static_cast<long double>(timeout_ns) / 100.0L;
            const LONGLONG due_value = -static_cast<LONGLONG>((std::max)(1.0L, std::ceil(due_100ns)));
            LARGE_INTEGER due{};
            due.QuadPart = due_value;
            if (SetWaitableTimerEx(probe_high_resolution_timer_, &due, 0, nullptr, nullptr, nullptr, 0)) {
                lock.unlock();
                HANDLE handles[] = { probe_notification_event_, probe_high_resolution_timer_ };
                bool wait_failed = false;
                for (;;) {
                    const DWORD wait_result = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
                    if (wait_result == WAIT_OBJECT_0) {
                        lock.lock();
                        result.changed = generation_ != observed.generation;
                        lock.unlock();
                        if (result.changed) break;
                        continue; // Ignore stale auto-reset notifications.
                    }
                    if (wait_result == WAIT_OBJECT_0 + 1) {
                        lock.lock();
                        result.changed = generation_ != observed.generation;
                        lock.unlock();
                    } else {
                        result.wait_error = GetLastError();
                        wait_failed = true;
                    }
                    break;
                }
                lock.lock();
                CancelWaitableTimer(probe_high_resolution_timer_);
                if (wait_failed) {
                    probe_high_resolution_available_ = false;
                    result.changed = cv_.wait_for(lock, timeout, [this, &observed]() {
                        return generation_ != observed.generation;
                    });
                }
            } else {
                result.wait_error = GetLastError();
                probe_high_resolution_available_ = false;
                result.changed = cv_.wait_for(lock, timeout, [this, &observed]() {
                    return generation_ != observed.generation;
                });
            }
            waiter_active_ = false;
        }
        LARGE_INTEGER returned{};
        QueryPerformanceCounter(&returned);
        result.wait_return_qpc = returned.QuadPart;
        result.generation_at_return = generation_;
        for (std::size_t i = 0; i < notification_counts_.size(); ++i) {
            result.notifications[i] = notification_counts_[i].load(std::memory_order_relaxed);
        }
        return result;
    }
#endif

    uint64_t generation() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return generation_;
    }

    void notify(PipelineWakeSource source = PipelineWakeSource::Lifecycle) {
        const auto index = static_cast<std::size_t>(source);
#if !defined(SR_LOCAL_RECORDING_PROBE)
        if (index < notification_counts_.size()) {
            notification_counts_[index].fetch_add(1, std::memory_order_relaxed);
        }
#endif
        bool should_wake = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
#if defined(SR_LOCAL_RECORDING_PROBE)
            if (index < notification_counts_.size()) {
                notification_counts_[index].fetch_add(1, std::memory_order_relaxed);
            }
#endif
            ++generation_;
            should_wake = waiter_active_;
        }
        if (should_wake) cv_.notify_one();
#if defined(SR_LOCAL_RECORDING_PROBE)
        if (should_wake && probe_notification_event_) SetEvent(probe_notification_event_);
#endif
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

    uint64_t notification_count(PipelineWakeSource source) const {
        const auto index = static_cast<std::size_t>(source);
        return index < notification_counts_.size()
            ? notification_counts_[index].load(std::memory_order_relaxed) : 0;
    }

    void reset_notification_counts() {
        for (auto& count : notification_counts_) count.store(0, std::memory_order_relaxed);
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    uint64_t generation_ = 0;
    bool waiter_active_ = false;
    std::array<std::atomic<uint64_t>, static_cast<std::size_t>(PipelineWakeSource::Count)>
        notification_counts_{};
#if defined(SR_LOCAL_RECORDING_PROBE)
    HANDLE probe_notification_event_ = nullptr;
    HANDLE probe_high_resolution_timer_ = nullptr;
    bool probe_high_resolution_available_ = false;
#endif
};

} // namespace sr
