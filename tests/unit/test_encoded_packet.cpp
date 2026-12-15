#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include "streaming/encoded_packet.h"

namespace sr {
namespace {

EncodedPacket make_video_packet(int64_t pts = 0, int64_t dts = 0,
                                int64_t duration = 333'333) {
    auto bytes = std::make_shared<std::vector<std::byte>>();
    bytes->push_back(std::byte{0x00});
    bytes->push_back(std::byte{0x00});
    bytes->push_back(std::byte{0x01});
    bytes->push_back(std::byte{0x65});
    return EncodedPacket{EncodedTrackKind::Video, EncodedCodec::H264,
                         pts, dts, duration, true, 7, std::move(bytes)};
}

TEST(EncodedPacket, ValidatesTimestampsAndPayload) {
    EXPECT_TRUE(make_video_packet().is_valid());
    EXPECT_FALSE(make_video_packet(-1, 0).is_valid());
    EXPECT_FALSE(make_video_packet(0, -1).is_valid());
    EXPECT_FALSE(make_video_packet(0, 0, 0).is_valid());
    EXPECT_FALSE(make_video_packet(0, 0, -1).is_valid());

    auto empty = make_video_packet();
    empty.payload = std::make_shared<const std::vector<std::byte>>();
    EXPECT_FALSE(empty.is_valid());

    auto missing = make_video_packet();
    missing.payload.reset();
    EXPECT_FALSE(missing.is_valid());
}

TEST(EncodedPacket, RejectsTimestampEndOverflow) {
    const auto largest = (std::numeric_limits<int64_t>::max)();
    EXPECT_FALSE(make_video_packet(largest - 1, 0, 2).is_valid());
    EXPECT_FALSE(make_video_packet(0, largest - 1, 2).is_valid());
}

TEST(EncodedPacket, TrackFormatValidatesCodecFramingAndPacketKind) {
    const EncodedTrackFormat video{EncodedTrackKind::Video, EncodedCodec::H264,
        EncodedFraming::H264AnnexB, {}, 1920, 1080, 30, 1, 0, 0};
    EXPECT_TRUE(video.is_valid());
    EXPECT_TRUE(video.accepts(make_video_packet()));

    const auto aac_config = std::make_shared<const std::vector<std::byte>>(
        std::vector<std::byte>{std::byte{0x11}, std::byte{0x90}});
    const EncodedTrackFormat audio{EncodedTrackKind::Audio, EncodedCodec::AacLc,
        EncodedFraming::AacRaw, aac_config, 0, 0, 0, 1, 48'000, 2};
    EXPECT_TRUE(audio.is_valid());
    EXPECT_FALSE(audio.accepts(make_video_packet()));

    auto invalid_video = video;
    invalid_video.framing = EncodedFraming::AacRaw;
    EXPECT_FALSE(invalid_video.is_valid());

    auto avcc_video = video;
    avcc_video.framing = EncodedFraming::H264Avcc;
    EXPECT_FALSE(avcc_video.is_valid());
    avcc_video.codec_data = std::make_shared<const std::vector<std::byte>>(
        std::vector<std::byte>{std::byte{0x01}});
    EXPECT_TRUE(avcc_video.is_valid());

    auto invalid_audio = audio;
    invalid_audio.channels = 0;
    EXPECT_FALSE(invalid_audio.is_valid());

    auto missing_audio_config = audio;
    missing_audio_config.codec_data.reset();
    EXPECT_FALSE(missing_audio_config.is_valid());
}

TEST(EncodedPacket, ImmutablePayloadCanBeSharedAcrossOutputSinks) {
    auto first = make_video_packet();
    auto second = first;
    ASSERT_EQ(first.payload, second.payload);
    EXPECT_EQ(first.allocated_payload_bytes(), second.allocated_payload_bytes());
}

} // namespace
} // namespace sr
