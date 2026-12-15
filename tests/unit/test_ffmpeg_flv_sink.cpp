#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <thread>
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
        std::vector<std::byte>{
            std::byte{0x01}, std::byte{0x42}, std::byte{0xc0}, std::byte{0x1e},
            std::byte{0xff}, std::byte{0xe1}, std::byte{0x00}, std::byte{0x09},
            std::byte{0x67}, std::byte{0x42}, std::byte{0xc0}, std::byte{0x1e},
            std::byte{0xd9}, std::byte{0x01}, std::byte{0x40}, std::byte{0x7b},
            std::byte{0x20}, std::byte{0x01}, std::byte{0x00}, std::byte{0x04},
            std::byte{0x68}, std::byte{0xce}, std::byte{0x3c}, std::byte{0x80}});
    format.width = 1280;
    format.height = 720;
    format.frame_rate_num = 30;
    format.frame_rate_den = 1;
    return format;
}

std::filesystem::path temporary_flv_path() {
    static std::atomic<uint64_t> sequence{0};
    return std::filesystem::temp_directory_path() /
        ("sr_sink_accounting_" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
         std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) + ".flv");
}

EncodedPacket make_packet(EncodedTrackKind kind, uint64_t sequence, int64_t pts,
                          int64_t duration, std::vector<std::byte> payload,
                          bool keyframe = false) {
    EncodedPacket packet;
    packet.kind = kind;
    packet.codec = kind == EncodedTrackKind::Video ? EncodedCodec::H264
                                                   : EncodedCodec::AacLc;
    packet.pts_100ns = pts;
    packet.dts_100ns = pts;
    packet.duration_100ns = duration;
    packet.keyframe = keyframe;
    packet.sequence = sequence;
    packet.payload = std::make_shared<const std::vector<std::byte>>(std::move(payload));
    return packet;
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

TEST(FfmpegFlvSink, SuccessfulFinalizeReconcilesEveryAcceptedPacket) {
    const auto path = temporary_flv_path();
    FfmpegFlvSink sink(path.string());
    ASSERT_TRUE(sink.configure(make_video(), make_audio())) << sink.last_error();

    const auto video = make_packet(EncodedTrackKind::Video, 0, 0, 333'333,
        {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{2},
         std::byte{0x65}, std::byte{0x88}}, true);
    const auto audio = make_packet(EncodedTrackKind::Audio, 0, 0, 213'333,
        {std::byte{0x21}, std::byte{0x10}});
    ASSERT_EQ(sink.submit(video), EncodedSinkResult::Accepted);
    ASSERT_EQ(sink.submit(audio), EncodedSinkResult::Accepted);
    ASSERT_TRUE(sink.finalize()) << sink.last_error();

    sink.abort(); // Abort after successful finalization must remain idempotent.
    const auto state = sink.snapshot();
    EXPECT_TRUE(state.transport_finalized_cleanly());
    EXPECT_TRUE(state.reconciles());
    EXPECT_EQ(state.video.accepted, 1u);
    EXPECT_EQ(state.video.muxed, 1u);
    EXPECT_EQ(state.audio.accepted, 1u);
    EXPECT_EQ(state.audio.muxed, 1u);
    EXPECT_EQ(state.pending_bytes, 0u);
    EXPECT_GT(state.pending_bytes_high_watermark, 0u);
    EXPECT_GT(state.pending_packets_high_watermark, 0u);
    EXPECT_TRUE(std::filesystem::exists(path));
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST(FfmpegFlvSink, AbortAccountsAcceptedPacketsAsMuxedOrAbandoned) {
    const auto path = temporary_flv_path();
    FfmpegFlvSink sink(path.string());
    ASSERT_TRUE(sink.configure(make_video(), make_audio())) << sink.last_error();
    ASSERT_EQ(sink.submit(make_packet(EncodedTrackKind::Video, 0, 0, 333'333,
        {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{2},
         std::byte{0x65}, std::byte{0x88}}, true)), EncodedSinkResult::Accepted);
    ASSERT_EQ(sink.submit(make_packet(EncodedTrackKind::Audio, 0, 0, 213'333,
        {std::byte{0x21}, std::byte{0x10}})), EncodedSinkResult::Accepted);

    sink.abort();
    const auto state = sink.snapshot();
    EXPECT_TRUE(state.aborted);
    EXPECT_FALSE(state.transport_finalized_cleanly());
    EXPECT_TRUE(state.reconciles());
    EXPECT_EQ(state.video.accepted, state.video.muxed + state.video.abandoned);
    EXPECT_EQ(state.audio.accepted, state.audio.muxed + state.audio.abandoned);
    EXPECT_EQ(state.video.queued + state.video.in_flight, 0u);
    EXPECT_EQ(state.audio.queued + state.audio.in_flight, 0u);
    EXPECT_EQ(state.pending_bytes, 0u);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST(FfmpegFlvSink, ConcurrentFinalizeAndAbortRemainAccounted) {
    for (uint64_t iteration = 0; iteration < 4; ++iteration) {
        const auto path = temporary_flv_path();
        FfmpegFlvSink sink(path.string());
        ASSERT_TRUE(sink.configure(make_video(), make_audio())) << sink.last_error();
        ASSERT_EQ(sink.submit(make_packet(EncodedTrackKind::Video, 0, 0, 333'333,
            {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{2},
             std::byte{0x65}, std::byte{0x88}}, true)), EncodedSinkResult::Accepted);
        ASSERT_EQ(sink.submit(make_packet(EncodedTrackKind::Audio, 0, 0, 213'333,
            {std::byte{0x21}, std::byte{0x10}})), EncodedSinkResult::Accepted);

        std::thread finalizer([&] { (void)sink.finalize(); });
        std::thread canceller([&] { sink.abort(); });
        finalizer.join();
        canceller.join();

        const auto state = sink.snapshot();
        EXPECT_TRUE(state.reconciles());
        EXPECT_EQ(state.video.queued + state.video.in_flight, 0u);
        EXPECT_EQ(state.audio.queued + state.audio.in_flight, 0u);
        EXPECT_EQ(state.pending_bytes, 0u);
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
}

} // namespace
} // namespace sr
