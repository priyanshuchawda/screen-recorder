#include "streaming/audio_retention_buffer.h"
#include "streaming/aac_adts_writer.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

namespace sr {
namespace {

EncodedPacket make_packet(uint64_t sequence, int64_t pts, std::size_t bytes = 8) {
    EncodedPacket packet{};
    packet.kind = EncodedTrackKind::Audio;
    packet.codec = EncodedCodec::AacLc;
    packet.pts_100ns = pts;
    packet.dts_100ns = pts;
    packet.duration_100ns = sequence % 3 == 2 ? 213'334 : 213'333;
    packet.sequence = sequence;
    packet.payload = std::make_shared<const std::vector<std::byte>>(bytes, std::byte{0x5a});
    return packet;
}

TEST(AudioRetentionBuffer, RetainsAacPacketsAndReportsSharedPayloadSize) {
    AudioRetentionBuffer buffer(64);
    const auto packet = make_packet(0, 1'000'000);
    ASSERT_EQ(buffer.append(packet), AudioRetentionAppendResult::Accepted);
    const auto snapshot = buffer.snapshot();
    ASSERT_EQ(snapshot.packets.size(), 1u);
    EXPECT_EQ(snapshot.retained_payload_bytes, 8u);
    EXPECT_TRUE(snapshot.complete);
    EXPECT_EQ(snapshot.packets.front().payload, packet.payload);
}

TEST(AudioRetentionBuffer, BudgetExhaustionPreservesPrefixAndMarksIncomplete) {
    AudioRetentionBuffer buffer(12);
    ASSERT_EQ(buffer.append(make_packet(0, 0, 8)), AudioRetentionAppendResult::Accepted);
    EXPECT_EQ(buffer.append(make_packet(1, 213'333, 8)),
              AudioRetentionAppendResult::BudgetExceeded);
    const auto snapshot = buffer.snapshot();
    ASSERT_EQ(snapshot.packets.size(), 1u);
    EXPECT_EQ(snapshot.retained_payload_bytes, 8u);
    EXPECT_FALSE(snapshot.complete);
    EXPECT_TRUE(snapshot.capacity_limited);
    EXPECT_EQ(buffer.append(make_packet(2, 426'666, 1)),
              AudioRetentionAppendResult::BudgetExceeded);
}

TEST(AudioRetentionBuffer, RejectsOutOfOrderTimelineWithoutReplacingPrefix) {
    AudioRetentionBuffer buffer(64);
    ASSERT_EQ(buffer.append(make_packet(0, 1'000'000)), AudioRetentionAppendResult::Accepted);
    EXPECT_EQ(buffer.append(make_packet(1, 1'000'000)),
              AudioRetentionAppendResult::InvalidPacket);
    const auto snapshot = buffer.snapshot();
    ASSERT_EQ(snapshot.packets.size(), 1u);
    EXPECT_FALSE(snapshot.complete);
    EXPECT_TRUE(snapshot.invalid_timeline);
}

TEST(AudioRetentionBuffer, RejectsMissingAccessUnitEvenWhenTimestampsAreMonotonic) {
    AudioRetentionBuffer buffer(64);
    ASSERT_EQ(buffer.append(make_packet(0, 0)), AudioRetentionAppendResult::Accepted);
    EXPECT_EQ(buffer.append(make_packet(2, 426'667)),
              AudioRetentionAppendResult::InvalidPacket);
    const auto snapshot = buffer.snapshot();
    ASSERT_EQ(snapshot.packets.size(), 1u);
    EXPECT_FALSE(snapshot.complete);
    EXPECT_TRUE(snapshot.invalid_timeline);
    EXPECT_EQ(snapshot.discontinuity_count, 1u);
}

TEST(AudioRetentionBuffer, RejectsMissingFirstAccessUnit) {
    AudioRetentionBuffer buffer(64);
    EXPECT_EQ(buffer.append(make_packet(1, 213'333)),
              AudioRetentionAppendResult::InvalidPacket);
    EXPECT_TRUE(buffer.snapshot().invalid_timeline);
    EXPECT_TRUE(buffer.snapshot().packets.empty());
}

TEST(AudioRetentionBuffer, RejectsTimestampGapWithConsecutiveSequenceNumbers) {
    AudioRetentionBuffer buffer(64);
    ASSERT_EQ(buffer.append(make_packet(0, 0)), AudioRetentionAppendResult::Accepted);
    EXPECT_EQ(buffer.append(make_packet(1, 213'337)),
              AudioRetentionAppendResult::InvalidPacket);
    EXPECT_TRUE(buffer.snapshot().invalid_timeline);
}

TEST(AudioRetentionBuffer, AcceptsRationalAacCadenceAndOneTickTimestampJitter) {
    AudioRetentionBuffer buffer(64);
    ASSERT_EQ(buffer.append(make_packet(0, 1'000'000)), AudioRetentionAppendResult::Accepted);
    ASSERT_EQ(buffer.append(make_packet(1, 1'213'334)), AudioRetentionAppendResult::Accepted);
    ASSERT_EQ(buffer.append(make_packet(2, 1'426'667)), AudioRetentionAppendResult::Accepted);
    EXPECT_TRUE(buffer.snapshot().complete);
    EXPECT_FALSE(buffer.snapshot().capacity_limited);
}

TEST(AudioRetentionBuffer, ClearRestoresFreshBoundedState) {
    AudioRetentionBuffer buffer(8);
    EXPECT_EQ(buffer.append(make_packet(0, 0, 9)), AudioRetentionAppendResult::BudgetExceeded);
    buffer.clear();
    EXPECT_EQ(buffer.append(make_packet(0, 0, 8)), AudioRetentionAppendResult::Accepted);
    EXPECT_TRUE(buffer.snapshot().complete);
}

TEST(AudioRetentionBuffer, WritesRawAacAsAdtsWithValidatedConfiguration) {
    AudioRetentionBuffer buffer(64);
    auto packet = make_packet(0, 0, 8);
    ASSERT_EQ(buffer.append(packet), AudioRetentionAppendResult::Accepted);
    EncodedTrackFormat format{};
    format.kind = EncodedTrackKind::Audio;
    format.codec = EncodedCodec::AacLc;
    format.framing = EncodedFraming::AacRaw;
    format.sample_rate = 48'000;
    format.channels = 2;
    format.codec_data = std::make_shared<const std::vector<std::byte>>(
        std::vector<std::byte>{std::byte{0x11}, std::byte{0x90}});
    const auto path = std::filesystem::temp_directory_path() / L"sr-retained-audio-test.aac";
    std::string error;
    ASSERT_TRUE(write_aac_adts(path, buffer.snapshot(), format, &error)) << error;
    std::ifstream input(path, std::ios::binary);
    std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(input)), {});
    ASSERT_EQ(bytes.size(), 15u);
    EXPECT_EQ(bytes[0], 0xff);
    EXPECT_EQ(bytes[1], 0xf1);
    EXPECT_EQ(bytes[2] >> 6, 1u); // AAC-LC profile
    EXPECT_EQ(bytes[2] & 0x3c, 0x0c); // 48 kHz frequency index
    EXPECT_EQ((bytes[2] & 1u) << 2 | (bytes[3] >> 6), 2u); // stereo
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST(AudioRetentionBuffer, RefusesToWriteIncompleteAudioTimeline) {
    AudioRetentionBuffer buffer(64);
    ASSERT_EQ(buffer.append(make_packet(0, 0)), AudioRetentionAppendResult::Accepted);
    EXPECT_EQ(buffer.append(make_packet(2, 426'667)), AudioRetentionAppendResult::InvalidPacket);
    EncodedTrackFormat format{};
    format.kind = EncodedTrackKind::Audio;
    format.codec = EncodedCodec::AacLc;
    format.framing = EncodedFraming::AacRaw;
    format.sample_rate = 48'000;
    format.channels = 2;
    format.codec_data = std::make_shared<const std::vector<std::byte>>(
        std::vector<std::byte>{std::byte{0x11}, std::byte{0x90}});
    const auto path = std::filesystem::temp_directory_path() / L"sr-retained-audio-incomplete.aac";
    std::string error;
    EXPECT_FALSE(write_aac_adts(path, buffer.snapshot(), format, &error));
    EXPECT_FALSE(std::filesystem::exists(path));
}

} // namespace
} // namespace sr
