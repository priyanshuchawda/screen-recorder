#include "streaming/gst_rtmp_publisher.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

struct FakeSinkState {
    std::mutex mutex;
    std::condition_variable changed;
    bool configured{};
    bool finalized{};
    bool aborted{};
    bool block_finalize{};
    bool finalize_entered{};
    bool cancel_requested{};
    bool reconnect_entered{};
    bool reconnected{};
    bool block_reconnect{};
    bool reconnect_ok{true};
    std::optional<std::string> transport_error;
    std::uint32_t reject_video_submissions{};
    std::chrono::milliseconds submit_delay{};
    sr::EncodedSinkQueueUsage queued_usage{};
    std::uint64_t transport_polls{};
    std::vector<sr::EncodedTrackKind> packets;
    std::vector<std::uint64_t> sequences;
    std::vector<std::pair<std::int64_t, std::int64_t>> timestamps;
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
        std::chrono::milliseconds delay;
        {
            std::lock_guard lock{state_->mutex};
            delay = state_->submit_delay;
        }
        if (delay.count() > 0) std::this_thread::sleep_for(delay);
        std::lock_guard lock{state_->mutex};
        if (packet.kind == sr::EncodedTrackKind::Video && state_->reject_video_submissions > 0) {
            --state_->reject_video_submissions;
            return sr::EncodedSinkResult::Backpressure;
        }
        state_->packets.push_back(packet.kind);
        state_->sequences.push_back(packet.sequence);
        state_->timestamps.emplace_back(packet.pts_100ns, packet.dts_100ns);
        state_->changed.notify_all();
        return sr::EncodedSinkResult::Accepted;
    }

    std::optional<std::string> poll_transport_error() override {
        std::lock_guard lock{state_->mutex};
        ++state_->transport_polls;
        state_->changed.notify_all();
        auto error = std::move(state_->transport_error);
        state_->transport_error.reset();
        return error;
    }

    bool reconnect() override {
        std::unique_lock lock{state_->mutex};
        state_->reconnect_entered = true;
        state_->changed.notify_all();
        if (state_->block_reconnect)
            state_->changed.wait(lock, [&] { return state_->cancel_requested; });
        state_->reconnected = state_->reconnect_ok && !state_->cancel_requested;
        state_->changed.notify_all();
        return state_->reconnected;
    }

    sr::EncodedSinkQueueUsage queue_usage() const override {
        std::lock_guard lock{state_->mutex};
        return state_->queued_usage;
    }

    bool finalize() override {
        std::unique_lock lock{state_->mutex};
        if (state_->block_finalize) {
            state_->finalize_entered = true;
            state_->changed.notify_all();
            state_->changed.wait(lock, [&] { return state_->cancel_requested; });
            return false;
        }
        state_->finalized = true;
        state_->changed.notify_all();
        return true;
    }

    void request_cancel() noexcept override {
        std::lock_guard lock{state_->mutex};
        state_->cancel_requested = true;
        state_->changed.notify_all();
    }

    void abort() noexcept override {
        std::lock_guard lock{state_->mutex};
        state_->aborted = true;
        state_->cancel_requested = true;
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

    static GstSample* sample(GstCaps* sample_caps, bool keyframe = true,
                             GstClockTime timestamp = 1'250'000'000,
                             bool discontinuity = false) {
        GstBuffer* buffer = gst_buffer_new_allocate(nullptr, 5, nullptr);
        constexpr std::array<std::uint8_t, 5> payload{0, 0, 0, 1, 0x65};
        gst_buffer_fill(buffer, 0, payload.data(), payload.size());
        GST_BUFFER_PTS(buffer) = timestamp;
        GST_BUFFER_DTS(buffer) = timestamp - 50'000'000;
        GST_BUFFER_DURATION(buffer) = 33'333'333;
        if (!keyframe) GST_BUFFER_FLAG_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT);
        if (discontinuity) GST_BUFFER_FLAG_SET(buffer, GST_BUFFER_FLAG_DISCONT);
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

TEST_F(GstRtmpPublisherTest, AggregateByteBudgetIncludesSinkQueue) {
    auto state = std::make_shared<FakeSinkState>();
    state->queued_usage = {4, 0, 0};
    sr::fedora::GstRtmpPublisher publisher(
        std::make_unique<FakePacketSink>(state), 8, 2, 8'000'000'000ULL);
    GstCaps* video_caps = caps(sr::EncodedTrackKind::Video);
    GstSample* video = sample(video_caps);

    EXPECT_FALSE(publisher.submit_sample(video, sr::EncodedTrackKind::Video));
    const auto snapshot = publisher.snapshot();
    EXPECT_EQ(snapshot.dropped_packets, 1U);
    EXPECT_EQ(snapshot.accepted_packets, 0U);
    EXPECT_EQ(snapshot.aggregate_queued_bytes, 4U);
    publisher.abort();
    gst_sample_unref(video);
    gst_caps_unref(video_caps);
}

TEST_F(GstRtmpPublisherTest, AggregatePacketBudgetIncludesSinkQueue) {
    auto state = std::make_shared<FakeSinkState>();
    state->queued_usage = {0, 1, 0};
    sr::fedora::GstRtmpPublisher publisher(
        std::make_unique<FakePacketSink>(state), 1024, 1, 8'000'000'000ULL);
    GstCaps* video_caps = caps(sr::EncodedTrackKind::Video);
    GstSample* video = sample(video_caps);

    EXPECT_FALSE(publisher.submit_sample(video, sr::EncodedTrackKind::Video));
    const auto snapshot = publisher.snapshot();
    EXPECT_EQ(snapshot.accepted_packets, 0U);
    EXPECT_EQ(snapshot.aggregate_queued_packets, 1U);
    publisher.abort();
    gst_sample_unref(video);
    gst_caps_unref(video_caps);
}

TEST_F(GstRtmpPublisherTest, AggregateDurationBudgetIncludesSinkQueue) {
    auto state = std::make_shared<FakeSinkState>();
    state->queued_usage = {0, 0, 7'990'000'000ULL};
    sr::fedora::GstRtmpPublisher publisher(
        std::make_unique<FakePacketSink>(state), 1024, 512, 8'000'000'000ULL);
    GstCaps* video_caps = caps(sr::EncodedTrackKind::Video);
    GstSample* video = sample(video_caps);

    EXPECT_FALSE(publisher.submit_sample(video, sr::EncodedTrackKind::Video));
    const auto snapshot = publisher.snapshot();
    EXPECT_EQ(snapshot.accepted_packets, 0U);
    EXPECT_EQ(snapshot.aggregate_queued_time_ns, 7'990'000'000ULL);
    publisher.abort();
    gst_sample_unref(video);
    gst_caps_unref(video_caps);
}

TEST_F(GstRtmpPublisherTest, TransportPollingDoesNotConsumeQueuedPackets) {
    auto state = std::make_shared<FakeSinkState>();
    state->submit_delay = 10ms;
    sr::fedora::GstRtmpPublisher publisher(std::make_unique<FakePacketSink>(state));
    GstCaps* video_caps = caps(sr::EncodedTrackKind::Video);
    GstCaps* audio_caps = caps(sr::EncodedTrackKind::Audio);
    std::vector<GstSample*> video_samples;
    for (std::uint64_t i = 0; i < 30; ++i) {
        video_samples.push_back(sample(video_caps, true,
            1'250'000'000 + static_cast<GstClockTime>(i) * 33'333'333));
        ASSERT_TRUE(publisher.submit_sample(video_samples.back(),
                                             sr::EncodedTrackKind::Video));
    }
    GstSample* audio = sample(audio_caps);
    ASSERT_TRUE(publisher.submit_sample(audio, sr::EncodedTrackKind::Audio));
    publisher.finalize_async();
    ASSERT_TRUE(wait_for(*state, [&] { return state->finalized; }));

    const auto snapshot = publisher.snapshot();
    ASSERT_GT(snapshot.accepted_packets, 0U);
    EXPECT_EQ(snapshot.accepted_packets, 31U);
    EXPECT_EQ(snapshot.submitted_packets, 31U);
    EXPECT_EQ(snapshot.dropped_packets, 0U);
    EXPECT_EQ(snapshot.pending_packets, 0U);
    {
        std::lock_guard lock{state->mutex};
        EXPECT_GT(state->transport_polls, 0U);
        ASSERT_EQ(state->sequences.size(), 31U);
        for (std::uint64_t i = 0; i < 30; ++i)
            EXPECT_EQ(state->sequences[static_cast<std::size_t>(i)], i);
    }
    for (auto* item : video_samples) gst_sample_unref(item);
    gst_sample_unref(audio);
    gst_caps_unref(video_caps);
    gst_caps_unref(audio_caps);
}

TEST_F(GstRtmpPublisherTest, TransportErrorReconnectsAndRequestsFreshKeyframe) {
    auto state = std::make_shared<FakeSinkState>();
    state->transport_error = "simulated transport interruption";
    sr::fedora::GstRtmpPublisher publisher(std::make_unique<FakePacketSink>(state));
    GstCaps* video_caps = caps(sr::EncodedTrackKind::Video);
    GstCaps* audio_caps = caps(sr::EncodedTrackKind::Audio);
    GstSample* first_video = sample(video_caps);
    GstSample* audio = sample(audio_caps);
    ASSERT_TRUE(publisher.submit_sample(first_video, sr::EncodedTrackKind::Video));
    ASSERT_TRUE(publisher.submit_sample(audio, sr::EncodedTrackKind::Audio));
    ASSERT_TRUE(wait_for(*state, [&] { return state->configured; }));
    ASSERT_TRUE(wait_for(*state, [&] { return state->reconnected; }));

    GstSample* delta = sample(video_caps, false, 1'283'333'333);
    bool request_keyframe = false;
    EXPECT_FALSE(publisher.submit_sample(delta, sr::EncodedTrackKind::Video,
                                         &request_keyframe));
    EXPECT_TRUE(request_keyframe);
    GstSample* keyframe = sample(video_caps, true, 1'316'666'666);
    ASSERT_TRUE(publisher.submit_sample(keyframe, sr::EncodedTrackKind::Video));
    publisher.finalize_async();
    ASSERT_TRUE(wait_for(*state, [&] { return state->finalized; }));

    const auto snapshot = publisher.snapshot();
    EXPECT_FALSE(snapshot.failed);
    EXPECT_EQ(snapshot.accepted_packets, 3U);
    EXPECT_EQ(snapshot.submitted_packets, 3U);
    EXPECT_EQ(snapshot.dropped_packets, 1U);
    {
        std::lock_guard lock{state->mutex};
        ASSERT_EQ(state->timestamps.size(), 3U);
        EXPECT_EQ(state->packets.back(), sr::EncodedTrackKind::Video);
        EXPECT_EQ(state->timestamps.back().first, 500'000);
        EXPECT_EQ(state->timestamps.back().second, 0);
    }
    gst_sample_unref(first_video);
    gst_sample_unref(audio);
    gst_sample_unref(delta);
    gst_sample_unref(keyframe);
    gst_caps_unref(video_caps);
    gst_caps_unref(audio_caps);
}

TEST_F(GstRtmpPublisherTest, CancellationInterruptsReconnectWithoutFailure) {
    auto state = std::make_shared<FakeSinkState>();
    state->transport_error = "simulated transport interruption";
    state->block_reconnect = true;
    sr::fedora::GstRtmpPublisher publisher(std::make_unique<FakePacketSink>(state));
    GstCaps* video_caps = caps(sr::EncodedTrackKind::Video);
    GstCaps* audio_caps = caps(sr::EncodedTrackKind::Audio);
    GstSample* video = sample(video_caps);
    GstSample* audio = sample(audio_caps);
    ASSERT_TRUE(publisher.submit_sample(video, sr::EncodedTrackKind::Video));
    ASSERT_TRUE(publisher.submit_sample(audio, sr::EncodedTrackKind::Audio));
    ASSERT_TRUE(wait_for(*state, [&] { return state->reconnect_entered; }));

    publisher.abort();
    ASSERT_TRUE(wait_for(*state, [&] { return state->aborted; }));
    EXPECT_TRUE(publisher.snapshot().finished);
    EXPECT_FALSE(publisher.snapshot().failed);
    gst_sample_unref(video);
    gst_sample_unref(audio);
    gst_caps_unref(video_caps);
    gst_caps_unref(audio_caps);
}

TEST_F(GstRtmpPublisherTest, CancellationInterruptsInFlightFinalizeWithoutFailure) {
    auto state = std::make_shared<FakeSinkState>();
    state->block_finalize = true;
    sr::fedora::GstRtmpPublisher publisher(std::make_unique<FakePacketSink>(state));
    GstCaps* video_caps = caps(sr::EncodedTrackKind::Video);
    GstCaps* audio_caps = caps(sr::EncodedTrackKind::Audio);
    GstSample* video = sample(video_caps);
    GstSample* audio = sample(audio_caps);
    ASSERT_TRUE(publisher.submit_sample(video, sr::EncodedTrackKind::Video));
    ASSERT_TRUE(publisher.submit_sample(audio, sr::EncodedTrackKind::Audio));
    publisher.finalize_async();
    ASSERT_TRUE(wait_for(*state, [&] { return state->finalize_entered; }));

    const auto began = std::chrono::steady_clock::now();
    publisher.abort();
    EXPECT_LT(std::chrono::steady_clock::now() - began, 500ms);
    ASSERT_TRUE(wait_for(*state, [&] { return state->aborted; }));
    const auto snapshot = publisher.snapshot();
    EXPECT_TRUE(snapshot.finished);
    EXPECT_FALSE(snapshot.failed);
    EXPECT_EQ(snapshot.submitted_packets, 2U);
    EXPECT_EQ(snapshot.dropped_packets, 0U);

    gst_sample_unref(video);
    gst_sample_unref(audio);
    gst_caps_unref(video_caps);
    gst_caps_unref(audio_caps);
}

TEST_F(GstRtmpPublisherTest, RejectsAndAbortsOnVideoCapsChangeAfterConfiguration) {
    auto state = std::make_shared<FakeSinkState>();
    sr::fedora::GstRtmpPublisher publisher(std::make_unique<FakePacketSink>(state));
    GstCaps* video_caps = caps(sr::EncodedTrackKind::Video);
    GstCaps* audio_caps = caps(sr::EncodedTrackKind::Audio);
    GstCaps* changed_video_caps = caps(sr::EncodedTrackKind::Video, 1920);
    GstSample* video = sample(video_caps);
    GstSample* audio = sample(audio_caps);
    GstSample* changed_video = sample(changed_video_caps);

    ASSERT_TRUE(publisher.submit_sample(video, sr::EncodedTrackKind::Video));
    ASSERT_TRUE(publisher.submit_sample(audio, sr::EncodedTrackKind::Audio));
    ASSERT_TRUE(wait_for(*state, [&] { return state->configured; }));
    EXPECT_FALSE(publisher.submit_sample(changed_video, sr::EncodedTrackKind::Video));
    ASSERT_TRUE(wait_for(*state, [&] { return state->aborted; }));
    EXPECT_TRUE(publisher.snapshot().failed);
    EXPECT_NE(publisher.last_error().find("format changed"), std::string::npos);

    gst_sample_unref(video);
    gst_sample_unref(audio);
    gst_sample_unref(changed_video);
    gst_caps_unref(video_caps);
    gst_caps_unref(audio_caps);
    gst_caps_unref(changed_video_caps);
}

TEST_F(GstRtmpPublisherTest, ResumesVideoSubmissionAtNextKeyframeAfterSinkBackpressure) {
    auto state = std::make_shared<FakeSinkState>();
    state->reject_video_submissions = 1;
    sr::fedora::GstRtmpPublisher publisher(std::make_unique<FakePacketSink>(state));
    GstCaps* video_caps = caps(sr::EncodedTrackKind::Video);
    GstCaps* audio_caps = caps(sr::EncodedTrackKind::Audio);
    GstSample* video_keyframe = sample(video_caps, true);
    GstSample* audio = sample(audio_caps);
    GstSample* video_delta = sample(video_caps, false, 1'283'333'333);
    GstSample* next_keyframe = sample(video_caps, true, 1'316'666'666);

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

TEST_F(GstRtmpPublisherTest, TimestampGapDropsVideoUntilNextKeyframe) {
    auto state = std::make_shared<FakeSinkState>();
    sr::fedora::GstRtmpPublisher publisher(std::make_unique<FakePacketSink>(state));
    GstCaps* video_caps = caps(sr::EncodedTrackKind::Video);
    GstCaps* audio_caps = caps(sr::EncodedTrackKind::Audio);
    GstSample* first_keyframe = sample(video_caps, true, 1'250'000'000);
    GstSample* audio = sample(audio_caps, true, 1'250'000'000);
    GstSample* after_gap = sample(video_caps, false, 2'250'000'000);
    GstSample* delta = sample(video_caps, false, 2'283'333'333);
    GstSample* recovery_keyframe = sample(video_caps, true, 2'316'666'666);
    GstSample* audio_after_gap = sample(audio_caps, true, 3'000'000'000);

    ASSERT_TRUE(publisher.submit_sample(first_keyframe, sr::EncodedTrackKind::Video));
    ASSERT_TRUE(publisher.submit_sample(audio, sr::EncodedTrackKind::Audio));
    bool request_keyframe = false;
    EXPECT_FALSE(publisher.submit_sample(after_gap, sr::EncodedTrackKind::Video, &request_keyframe));
    EXPECT_TRUE(request_keyframe);
    request_keyframe = false;
    EXPECT_FALSE(publisher.submit_sample(delta, sr::EncodedTrackKind::Video, &request_keyframe));
    EXPECT_FALSE(request_keyframe);
    ASSERT_TRUE(publisher.submit_sample(recovery_keyframe, sr::EncodedTrackKind::Video));
    ASSERT_TRUE(publisher.submit_sample(audio_after_gap, sr::EncodedTrackKind::Audio));
    publisher.finalize_async();
    ASSERT_TRUE(wait_for(*state, [&] { return state->finalized; }));

    const auto snapshot = publisher.snapshot();
    EXPECT_EQ(snapshot.video_discontinuities, 1U);
    EXPECT_EQ(snapshot.audio_discontinuities, 1U);
    EXPECT_GT(snapshot.video_missing_duration_100ns, 0U);
    EXPECT_GT(snapshot.audio_missing_duration_100ns, 0U);
    EXPECT_EQ(snapshot.dropped_packets, 2U);
    {
        std::lock_guard lock{state->mutex};
        ASSERT_EQ(state->packets.size(), 4U);
        EXPECT_EQ(state->packets[0], sr::EncodedTrackKind::Video);
        EXPECT_EQ(state->packets[1], sr::EncodedTrackKind::Audio);
        EXPECT_EQ(state->packets[2], sr::EncodedTrackKind::Video);
        EXPECT_EQ(state->packets[3], sr::EncodedTrackKind::Audio);
    }
    for (GstSample* item : {first_keyframe, audio, after_gap, delta, recovery_keyframe, audio_after_gap})
        gst_sample_unref(item);
    gst_caps_unref(video_caps);
    gst_caps_unref(audio_caps);
}

TEST_F(GstRtmpPublisherTest, ExplicitUpstreamDropStartsVideoKeyframeRecovery) {
    auto state = std::make_shared<FakeSinkState>();
    sr::fedora::GstRtmpPublisher publisher(std::make_unique<FakePacketSink>(state));
    GstCaps* video_caps = caps(sr::EncodedTrackKind::Video);
    GstCaps* audio_caps = caps(sr::EncodedTrackKind::Audio);
    GstSample* first_keyframe = sample(video_caps, true, 1'250'000'000);
    GstSample* audio = sample(audio_caps, true, 1'250'000'000);
    GstSample* dropped_boundary_delta = sample(video_caps, false, 1'283'333'333);
    GstSample* following_delta = sample(video_caps, false, 1'316'666'666);
    GstSample* recovery_keyframe = sample(video_caps, true, 1'350'000'000);

    ASSERT_TRUE(publisher.submit_sample(first_keyframe, sr::EncodedTrackKind::Video));
    ASSERT_TRUE(publisher.submit_sample(audio, sr::EncodedTrackKind::Audio));
    bool request_keyframe = false;
    EXPECT_FALSE(publisher.submit_sample(dropped_boundary_delta,
        sr::EncodedTrackKind::Video, &request_keyframe, true));
    EXPECT_TRUE(request_keyframe);
    request_keyframe = false;
    EXPECT_FALSE(publisher.submit_sample(following_delta,
        sr::EncodedTrackKind::Video, &request_keyframe));
    EXPECT_FALSE(request_keyframe);
    ASSERT_TRUE(publisher.submit_sample(recovery_keyframe, sr::EncodedTrackKind::Video));
    publisher.finalize_async();
    ASSERT_TRUE(wait_for(*state, [&] { return state->finalized; }));

    const auto snapshot = publisher.snapshot();
    EXPECT_EQ(snapshot.video_discontinuities, 1U);
    EXPECT_EQ(snapshot.dropped_packets, 2U);
    {
        std::lock_guard lock{state->mutex};
        ASSERT_EQ(state->packets.size(), 3U);
        EXPECT_EQ(state->packets[0], sr::EncodedTrackKind::Video);
        EXPECT_EQ(state->packets[1], sr::EncodedTrackKind::Audio);
        EXPECT_EQ(state->packets[2], sr::EncodedTrackKind::Video);
    }
    for (GstSample* item : {first_keyframe, audio, dropped_boundary_delta,
                            following_delta, recovery_keyframe})
        gst_sample_unref(item);
    gst_caps_unref(video_caps);
    gst_caps_unref(audio_caps);
}

}  // namespace
