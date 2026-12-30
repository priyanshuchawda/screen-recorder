#include "streaming/gst_enhanced_rtmp_sink.h"

#include <array>
#include <memory>
#include <vector>

#include <gtest/gtest.h>

namespace {

sr::EncodedTrackFormat video_format(sr::EncodedCodec codec,
                                    sr::EncodedFraming framing) {
  sr::EncodedTrackFormat format;
  format.kind = sr::EncodedTrackKind::Video;
  format.codec = codec;
  format.framing = framing;
  format.width = 1280;
  format.height = 720;
  format.frame_rate_num = 30;
  format.frame_rate_den = 1;
  format.codec_data =
      std::make_shared<const std::vector<std::byte>>(std::vector<std::byte>{
          std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}});
  return format;
}

sr::EncodedTrackFormat audio_format() {
  sr::EncodedTrackFormat format;
  format.kind = sr::EncodedTrackKind::Audio;
  format.codec = sr::EncodedCodec::AacLc;
  format.framing = sr::EncodedFraming::AacRaw;
  format.sample_rate = 48000;
  format.channels = 2;
  format.codec_data = std::make_shared<const std::vector<std::byte>>(
      std::vector<std::byte>{std::byte{0x11}, std::byte{0x90}});
  return format;
}

TEST(GstEnhancedRtmpSink, AcceptsHvc1HevcAndRawAacOnly) {
  EXPECT_TRUE(sr::fedora::GstEnhancedRtmpSink::supports(
      video_format(sr::EncodedCodec::H265, sr::EncodedFraming::H265Hvc1),
      audio_format()));
  EXPECT_FALSE(sr::fedora::GstEnhancedRtmpSink::supports(
      video_format(sr::EncodedCodec::H264, sr::EncodedFraming::H264Avcc),
      audio_format()));
}

TEST(GstEnhancedRtmpSink, AggregateQueuePolicyBoundsBytesPacketsAndMediaTime) {
  EXPECT_TRUE(sr::fedora::rtmp_queue_budget_allows(
      {.bytes = 400, .buffers = 3, .time_ns = 400}, 100, 100, 500, 4, 500));
  EXPECT_FALSE(sr::fedora::rtmp_queue_budget_allows(
      {.bytes = 450, .buffers = 1, .time_ns = 1}, 100, 1, 500, 4, 500));
  EXPECT_FALSE(sr::fedora::rtmp_queue_budget_allows(
      {.bytes = 1, .buffers = 4, .time_ns = 1}, 1, 1, 500, 4, 500));
  EXPECT_FALSE(sr::fedora::rtmp_queue_budget_allows(
      {.bytes = 1, .buffers = 1, .time_ns = 450}, 1, 100, 500, 4, 500));
}

TEST(GstEnhancedRtmpSink, RejectsLegacyH264BeforeOpeningTransport) {
  gst_init(nullptr, nullptr);
  sr::fedora::GstEnhancedRtmpSink sink("rtmp://127.0.0.1:1935/live/test");
  EXPECT_FALSE(sink.configure(
      video_format(sr::EncodedCodec::H264, sr::EncodedFraming::H264Avcc),
      audio_format()));
  EXPECT_NE(sink.last_error().find("H.265/HVC1"), std::string::npos);
}

TEST(GstEnhancedRtmpSink, RejectsNonRtmpTransportBeforeOpening) {
  gst_init(nullptr, nullptr);
  sr::fedora::GstEnhancedRtmpSink sink("https://127.0.0.1/not-rtmp");
  EXPECT_FALSE(sink.configure(
      video_format(sr::EncodedCodec::H265, sr::EncodedFraming::H265Hvc1),
      audio_format()));
  EXPECT_FALSE(sink.last_error().empty());
}

TEST(GstEnhancedRtmpSink, ExposesRtmp2SinkAcknowledgementCounters) {
  gst_init(nullptr, nullptr);
  sr::fedora::GstEnhancedRtmpSink sink("rtmp://127.0.0.1:1/live/test");
  ASSERT_TRUE(sink.configure(
      video_format(sr::EncodedCodec::H265, sr::EncodedFraming::H265Hvc1),
      audio_format())) << sink.last_error();
  const auto stats = sink.transport_stats();
  EXPECT_TRUE(stats.available);
  EXPECT_EQ(stats.bytes_acked, 0U);
  const auto queue = sink.queue_usage();
  EXPECT_EQ(queue.bytes, 0U);
  EXPECT_EQ(queue.buffers, 0U);
  EXPECT_EQ(queue.time_ns, 0U);
  EXPECT_FALSE(sink.poll_transport_error().has_value());
  sink.abort();
}

} // namespace
