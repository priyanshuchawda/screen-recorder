#pragma once

#include <string_view>
#include <atomic>
#include <cstdint>

namespace sr {

// Recording incompleteness stops admission of new work. Only failures that
// establish that the writer/sink itself is unusable should block best-effort
// draining of already accepted encoder output.
inline bool failure_means_output_sink_unusable(std::wstring_view stage) noexcept {
    return stage == L"video_mux" || stage == L"audio_mux" ||
           stage == L"media_writer_worker" ||
           stage == L"adaptive_video_mux" || stage == L"adaptive_audio_mux" ||
           stage == L"adaptive_writer_worker";
}

class RecordingDrainPolicy {
public:
    void reset() noexcept {
        sink_unusable_.store(false, std::memory_order_relaxed);
        incomplete_.store(false, std::memory_order_relaxed);
    }
    bool report_failure(std::wstring_view stage) noexcept {
        if (failure_means_output_sink_unusable(stage))
            sink_unusable_.store(true, std::memory_order_release);
        return !incomplete_.exchange(true, std::memory_order_acq_rel);
    }
    bool incomplete() const noexcept { return incomplete_.load(std::memory_order_acquire); }
    bool should_admit_new_work() const noexcept { return !incomplete(); }
    bool can_drain_accepted_output() const noexcept {
        return !sink_unusable_.load(std::memory_order_acquire);
    }

private:
    std::atomic<bool> incomplete_{false};
    std::atomic<bool> sink_unusable_{false};
};

// Coordinates failure-triggered finalization with the asynchronous Stop owner.
// A failure can stop controller admission before the UI Stop thread has run;
// therefore the cutoff is published at failure detection and final draining
// waits until all capture producers have been joined.
class RecordingStopBoundary {
public:
    void reset() noexcept {
        cutoff_pts_.store(-1, std::memory_order_relaxed);
        producers_stopped_.store(false, std::memory_order_relaxed);
    }

    bool publish_cutoff_if_unset(int64_t cutoff_pts) noexcept {
        int64_t unset = -1;
        return cutoff_pts_.compare_exchange_strong(
            unset, cutoff_pts, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    int64_t cutoff_pts() const noexcept {
        return cutoff_pts_.load(std::memory_order_acquire);
    }

    void mark_producers_stopped() noexcept {
        producers_stopped_.store(true, std::memory_order_release);
        producers_stopped_.notify_all();
    }

    bool producers_stopped() const noexcept {
        return producers_stopped_.load(std::memory_order_acquire);
    }

    void wait_for_producers_stopped() const noexcept {
        bool stopped = producers_stopped_.load(std::memory_order_acquire);
        while (!stopped) {
            producers_stopped_.wait(false, std::memory_order_acquire);
            stopped = producers_stopped_.load(std::memory_order_acquire);
        }
    }

private:
    std::atomic<int64_t> cutoff_pts_{-1};
    std::atomic<bool> producers_stopped_{false};
};

} // namespace sr
