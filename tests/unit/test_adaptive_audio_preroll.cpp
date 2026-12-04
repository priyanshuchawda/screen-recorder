#include <gtest/gtest.h>

#include "audio/adaptive_audio_preroll.h"

namespace {

sr::AudioPacket make_packet(uint32_t frames = 480, uint32_t rate = 48'000,
                            size_t bytes = 1'920) {
    sr::AudioPacket packet;
    packet.frame_count = frames;
    packet.sample_rate = rate;
    packet.channels = 2;
    packet.bits_per_sample = 16;
    packet.buffer.resize(bytes);
    return packet;
}

} // namespace

TEST(AdaptiveAudioPreroll, BoundsCombinedSourcesByMediaDuration) {
    sr::AdaptiveAudioPreroll preroll;
    for (size_t i = 0; i < 50; ++i) {
        EXPECT_EQ(preroll.push(make_packet(), i % 2 == 0),
                  sr::AdaptiveAudioPrerollStatus::Accepted);
    }
    EXPECT_EQ(preroll.total_duration_100ns(), 5'000'000);
    EXPECT_EQ(preroll.push(make_packet(), false),
              sr::AdaptiveAudioPrerollStatus::DurationLimit);
    EXPECT_EQ(preroll.size(), 50u);
}

TEST(AdaptiveAudioPreroll, BoundsOwnedBufferCapacityAcrossBothSources) {
    sr::AdaptiveAudioPreroll preroll;
    auto packet = make_packet(480, 48'000, 100);
    packet.buffer.reserve(sr::AdaptiveAudioPreroll::kMaxAllocatedBytes);
    EXPECT_EQ(preroll.push(std::move(packet), true),
              sr::AdaptiveAudioPrerollStatus::Accepted);
    EXPECT_EQ(preroll.allocated_bytes(),
              sr::AdaptiveAudioPreroll::kMaxAllocatedBytes);
    EXPECT_EQ(preroll.push(make_packet(), false),
              sr::AdaptiveAudioPrerollStatus::AllocationLimit);
}

TEST(AdaptiveAudioPreroll, RejectsMalformedAndTooManyTinyPackets) {
    sr::AdaptiveAudioPreroll preroll;
    auto malformed = make_packet();
    malformed.sample_rate = 0;
    EXPECT_EQ(preroll.push(std::move(malformed), false),
              sr::AdaptiveAudioPrerollStatus::InvalidPacket);
    for (size_t i = 0; i < sr::AdaptiveAudioPreroll::kMaxPackets; ++i) {
        EXPECT_EQ(preroll.push(make_packet(1, 48'000, 8), i % 2 == 0),
                  sr::AdaptiveAudioPrerollStatus::Accepted);
    }
    EXPECT_EQ(preroll.push(make_packet(1, 48'000, 8), true),
              sr::AdaptiveAudioPrerollStatus::PacketLimit);
}

TEST(AdaptiveAudioPreroll, PopReleasesTrackedDurationAndCapacity) {
    sr::AdaptiveAudioPreroll preroll;
    ASSERT_EQ(preroll.push(make_packet(), false),
              sr::AdaptiveAudioPrerollStatus::Accepted);
    const auto item = preroll.pop_front();
    ASSERT_TRUE(item.has_value());
    EXPECT_FALSE(item->microphone);
    EXPECT_EQ(preroll.size(), 0u);
    EXPECT_EQ(preroll.allocated_bytes(), 0u);
    EXPECT_EQ(preroll.total_duration_100ns(), 0);
}
