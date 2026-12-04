#pragma once

#include <string_view>
#include <atomic>

namespace sr {

// Recording incompleteness stops admission of new work. Only failures that
// establish that the writer/sink itself is unusable should block best-effort
// draining of already accepted encoder output.
inline bool failure_means_output_sink_unusable(std::wstring_view stage) noexcept {
    return stage == L"video_mux" || stage == L"audio_mux" ||
           stage == L"media_writer_worker" ||
           stage == L"adaptive_video_mux" || stage == L"adaptive_writer_worker";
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

} // namespace sr
