#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <utility>

#include "utils/render_frame.h"

namespace sr {

enum class AdaptiveAudioPrerollStatus {
    Accepted,
    InvalidPacket,
    PacketLimit,
    DurationLimit,
    AllocationLimit
};

struct AdaptiveAudioPrerollEntry {
    AudioPacket packet;
    bool microphone = false;
    uint64_t allocated_bytes = 0;
    int64_t duration_100ns = 0;
};

// Shared cap for microphone and loopback packets buffered before the opening
// video image establishes the file's media origin.
class AdaptiveAudioPreroll {
public:
    static constexpr size_t kMaxPackets = 64;
    static constexpr uint64_t kMaxAllocatedBytes = 1u * 1024u * 1024u;
    static constexpr int64_t kMaxDuration100ns = 5'000'000; // 500 ms.

    AdaptiveAudioPrerollStatus push(AudioPacket packet, bool microphone) {
        if (packet.sample_rate == 0 || packet.frame_count == 0) {
            return AdaptiveAudioPrerollStatus::InvalidPacket;
        }
        if (entries_.size() >= kMaxPackets) return AdaptiveAudioPrerollStatus::PacketLimit;

        const uint64_t allocated = static_cast<uint64_t>(packet.buffer.capacity());
        if (allocated > kMaxAllocatedBytes - allocated_bytes_)
            return AdaptiveAudioPrerollStatus::AllocationLimit;

        const uint64_t duration = static_cast<uint64_t>(packet.frame_count) * 10'000'000ULL /
                                  packet.sample_rate;
        if (duration == 0 || duration > static_cast<uint64_t>(
                kMaxDuration100ns - duration_100ns_)) {
            return AdaptiveAudioPrerollStatus::DurationLimit;
        }

        allocated_bytes_ += allocated;
        duration_100ns_ += static_cast<int64_t>(duration);
        entries_.push_back({std::move(packet), microphone, allocated,
                            static_cast<int64_t>(duration)});
        packets_high_watermark_ = (std::max)(packets_high_watermark_, entries_.size());
        allocated_bytes_high_watermark_ =
            (std::max)(allocated_bytes_high_watermark_, allocated_bytes_);
        duration_high_watermark_ = (std::max)(duration_high_watermark_, duration_100ns_);
        return AdaptiveAudioPrerollStatus::Accepted;
    }

    std::optional<AdaptiveAudioPrerollEntry> pop_front() {
        if (entries_.empty()) return std::nullopt;
        auto entry = std::move(entries_.front());
        entries_.pop_front();
        allocated_bytes_ -= entry.allocated_bytes;
        duration_100ns_ -= entry.duration_100ns;
        return entry;
    }

    size_t size() const noexcept { return entries_.size(); }
    uint64_t allocated_bytes() const noexcept { return allocated_bytes_; }
    int64_t total_duration_100ns() const noexcept { return duration_100ns_; }
    size_t packets_high_watermark() const noexcept { return packets_high_watermark_; }
    uint64_t allocated_bytes_high_watermark() const noexcept {
        return allocated_bytes_high_watermark_;
    }
    int64_t duration_high_watermark_100ns() const noexcept {
        return duration_high_watermark_;
    }

private:
    std::deque<AdaptiveAudioPrerollEntry> entries_;
    uint64_t allocated_bytes_ = 0;
    int64_t duration_100ns_ = 0;
    size_t packets_high_watermark_ = 0;
    uint64_t allocated_bytes_high_watermark_ = 0;
    int64_t duration_high_watermark_ = 0;
};

} // namespace sr
