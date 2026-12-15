#include "streaming/audio_retention_buffer.h"

#include <limits>
#include <optional>

namespace sr {

namespace {

constexpr uint64_t kHnsPerSecond = 10'000'000;

std::optional<uint64_t> rational_packet_offset(uint64_t packet_count,
                                               uint32_t sample_rate,
                                               uint32_t samples_per_packet) {
    if (sample_rate == 0 || samples_per_packet == 0 ||
        packet_count > (std::numeric_limits<uint64_t>::max)() / samples_per_packet)
        return std::nullopt;
    const uint64_t samples = packet_count * samples_per_packet;
    const uint64_t whole_seconds = samples / sample_rate;
    const uint64_t remainder = samples % sample_rate;
    if (whole_seconds > (std::numeric_limits<uint64_t>::max)() / kHnsPerSecond)
        return std::nullopt;
    const uint64_t whole_ticks = whole_seconds * kHnsPerSecond;
    const uint64_t fractional_ticks = remainder * kHnsPerSecond / sample_rate;
    if (whole_ticks > (std::numeric_limits<uint64_t>::max)() - fractional_ticks)
        return std::nullopt;
    return whole_ticks + fractional_ticks;
}

bool within_one_tick(int64_t actual, int64_t expected) {
    return actual == expected ||
           (expected > (std::numeric_limits<int64_t>::min)() && actual == expected - 1) ||
           (expected < (std::numeric_limits<int64_t>::max)() && actual == expected + 1);
}

} // namespace

AudioRetentionBuffer::AudioRetentionBuffer(std::size_t byte_budget,
                                           std::size_t packet_budget,
                                           uint32_t sample_rate,
                                           uint32_t samples_per_packet) noexcept
    : byte_budget_(byte_budget), packet_budget_(packet_budget),
      sample_rate_(sample_rate), samples_per_packet_(samples_per_packet) {}

AudioRetentionAppendResult AudioRetentionBuffer::append(const EncodedPacket& packet) {
    std::lock_guard lock(mutex_);
    if (capacity_limited_) return AudioRetentionAppendResult::BudgetExceeded;
    if (invalid_timeline_) return AudioRetentionAppendResult::InvalidPacket;
    if (!packet.is_valid() || packet.kind != EncodedTrackKind::Audio ||
        packet.codec != EncodedCodec::AacLc) {
        // Only encoded AAC, never PCM or video, belongs in this owner.
        invalid_timeline_ = true;
        complete_ = false;
        ++discontinuity_count_;
        return AudioRetentionAppendResult::InvalidPacket;
    }
    if (!packets_.empty()) {
        const auto& previous = packets_.back();
        const bool sequence_ok = previous.sequence != (std::numeric_limits<uint64_t>::max)() &&
                                 packet.sequence == previous.sequence + 1 &&
                                 packet.sequence >= first_sequence_;
        const uint64_t packet_index = sequence_ok ? packet.sequence - first_sequence_ : 0;
        const auto current_offset = sequence_ok
            ? rational_packet_offset(packet_index, sample_rate_, samples_per_packet_)
            : std::nullopt;
        const auto next_offset = sequence_ok && packet_index != (std::numeric_limits<uint64_t>::max)()
            ? rational_packet_offset(packet_index + 1, sample_rate_, samples_per_packet_)
            : std::nullopt;
        bool timestamps_ok = sequence_ok && current_offset && next_offset &&
            *current_offset <= static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()) &&
            *next_offset <= static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()) &&
            first_pts_100ns_ <= (std::numeric_limits<int64_t>::max)() -
                                    static_cast<int64_t>(*current_offset) &&
            first_pts_100ns_ <= (std::numeric_limits<int64_t>::max)() -
                                    static_cast<int64_t>(*next_offset);
        if (timestamps_ok) {
            const int64_t expected_pts = first_pts_100ns_ + static_cast<int64_t>(*current_offset);
            const int64_t expected_duration = static_cast<int64_t>(*next_offset - *current_offset);
            timestamps_ok = within_one_tick(packet.pts_100ns, expected_pts) &&
                            within_one_tick(packet.duration_100ns, expected_duration);
        }
        if (!timestamps_ok) {
            invalid_timeline_ = true;
            complete_ = false;
            ++discontinuity_count_;
            return AudioRetentionAppendResult::InvalidPacket;
        }
    } else {
        if (packet.sequence != 0) {
            invalid_timeline_ = true;
            complete_ = false;
            ++discontinuity_count_;
            return AudioRetentionAppendResult::InvalidPacket;
        }
        first_sequence_ = packet.sequence;
        first_pts_100ns_ = packet.pts_100ns;
        const auto nominal_duration = rational_packet_offset(1, sample_rate_, samples_per_packet_);
        if (!nominal_duration || !within_one_tick(packet.duration_100ns,
                                                   static_cast<int64_t>(*nominal_duration))) {
            invalid_timeline_ = true;
            complete_ = false;
            ++discontinuity_count_;
            return AudioRetentionAppendResult::InvalidPacket;
        }
    }
    const uint64_t bytes = packet.allocated_payload_bytes();
    if (packets_.size() >= packet_budget_ || bytes > byte_budget_ ||
        retained_payload_bytes_ > static_cast<uint64_t>(byte_budget_ - bytes) ||
        retained_payload_bytes_ > (std::numeric_limits<uint64_t>::max)() - bytes) {
        complete_ = false;
        capacity_limited_ = true;
        return AudioRetentionAppendResult::BudgetExceeded;
    }
    packets_.push_back(packet);
    retained_payload_bytes_ += bytes;
    return AudioRetentionAppendResult::Accepted;
}

AudioRetentionSnapshot AudioRetentionBuffer::snapshot() const {
    std::lock_guard lock(mutex_);
    return {packets_, retained_payload_bytes_, complete_, invalid_timeline_,
            capacity_limited_, discontinuity_count_};
}

void AudioRetentionBuffer::clear() noexcept {
    std::lock_guard lock(mutex_);
    packets_.clear();
    retained_payload_bytes_ = 0;
    complete_ = true;
    invalid_timeline_ = false;
    capacity_limited_ = false;
    discontinuity_count_ = 0;
    first_sequence_ = 0;
    first_pts_100ns_ = 0;
}

} // namespace sr
