#include "streaming/audio_retention_buffer.h"

#include <gtest/gtest.h>

namespace sr {
namespace {

EncodedPacket make_packet(uint64_t sequence, int64_t pts, std::size_t bytes = 8) {
    EncodedPacket packet{};
    packet.kind = EncodedTrackKind::Audio;
    packet.codec = EncodedCodec::AacLc;
    packet.pts_100ns = pts;
    packet.dts_100ns = pts;
    packet.duration_100ns = 213'333;
    packet.sequence = sequence;
    packet.payload = std::make_shared<const std::vector<std::byte>>(bytes, std::byte{0x5a});
    return packet;
}

TEST(AudioRetentionBuffer, RetainsAacPacketsAndReportsSharedPayloadSize) {
    AudioRetentionBuffer buffer(64);
    const auto packet = make_packet(1, 1'000'000);
    ASSERT_EQ(buffer.append(packet), AudioRetentionAppendResult::Accepted);
    const auto snapshot = buffer.snapshot();
    ASSERT_EQ(snapshot.packets.size(), 1u);
    EXPECT_EQ(snapshot.retained_payload_bytes, 8u);
    EXPECT_TRUE(snapshot.complete);
    EXPECT_EQ(snapshot.packets.front().payload, packet.payload);
}

TEST(AudioRetentionBuffer, BudgetExhaustionPreservesPrefixAndMarksIncomplete) {
    AudioRetentionBuffer buffer(12);
    ASSERT_EQ(buffer.append(make_packet(1, 0, 8)), AudioRetentionAppendResult::Accepted);
    EXPECT_EQ(buffer.append(make_packet(2, 213'333, 8)),
              AudioRetentionAppendResult::BudgetExceeded);
    const auto snapshot = buffer.snapshot();
    ASSERT_EQ(snapshot.packets.size(), 1u);
    EXPECT_EQ(snapshot.retained_payload_bytes, 8u);
    EXPECT_FALSE(snapshot.complete);
    EXPECT_EQ(buffer.append(make_packet(3, 426'666, 1)),
              AudioRetentionAppendResult::BudgetExceeded);
}

TEST(AudioRetentionBuffer, RejectsOutOfOrderTimelineWithoutReplacingPrefix) {
    AudioRetentionBuffer buffer(64);
    ASSERT_EQ(buffer.append(make_packet(1, 1'000'000)), AudioRetentionAppendResult::Accepted);
    EXPECT_EQ(buffer.append(make_packet(2, 1'000'000)),
              AudioRetentionAppendResult::InvalidPacket);
    const auto snapshot = buffer.snapshot();
    ASSERT_EQ(snapshot.packets.size(), 1u);
    EXPECT_FALSE(snapshot.complete);
    EXPECT_TRUE(snapshot.invalid_timeline);
}

TEST(AudioRetentionBuffer, ClearRestoresFreshBoundedState) {
    AudioRetentionBuffer buffer(8);
    EXPECT_EQ(buffer.append(make_packet(1, 0, 9)), AudioRetentionAppendResult::BudgetExceeded);
    buffer.clear();
    EXPECT_EQ(buffer.append(make_packet(1, 0, 8)), AudioRetentionAppendResult::Accepted);
    EXPECT_TRUE(buffer.snapshot().complete);
}

} // namespace
} // namespace sr
