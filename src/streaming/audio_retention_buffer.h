#pragma once

#include "streaming/encoded_packet.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace sr {

enum class AudioRetentionAppendResult {
    Accepted,
    BudgetExceeded,
    InvalidPacket,
};

struct AudioRetentionSnapshot {
    std::vector<EncodedPacket> packets;
    uint64_t retained_payload_bytes = 0;
    bool complete = true;
    bool invalid_timeline = false;
    bool capacity_limited = false;
    uint64_t discontinuity_count = 0;
};

// Bounded owner for compressed AAC access units. Payload vectors are shared
// with the output dispatcher, so retention adds packet metadata but no second
// copy of encoded audio. On exhaustion it preserves the prefix and reports an
// incomplete transcript source; it never silently evicts earlier audio.
class AudioRetentionBuffer {
public:
    explicit AudioRetentionBuffer(std::size_t byte_budget,
                                  std::size_t packet_budget = 1'000'000,
                                  uint32_t sample_rate = 48'000,
                                  uint32_t samples_per_packet = 1024) noexcept;

    AudioRetentionAppendResult append(const EncodedPacket& packet);
    AudioRetentionSnapshot snapshot() const;
    void clear() noexcept;

    std::size_t byte_budget() const noexcept { return byte_budget_; }

private:
    const std::size_t byte_budget_;
    const std::size_t packet_budget_;
    const uint32_t sample_rate_;
    const uint32_t samples_per_packet_;
    mutable std::mutex mutex_;
    std::vector<EncodedPacket> packets_;
    uint64_t retained_payload_bytes_ = 0;
    bool complete_ = true;
    bool invalid_timeline_ = false;
    bool capacity_limited_ = false;
    uint64_t discontinuity_count_ = 0;
    uint64_t first_sequence_ = 0;
    int64_t first_pts_100ns_ = 0;
};

} // namespace sr
