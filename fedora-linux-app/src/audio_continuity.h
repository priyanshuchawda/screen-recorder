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
};

// Records timestamp gaps at a queue boundary. A gap is a measured timeline
// interval, not a claim that a particular number of source samples was lost.
class AudioContinuityTracker final {
public:
    void observe(std::uint64_t pts_ns, std::uint64_t duration_ns,
                 bool discontinuity) noexcept {
        std::lock_guard lock{mutex_};
        saturating_increment(snapshot_.buffers_seen);
        if (discontinuity) saturating_increment(snapshot_.discontinuity_markers);
        if (pts_ns == kUnknown || duration_ns == 0 ||
            pts_ns > (std::numeric_limits<std::uint64_t>::max)() - duration_ns) {
            have_previous_ = false;
            return;
        }

        saturating_increment(snapshot_.timestamped_buffers);
        if (have_previous_) {
            if (pts_ns > previous_end_ns_) {
                saturating_increment(snapshot_.timestamp_gaps);
                saturating_add(snapshot_.missing_duration_ns, pts_ns - previous_end_ns_);
            } else if (pts_ns < previous_end_ns_) {
                saturating_increment(snapshot_.timestamp_overlaps);
            }
        }
        previous_end_ns_ = pts_ns + duration_ns;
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
    bool have_previous_{};
};

}  // namespace sr::fedora
