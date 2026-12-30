#include "streaming/gst_encoded_packet_adapter.h"

#include <array>
#include <cstring>
#include <string>

#include <gtest/gtest.h>

namespace {

class GstEncodedPacketAdapterTest : public ::testing::Test {
protected:
    static void SetUpTestSuite() { gst_init(nullptr, nullptr); }

    static GstBuffer* codec_buffer() {
        constexpr std::array<uint8_t, 4> data{0x12, 0x10, 0x00, 0x01};
        GstBuffer* buffer = gst_buffer_new_allocate(nullptr, data.size(), nullptr);
        gst_buffer_fill(buffer, 0, data.data(), data.size());
        return buffer;
    }

    static GstCaps* video_caps(const char* stream_format = "avc") {
        GstBuffer* codec_data = codec_buffer();
        GstCaps* caps = gst_caps_new_simple(
            "video/x-h264", "stream-format", G_TYPE_STRING, stream_format,
            "alignment", G_TYPE_STRING, "au", "width", G_TYPE_INT, 1280,
            "height", G_TYPE_INT, 720, "framerate", GST_TYPE_FRACTION, 30, 1,
            "codec_data", GST_TYPE_BUFFER, codec_data, nullptr);
        gst_buffer_unref(codec_data);
        return caps;
    }

    static GstCaps* h265_caps() {
        GstBuffer* codec_data = codec_buffer();
        GstCaps* caps = gst_caps_new_simple(
            "video/x-h265", "stream-format", G_TYPE_STRING, "hvc1",
            "alignment", G_TYPE_STRING, "au", "width", G_TYPE_INT, 1280,
            "height", G_TYPE_INT, 720, "framerate", GST_TYPE_FRACTION, 30, 1,
            "codec_data", GST_TYPE_BUFFER, codec_data, nullptr);
        gst_buffer_unref(codec_data);
        return caps;
    }

    static GstCaps* audio_caps() {
        GstBuffer* codec_data = codec_buffer();
        GstCaps* caps = gst_caps_new_simple(
            "audio/mpeg", "mpegversion", G_TYPE_INT, 4,
            "stream-format", G_TYPE_STRING, "raw", "rate", G_TYPE_INT, 44100,
            "channels", G_TYPE_INT, 2, "codec_data", GST_TYPE_BUFFER,
            codec_data, nullptr);
        gst_buffer_unref(codec_data);
        return caps;
    }

    static GstSample* sample(GstCaps* caps, bool keyframe = true,
                             GstClockTime segment_start = 0) {
        GstBuffer* buffer = gst_buffer_new_allocate(nullptr, 5, nullptr);
        constexpr std::array<uint8_t, 5> payload{0, 0, 0, 1, 0x65};
        gst_buffer_fill(buffer, 0, payload.data(), payload.size());
        GST_BUFFER_PTS(buffer) = 1'250'000'000;
        GST_BUFFER_DTS(buffer) = 1'200'000'000;
        GST_BUFFER_DURATION(buffer) = 33'333'333;
        if (!keyframe) GST_BUFFER_FLAG_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT);
        GstSegment segment;
        gst_segment_init(&segment, GST_FORMAT_TIME);
        segment.start = segment_start;
        segment.position = segment_start;
        GstSample* result = gst_sample_new(buffer, caps, &segment, nullptr);
        gst_buffer_unref(buffer);
        return result;
    }
};

TEST_F(GstEncodedPacketAdapterTest, ExtractsAvccVideoTrackAndCodecData) {
    GstCaps* caps = video_caps();
    const auto format = sr::fedora::encoded_track_format_from_caps(
        caps, sr::EncodedTrackKind::Video);
    ASSERT_TRUE(format);
    EXPECT_EQ(format->framing, sr::EncodedFraming::H264Avcc);
    EXPECT_EQ(format->width, 1280U);
    EXPECT_EQ(format->height, 720U);
    EXPECT_EQ(format->frame_rate_num, 30U);
    EXPECT_EQ(format->frame_rate_den, 1U);
    ASSERT_TRUE(format->codec_data);
    EXPECT_EQ(format->codec_data->size(), 4U);
    gst_caps_unref(caps);
}

TEST_F(GstEncodedPacketAdapterTest, ExtractsHvc1HevcTrackAndCodecData) {
    GstCaps* caps = h265_caps();
    std::string error;
    const auto format = sr::fedora::encoded_track_format_from_caps(
        caps, sr::EncodedTrackKind::Video, &error);
    ASSERT_TRUE(format) << error;
    EXPECT_EQ(format->codec, sr::EncodedCodec::H265);
    EXPECT_EQ(format->framing, sr::EncodedFraming::H265Hvc1);
    EXPECT_EQ(format->width, 1280U);
    EXPECT_EQ(format->height, 720U);
    EXPECT_EQ(format->codec_data->size(), 4U);
    gst_caps_unref(caps);
}

