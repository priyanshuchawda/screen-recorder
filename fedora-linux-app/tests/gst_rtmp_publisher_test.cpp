#include "streaming/gst_rtmp_publisher.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;

struct FakeSinkState {
    std::mutex mutex;
    std::condition_variable changed;
    bool configured{};
    bool finalized{};
    bool aborted{};
    std::uint32_t reject_video_submissions{};
    std::vector<sr::EncodedTrackKind> packets;
};

class FakePacketSink final : public sr::EncodedPacketSink {
public:
    explicit FakePacketSink(std::shared_ptr<FakeSinkState> state) : state_(std::move(state)) {}

    bool configure(const sr::EncodedTrackFormat& video,
                   const sr::EncodedTrackFormat& audio) override {
        if (!video.is_valid() || !audio.is_valid()) return false;
        std::lock_guard lock{state_->mutex};
        state_->configured = true;
        state_->changed.notify_all();
        return true;
    }

    sr::EncodedSinkResult submit(const sr::EncodedPacket& packet) override {
        std::lock_guard lock{state_->mutex};
        if (packet.kind == sr::EncodedTrackKind::Video && state_->reject_video_submissions > 0) {
            --state_->reject_video_submissions;
            return sr::EncodedSinkResult::Backpressure;
        }
        state_->packets.push_back(packet.kind);
        state_->changed.notify_all();
        return sr::EncodedSinkResult::Accepted;
    }

    bool finalize() override {
        std::lock_guard lock{state_->mutex};
        state_->finalized = true;
        state_->changed.notify_all();
        return true;
    }

    void abort() noexcept override {
        std::lock_guard lock{state_->mutex};
        state_->aborted = true;
        state_->changed.notify_all();
    }

private:
    std::shared_ptr<FakeSinkState> state_;
};

class GstRtmpPublisherTest : public ::testing::Test {
protected:
    static void SetUpTestSuite() { gst_init(nullptr, nullptr); }

    static GstCaps* caps(sr::EncodedTrackKind kind, int width = 1280) {
        constexpr std::array<std::uint8_t, 4> codec_bytes{0x12, 0x10, 0x00, 0x01};
        GstBuffer* codec_data = gst_buffer_new_allocate(nullptr, codec_bytes.size(), nullptr);
        gst_buffer_fill(codec_data, 0, codec_bytes.data(), codec_bytes.size());
        GstCaps* result = nullptr;
        if (kind == sr::EncodedTrackKind::Video) {
            result = gst_caps_new_simple("video/x-h264",
                "stream-format", G_TYPE_STRING, "avc",
                "alignment", G_TYPE_STRING, "au",
                "width", G_TYPE_INT, width,
                "height", G_TYPE_INT, 720,
                "framerate", GST_TYPE_FRACTION, 30, 1,
                "codec_data", GST_TYPE_BUFFER, codec_data, nullptr);
        } else {
            result = gst_caps_new_simple("audio/mpeg",
                "mpegversion", G_TYPE_INT, 4,
                "stream-format", G_TYPE_STRING, "raw",
                "rate", G_TYPE_INT, 48000,
                "channels", G_TYPE_INT, 2,
                "codec_data", GST_TYPE_BUFFER, codec_data, nullptr);
        }
        gst_buffer_unref(codec_data);
        return result;
    }

    static GstSample* sample(GstCaps* sample_caps, bool keyframe = true) {
        GstBuffer* buffer = gst_buffer_new_allocate(nullptr, 5, nullptr);
        constexpr std::array<std::uint8_t, 5> payload{0, 0, 0, 1, 0x65};
        gst_buffer_fill(buffer, 0, payload.data(), payload.size());
        GST_BUFFER_PTS(buffer) = 1'250'000'000;
        GST_BUFFER_DTS(buffer) = 1'200'000'000;
        GST_BUFFER_DURATION(buffer) = 33'333'333;
        if (!keyframe) GST_BUFFER_FLAG_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT);
        GstSegment segment;
        gst_segment_init(&segment, GST_FORMAT_TIME);
        GstSample* result = gst_sample_new(buffer, sample_caps, &segment, nullptr);
        gst_buffer_unref(buffer);
        return result;
    }

    static bool wait_for(FakeSinkState& state, const std::function<bool()>& predicate) {
        std::unique_lock lock{state.mutex};
        return state.changed.wait_for(lock, 2s, predicate);
    }
};

