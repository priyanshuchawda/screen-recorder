#pragma once

#include <cstdint>
#include <limits>
#include <mutex>

namespace sr::fedora {

struct AudioContinuitySnapshot {
    std::uint64_t buffers_seen{};
    std::uint64_t timestamped_buffers{};
    std::uint64_t discontinuity_markers{};
    std::uint64_t timestamp_gaps{};
    std::uint64_t missing_duration_ns{};
    std::uint64_t timestamp_overlaps{};
    std::uint64_t pcm_buffers_seen{};
    std::uint64_t pcm_buffers_without_sample_info{};
    std::uint64_t pcm_samples_observed{};
    std::uint64_t estimated_missing_pcm_samples{};
    std::uint32_t pcm_sample_rate{};
};

// Counts PCM frames present at a queue boundary and estimates missing frames
// from timestamp gaps. Timestamp-derived missing counts are estimates; only
// pcm_samples_observed is a direct count of samples in observed buffers.
class AudioContinuityTracker final {
public:
    void observe(std::uint64_t pts_ns, std::uint64_t duration_ns,
                 bool discontinuity, std::uint64_t pcm_samples = 0,
                 std::uint32_t sample_rate = 0) noexcept {
        std::lock_guard lock{mutex_};
        saturating_increment(snapshot_.buffers_seen);
        if (discontinuity) saturating_increment(snapshot_.discontinuity_markers);
        if (sample_rate != 0) {
            saturating_increment(snapshot_.pcm_buffers_seen);
            snapshot_.pcm_sample_rate = sample_rate;
            if (pcm_samples == 0) {
                saturating_increment(snapshot_.pcm_buffers_without_sample_info);
            } else {
                saturating_add(snapshot_.pcm_samples_observed, pcm_samples);
            }
        }
        if (pts_ns == kUnknown || duration_ns == 0 ||
            pts_ns > (std::numeric_limits<std::uint64_t>::max)() - duration_ns) {
            have_previous_ = false;
            return;
        }

        saturating_increment(snapshot_.timestamped_buffers);
        if (have_previous_) {
            if (pts_ns > previous_end_ns_) {
                const auto gap_ns = pts_ns - previous_end_ns_;
                const auto rate = sample_rate != 0 ? sample_rate : previous_sample_rate_;
                const auto tolerance_ns = rate == 0 ? 0 :
                    (2'000'000'000ULL + rate - 1) / rate;
                if (gap_ns > tolerance_ns) {
                    saturating_increment(snapshot_.timestamp_gaps);
                    saturating_add(snapshot_.missing_duration_ns, gap_ns);
                    if (rate != 0 &&
                        gap_ns <= (std::numeric_limits<std::uint64_t>::max)() / rate) {
                        const auto missing = (gap_ns * rate + 500'000'000ULL) / 1'000'000'000ULL;
                        saturating_add(snapshot_.estimated_missing_pcm_samples, missing);
                    }
                }
            } else if (pts_ns < previous_end_ns_) {
                saturating_increment(snapshot_.timestamp_overlaps);
            }
        }
        previous_end_ns_ = pts_ns + duration_ns;
        previous_sample_rate_ = sample_rate;
        have_previous_ = true;
    }

    AudioContinuitySnapshot snapshot() const noexcept {
        std::lock_guard lock{mutex_};
        return snapshot_;
    }

private:
    static constexpr std::uint64_t kUnknown = (std::numeric_limits<std::uint64_t>::max)();

    static void saturating_increment(std::uint64_t& value) noexcept {
        if (value != (std::numeric_limits<std::uint64_t>::max)()) ++value;
    }

    static void saturating_add(std::uint64_t& value, std::uint64_t amount) noexcept {
        const auto max = (std::numeric_limits<std::uint64_t>::max)();
        value = amount > max - value ? max : value + amount;
    }

    mutable std::mutex mutex_;
    AudioContinuitySnapshot snapshot_;
    std::uint64_t previous_end_ns_{};
    std::uint32_t previous_sample_rate_{};
    bool have_previous_{};
};

}  // namespace sr::fedora
