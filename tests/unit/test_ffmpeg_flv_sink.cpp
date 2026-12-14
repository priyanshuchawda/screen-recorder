#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <vector>

#include "streaming/ffmpeg_flv_sink.h"

namespace sr {
namespace {

EncodedTrackFormat make_video(EncodedFraming framing = EncodedFraming::H264Avcc) {
    EncodedTrackFormat format;
    format.kind = EncodedTrackKind::Video;
    format.codec = EncodedCodec::H264;
    format.framing = framing;
    format.codec_data = std::make_shared<const std::vector<std::byte>>(
        std::vector<std::byte>{std::byte{0x01}, std::byte{0x64}, std::byte{0x00},
                               std::byte{0x1f}, std::byte{0xff}, std::byte{0xe1},
                               std::byte{0x00}});
    format.width = 1280;
    format.height = 720;
    format.frame_rate_num = 30;
    format.frame_rate_den = 1;
    return format;
}

EncodedTrackFormat make_audio(EncodedFraming framing = EncodedFraming::AacRaw) {
    EncodedTrackFormat format;
    format.kind = EncodedTrackKind::Audio;
    format.codec = EncodedCodec::AacLc;
    format.framing = framing;
    format.codec_data = std::make_shared<const std::vector<std::byte>>(
        std::vector<std::byte>{std::byte{0x11}, std::byte{0x90}});
    format.sample_rate = 48'000;
    format.channels = 2;
    return format;
}

TEST(FfmpegFlvSink, AcceptsOnlyMuxerReadyH264AndAacFraming) {
    EXPECT_TRUE(FfmpegFlvSink::supports(make_video(), make_audio()));
    EXPECT_FALSE(FfmpegFlvSink::supports(
        make_video(EncodedFraming::H264AnnexB), make_audio()));
    EXPECT_FALSE(FfmpegFlvSink::supports(
        make_video(), make_audio(EncodedFraming::AacAdts)));
}

TEST(FfmpegFlvSink, RejectsInvalidConfigurationBeforeOpeningOutput) {
    FfmpegFlvSink sink("C:/this-path-must-not-be-created.flv");
    auto video = make_video(EncodedFraming::H264AnnexB);
    EXPECT_FALSE(sink.configure(video, make_audio()));
    EXPECT_FALSE(sink.finalize());
}

TEST(FfmpegFlvSink, RejectsZeroQueueBudget) {
    FfmpegFlvSink sink("C:/this-path-must-not-be-created.flv", 0);
    EXPECT_FALSE(sink.configure(make_video(), make_audio()));
}

} // namespace
} // namespace sr