TEST_F(GstRtmpPublisherTest, ConfiguresOffStreamingThreadsAndFinalizesBothTracks) {
    auto state = std::make_shared<FakeSinkState>();
    sr::fedora::GstRtmpPublisher publisher(std::make_unique<FakePacketSink>(state));
    GstCaps* video_caps = caps(sr::EncodedTrackKind::Video);
    GstCaps* audio_caps = caps(sr::EncodedTrackKind::Audio);
    GstSample* video = sample(video_caps);
    GstSample* audio = sample(audio_caps);

    EXPECT_TRUE(publisher.submit_sample(video, sr::EncodedTrackKind::Video));
    {
        std::lock_guard lock{state->mutex};
        EXPECT_FALSE(state->configured);
    }
    EXPECT_TRUE(publisher.submit_sample(audio, sr::EncodedTrackKind::Audio));
    publisher.finalize_async();
    ASSERT_TRUE(wait_for(*state, [&] { return state->finalized; }));

    const auto snapshot = publisher.snapshot();
    EXPECT_TRUE(snapshot.finished);
    EXPECT_FALSE(snapshot.failed);
    EXPECT_EQ(snapshot.accepted_packets, 2U);
    EXPECT_EQ(snapshot.submitted_packets, 2U);
    EXPECT_EQ(snapshot.dropped_packets, 0U);
    {
        std::lock_guard lock{state->mutex};
        ASSERT_EQ(state->packets.size(), 2U);
        EXPECT_EQ(state->packets[0], sr::EncodedTrackKind::Video);
        EXPECT_EQ(state->packets[1], sr::EncodedTrackKind::Audio);
    }
    gst_sample_unref(video);
    gst_sample_unref(audio);
    gst_caps_unref(video_caps);
    gst_caps_unref(audio_caps);
}

TEST_F(GstRtmpPublisherTest, EnforcesItsOwnPendingByteBudget) {
    auto state = std::make_shared<FakeSinkState>();
    sr::fedora::GstRtmpPublisher publisher(std::make_unique<FakePacketSink>(state), 4, 4);
    GstCaps* video_caps = caps(sr::EncodedTrackKind::Video);
    GstSample* video = sample(video_caps);
    EXPECT_FALSE(publisher.submit_sample(video, sr::EncodedTrackKind::Video));
    EXPECT_EQ(publisher.snapshot().dropped_packets, 1U);
    publisher.abort();
    gst_sample_unref(video);
    gst_caps_unref(video_caps);
}

TEST_F(GstRtmpPublisherTest, ResumesVideoSubmissionAtNextKeyframeAfterSinkBackpressure) {
    auto state = std::make_shared<FakeSinkState>();
    state->reject_video_submissions = 1;
    sr::fedora::GstRtmpPublisher publisher(std::make_unique<FakePacketSink>(state));
    GstCaps* video_caps = caps(sr::EncodedTrackKind::Video);
    GstCaps* audio_caps = caps(sr::EncodedTrackKind::Audio);
    GstSample* video_keyframe = sample(video_caps, true);
    GstSample* audio = sample(audio_caps);
    GstSample* video_delta = sample(video_caps, false);
    GstSample* next_keyframe = sample(video_caps, true);

    ASSERT_TRUE(publisher.submit_sample(video_keyframe, sr::EncodedTrackKind::Video));
    ASSERT_TRUE(publisher.submit_sample(audio, sr::EncodedTrackKind::Audio));
    ASSERT_TRUE(publisher.submit_sample(video_delta, sr::EncodedTrackKind::Video));
    ASSERT_TRUE(publisher.submit_sample(next_keyframe, sr::EncodedTrackKind::Video));
    publisher.finalize_async();
    ASSERT_TRUE(wait_for(*state, [&] { return state->finalized; }));

    const auto snapshot = publisher.snapshot();
    EXPECT_EQ(snapshot.accepted_packets, 4U);
    EXPECT_EQ(snapshot.submitted_packets, 2U);
    EXPECT_EQ(snapshot.dropped_packets, 2U);
    {
        std::lock_guard lock{state->mutex};
        ASSERT_EQ(state->packets.size(), 2U);
        EXPECT_EQ(state->packets[0], sr::EncodedTrackKind::Audio);
        EXPECT_EQ(state->packets[1], sr::EncodedTrackKind::Video);
    }
    gst_sample_unref(video_keyframe);
    gst_sample_unref(audio);
    gst_sample_unref(video_delta);
    gst_sample_unref(next_keyframe);
    gst_caps_unref(video_caps);
    gst_caps_unref(audio_caps);
}

}  // namespace
