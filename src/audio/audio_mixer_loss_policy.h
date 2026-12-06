#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace sr {

// Packet-local mixer loss is recoverable. Stop only after at least one second
// of audio-frame loss accumulates in the rolling five-second window. A fixed
// 1 ms ring bounds memory while aggregating arbitrarily many events per tick,
// so event rate cannot silently evict loss accounting.
class AudioMixerLossPolicy {
public:
    static constexpr uint64_t kWindowMs = 5'000;
    static constexpr uint64_t kStopLostFrames = 48'000;
    static constexpr size_t kBucketCount = kWindowMs + 1;
    static_assert(kStopLostFrames <= std::numeric_limits<uint16_t>::max());

    void reset() noexcept {
        buckets_.fill(0);
        current_bucket_ = 0;
        oldest_bucket_ = 0;
        recent_lost_frames_ = 0;
        initialized_ = false;
        latched_ = false;
    }

    bool record(uint64_t now_ms, uint64_t lost_frames) noexcept {
        if (latched_) return true;
        if (lost_frames == 0) return false;

        uint64_t current_bucket = now_ms;
        if (initialized_ && current_bucket < current_bucket_) {
            // A monotonic clock should not move backwards. If it does, retain
            // the later bucket conservatively so prior loss is not forgotten.
            current_bucket = current_bucket_;
        }
        advance(current_bucket);
        const size_t index = static_cast<size_t>(current_bucket % kBucketCount);
        const uint64_t bucket_total = buckets_[index];
        const uint64_t bounded_bucket_total = lost_frames >= kStopLostFrames - bucket_total
            ? kStopLostFrames
            : bucket_total + lost_frames;
        buckets_[index] = static_cast<uint16_t>(bounded_bucket_total);
        recent_lost_frames_ = saturating_add(recent_lost_frames_, lost_frames);
        latched_ = recent_lost_frames_ >= kStopLostFrames;
        return latched_;
    }

    uint64_t recent_lost_frames() const noexcept { return recent_lost_frames_; }
    bool latched() const noexcept { return latched_; }

private:
    static uint64_t saturating_add(uint64_t left, uint64_t right) noexcept {
        return right > UINT64_MAX - left ? UINT64_MAX : left + right;
    }

    void advance(uint64_t current_bucket) noexcept {
        // The policy expires events at age >= 5,000 ms, matching the original
        // rolling-window boundary exactly at GetTickCount64's millisecond
        // resolution.
        const uint64_t oldest_to_keep = current_bucket >= kWindowMs
            ? current_bucket - kWindowMs + 1 : 0;
        if (!initialized_) {
            initialized_ = true;
            current_bucket_ = current_bucket;
            oldest_bucket_ = oldest_to_keep;
            return;
        }
        if (current_bucket == current_bucket_) return;

        if (oldest_to_keep > current_bucket_) {
            // The whole previous window expired. This also bounds work after a
            // long idle interval or system suspend/resume.
            buckets_.fill(0);
            recent_lost_frames_ = 0;
        } else {
            for (uint64_t expired = oldest_bucket_; expired < oldest_to_keep; ++expired) {
                const size_t index = static_cast<size_t>(expired % kBucketCount);
                recent_lost_frames_ -= buckets_[index];
                buckets_[index] = 0;
            }
        }
        oldest_bucket_ = oldest_to_keep;
        current_bucket_ = current_bucket;
    }

    // Each bucket only needs to retain the stop threshold: reaching that
    // threshold latches the policy before the bucket can be expired.
    std::array<uint16_t, kBucketCount> buckets_{};
    uint64_t current_bucket_ = 0;
    uint64_t oldest_bucket_ = 0;
    uint64_t recent_lost_frames_ = 0;
    bool initialized_ = false;
    bool latched_ = false;
};

} // namespace sr