TEST_F(GstEncodedPacketAdapterTest, ExtractsRawAacTrackAndCodecData) {
    GstCaps* caps = audio_caps();
    const auto format = sr::fedora::encoded_track_format_from_caps(
        caps, sr::EncodedTrackKind::Audio);
    ASSERT_TRUE(format);
    EXPECT_EQ(format->framing, sr::EncodedFraming::AacRaw);
    EXPECT_EQ(format->sample_rate, 44100U);
    EXPECT_EQ(format->channels, 2U);
    ASSERT_TRUE(format->codec_data);
    EXPECT_EQ(format->codec_data->size(), 4U);
    gst_caps_unref(caps);
}

TEST_F(GstEncodedPacketAdapterTest, CopiesAvcAccessUnitAndRescalesTimestamps) {
    GstCaps* caps = video_caps();
    GstSample* source = sample(caps);
    std::string error;
    const auto packet = sr::fedora::encoded_packet_from_sample(
        source, sr::EncodedTrackKind::Video, 42, &error);
    ASSERT_TRUE(packet) << error;
    EXPECT_EQ(packet->sequence, 42U);
    EXPECT_EQ(packet->pts_100ns, 12'500'000);
    EXPECT_EQ(packet->dts_100ns, 12'000'000);
    EXPECT_EQ(packet->duration_100ns, 333'333);
    EXPECT_TRUE(packet->keyframe);
    ASSERT_TRUE(packet->payload);
    EXPECT_EQ(packet->payload->size(), 5U);
    EXPECT_EQ(std::to_integer<uint8_t>((*packet->payload)[4]), 0x65);
    EXPECT_TRUE(error.empty());
    gst_sample_unref(source);
    gst_caps_unref(caps);
}

TEST_F(GstEncodedPacketAdapterTest, ReadsDeltaFrameFlag) {
    GstCaps* caps = video_caps();
    GstSample* source = sample(caps, false);
    const auto packet = sr::fedora::encoded_packet_from_sample(
        source, sr::EncodedTrackKind::Video, 43);
    ASSERT_TRUE(packet);
    EXPECT_FALSE(packet->keyframe);
    gst_sample_unref(source);
    gst_caps_unref(caps);
}

TEST_F(GstEncodedPacketAdapterTest, ConvertsRawAacAccessUnit) {
    GstCaps* caps = audio_caps();
    GstSample* source = sample(caps);
    const auto packet = sr::fedora::encoded_packet_from_sample(
        source, sr::EncodedTrackKind::Audio, 46);
    ASSERT_TRUE(packet);
    EXPECT_EQ(packet->kind, sr::EncodedTrackKind::Audio);
    EXPECT_EQ(packet->codec, sr::EncodedCodec::AacLc);
    EXPECT_FALSE(packet->keyframe);
    EXPECT_EQ(packet->sequence, 46U);
    gst_sample_unref(source);
    gst_caps_unref(caps);
}

TEST_F(GstEncodedPacketAdapterTest, RejectsAnnexBWhenSinkContractNeedsAvcc) {
    GstCaps* caps = video_caps("byte-stream");
    std::string error;
    EXPECT_FALSE(sr::fedora::encoded_track_format_from_caps(
        caps, sr::EncodedTrackKind::Video, &error));
    EXPECT_FALSE(error.empty());
    gst_caps_unref(caps);
}

TEST_F(GstEncodedPacketAdapterTest, RejectsMissingTimestamp) {
    GstCaps* caps = video_caps();
    GstSample* source = sample(caps);
    GST_BUFFER_DTS(gst_sample_get_buffer(source)) = GST_CLOCK_TIME_NONE;
    std::string error;
    EXPECT_FALSE(sr::fedora::encoded_packet_from_sample(
        source, sr::EncodedTrackKind::Video, 44, &error));
    EXPECT_NE(error.find("running PTS, running DTS, and duration"), std::string::npos);
    gst_sample_unref(source);
    gst_caps_unref(caps);
}

TEST_F(GstEncodedPacketAdapterTest, ConvertsEncoderTimestampOffsetThroughSampleSegment) {
    GstCaps* caps = video_caps();
    GstSample* source = sample(caps, true, 1'200'000'000);
    const auto packet = sr::fedora::encoded_packet_from_sample(
        source, sr::EncodedTrackKind::Video, 45);
    ASSERT_TRUE(packet);
    EXPECT_EQ(packet->pts_100ns, 500'000);
    EXPECT_EQ(packet->dts_100ns, 0);
    gst_sample_unref(source);
    gst_caps_unref(caps);
}

} // namespace
