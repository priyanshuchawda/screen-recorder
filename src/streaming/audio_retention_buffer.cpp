#include "streaming/audio_retention_buffer.h"

#include <limits>

namespace sr {

AudioRetentionBuffer::AudioRetentionBuffer(std::size_t byte_budget,
                                           std::size_t packet_budget) noexcept
    : byte_budget_(byte_budget), packet_budget_(packet_budget) {}

AudioRetentionAppendResult AudioRetentionBuffer::append(const EncodedPacket& packet) {
    std::lock_guard lock(mutex_);
    if (!complete_) return AudioRetentionAppendResult::BudgetExceeded;
    if (!packet.is_valid() || packet.kind != EncodedTrackKind::Audio ||
        packet.codec != EncodedCodec::AacLc) {
        // Only encoded AAC, never PCM or video, belongs in this owner.
        invalid_timeline_ = true;
        complete_ = false;
        return AudioRetentionAppendResult::InvalidPacket;
    }
    if (!packets_.empty()) {
        const auto& previous = packets_.back();
        if (packet.sequence <= previous.sequence ||
            packet.pts_100ns < previous.pts_100ns + previous.duration_100ns) {
            invalid_timeline_ = true;
            complete_ = false;
            return AudioRetentionAppendResult::InvalidPacket;
        }
    }
    const uint64_t bytes = packet.allocated_payload_bytes();
    if (packets_.size() >= packet_budget_ || bytes > byte_budget_ ||
        retained_payload_bytes_ > static_cast<uint64_t>(byte_budget_ - bytes) ||
        retained_payload_bytes_ > (std::numeric_limits<uint64_t>::max)() - bytes) {
        complete_ = false;
        return AudioRetentionAppendResult::BudgetExceeded;
    }
    packets_.push_back(packet);
    retained_payload_bytes_ += bytes;
    return AudioRetentionAppendResult::Accepted;
}

AudioRetentionSnapshot AudioRetentionBuffer::snapshot() const {
    std::lock_guard lock(mutex_);
    return {packets_, retained_payload_bytes_, complete_, invalid_timeline_};
}

void AudioRetentionBuffer::clear() noexcept {
    std::lock_guard lock(mutex_);
    packets_.clear();
    retained_payload_bytes_ = 0;
    complete_ = true;
    invalid_timeline_ = false;
}

} // namespace sr
