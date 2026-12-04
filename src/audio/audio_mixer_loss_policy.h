#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace sr {

// Packet-local mixer loss is recoverable. Stop only after at least one second
// of audio-frame loss accumulates within the rolling five-second window.
// Storage is fixed-capacity because this policy is called on the audio path.
class AudioMixerLossPolicy {
public:
    static constexpr uint64_t kWindowMs = 5'000;
    static constexpr uint64_t kStopLostFrames = 48'000;
    static constexpr size_t kEventCapacity = 512;

    bool record(uint64_t now_ms, uint64_t lost_frames) noexcept {
        if (latched_) return true;
        if (lost_frames == 0) return false;

        while (count_ != 0) {
            const Event& oldest = events_[head_];
            if (now_ms < oldest.time_ms || now_ms - oldest.time_ms < kWindowMs) break;
            recent_lost_frames_ -= oldest.frames;
            head_ = (head_ + 1) % kEventCapacity;
            --count_;
        }

        if (count_ == kEventCapacity) {
            recent_lost_frames_ -= events_[head_].frames;
            head_ = (head_ + 1) % kEventCapacity;
            --count_;
        }
        const size_t tail = (head_ + count_) % kEventCapacity;
        events_[tail] = {now_ms, lost_frames};
        ++count_;
        recent_lost_frames_ = saturating_add(recent_lost_frames_, lost_frames);
        latched_ = recent_lost_frames_ >= kStopLostFrames;
        return latched_;
    }

    uint64_t recent_lost_frames() const noexcept { return recent_lost_frames_; }
    bool latched() const noexcept { return latched_; }

private:
    struct Event {
        uint64_t time_ms = 0;
        uint64_t frames = 0;
    };

    static uint64_t saturating_add(uint64_t left, uint64_t right) noexcept {
        return right > UINT64_MAX - left ? UINT64_MAX : left + right;
    }

    std::array<Event, kEventCapacity> events_{};
    size_t head_ = 0;
    size_t count_ = 0;
    uint64_t recent_lost_frames_ = 0;
    bool latched_ = false;
};

} // namespace sr
