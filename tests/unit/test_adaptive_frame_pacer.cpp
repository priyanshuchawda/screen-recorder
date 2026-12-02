#include <gtest/gtest.h>

#include <cstdint>
#include <limits>

#include "sync/adaptive_frame_pacer.h"

namespace {
constexpr int64_t kMs = 10'000;

sr::AdaptiveFramePacer make_pacer(uint32_t fps = 60,
                                  int64_t max_static_ms = 250) {
    return sr::AdaptiveFramePacer({fps, max_static_ms * kMs});
}
}

TEST(AdaptiveFramePacer, OpeningFrameIsScheduledWithoutASecondCapture) {
    auto pacer = make_pacer();
    const auto update = pacer.observe_capture(7, 0, false);

    ASSERT_EQ(update.status, sr::AdaptiveFrameStatus::Scheduled);
    ASSERT_TRUE(update.scheduled.has_value());
    EXPECT_EQ(update.scheduled->source_capture_id, 7u);
    EXPECT_EQ(update.scheduled->kind, sr::AdaptiveFrameKind::Opening);
    EXPECT_EQ(update.scheduled->pts_100ns, 0);
    EXPECT_FALSE(update.scheduled->duration_100ns.has_value());
}

TEST(AdaptiveOpeningAdmission, RetriesPacerOwnedOpeningThroughAdvance) {
    sr::AdaptiveFramePacer pacer({60, 5'000'000});
    sr::AdaptiveOpeningAdmission admission;

    const auto blocked = admission.observe(pacer, 41, 0, false, 0);
    EXPECT_EQ(blocked.status, sr::AdaptiveFrameStatus::EncoderUnavailable);
    EXPECT_TRUE(admission.registered_with_pacer());

    // Model pause-before-first-encode: the controller does not advance the
    // opening while paused, then resumes after capacity becomes available.
    const auto resumed = admission.retry(pacer, 41, 0, true, 0);
    ASSERT_EQ(resumed.status, sr::AdaptiveFrameStatus::Scheduled);
    ASSERT_TRUE(resumed.scheduled.has_value());
    EXPECT_EQ(resumed.scheduled->source_capture_id, 41u);
    EXPECT_EQ(resumed.scheduled->kind, sr::AdaptiveFrameKind::Opening);
    EXPECT_FALSE(admission.registered_with_pacer());
}

TEST(AdaptiveOpeningAdmission, ControllerRetainedOpeningIsObservedOnceWhenResumed) {
    sr::AdaptiveFramePacer pacer({60, 5'000'000});
    sr::AdaptiveOpeningAdmission admission;

    // A capture held only by the controller (for example, while paused or
    // before the shared origin becomes current) has not yet reached the pacer.
    const auto resumed = admission.retry(pacer, 73, 0, true, 0);
    ASSERT_EQ(resumed.status, sr::AdaptiveFrameStatus::Scheduled);
    ASSERT_TRUE(resumed.scheduled.has_value());
    EXPECT_EQ(resumed.scheduled->source_capture_id, 73u);
    EXPECT_EQ(resumed.scheduled->kind, sr::AdaptiveFrameKind::Opening);
    EXPECT_FALSE(admission.registered_with_pacer());
}

TEST(AdaptiveOpeningAdmission, DoesNotArmExpiredAudioDeadlineBeforeOpening) {
    EXPECT_FALSE(sr::adaptive_next_wait_deadline(true, std::nullopt, 0).has_value());
    EXPECT_EQ(sr::adaptive_next_wait_deadline(true, 250, 0), std::nullopt);
}

TEST(AdaptiveOpeningAdmission, SelectsEarliestStreamDeadlineAfterOpening) {
    EXPECT_EQ(sr::adaptive_next_wait_deadline(false, 250, 100),
              std::optional<int64_t>(100));
    EXPECT_EQ(sr::adaptive_next_wait_deadline(false, 250, std::nullopt),
              std::optional<int64_t>(250));
}

TEST(AdaptiveFramePacer, FutureCaptureWaitsUntilItsTimestampBeforeScheduling) {
    auto pacer = make_pacer(60, 1'000);
    ASSERT_TRUE(pacer.observe_capture(1, 0, false, true, 0).scheduled.has_value());

    const auto future = pacer.observe_capture(2, 250 * kMs, true, true, 240 * kMs);
    EXPECT_EQ(future.status, sr::AdaptiveFrameStatus::FutureCapture);
    EXPECT_FALSE(future.scheduled.has_value());
    EXPECT_EQ(pacer.next_deadline_pts(), std::optional<int64_t>(250 * kMs));
    EXPECT_EQ(pacer.advance(249 * kMs).status, sr::AdaptiveFrameStatus::NoDueSample);
    const auto due = pacer.advance(250 * kMs);
    ASSERT_TRUE(due.scheduled.has_value());
    EXPECT_EQ(due.scheduled->source_capture_id, 2u);
    EXPECT_EQ(due.scheduled->pts_100ns, 250 * kMs);
    ASSERT_TRUE(due.finalized.has_value());
    EXPECT_EQ(due.finalized->duration_100ns, 250 * kMs);
}

TEST(AdaptiveFramePacer, EarlierHeartbeatUsesLastAdmittedImageBeforeFutureChange) {
    auto pacer = make_pacer(60, 500);
    ASSERT_TRUE(pacer.observe_capture(10, 0, false, true, 0).scheduled.has_value());

    const auto future = pacer.observe_capture(11, 700 * kMs, true, true, 600 * kMs);
    EXPECT_EQ(future.status, sr::AdaptiveFrameStatus::FutureCapture);
    EXPECT_EQ(pacer.next_deadline_pts(), std::optional<int64_t>(500 * kMs));

    const auto heartbeat = pacer.advance(500 * kMs);
    ASSERT_TRUE(heartbeat.finalized.has_value());
    ASSERT_TRUE(heartbeat.scheduled.has_value());
    EXPECT_EQ(heartbeat.scheduled->kind, sr::AdaptiveFrameKind::StaticHeartbeat);
    EXPECT_EQ(heartbeat.scheduled->source_capture_id, 10u);
    EXPECT_EQ(heartbeat.scheduled->source_pts_100ns, 0);
    EXPECT_EQ(heartbeat.scheduled->pts_100ns, 500 * kMs);
    EXPECT_EQ(pacer.next_deadline_pts(), std::optional<int64_t>(700 * kMs));

    const auto changed = pacer.advance(700 * kMs);
    ASSERT_TRUE(changed.finalized.has_value());
    ASSERT_TRUE(changed.scheduled.has_value());
    EXPECT_EQ(changed.scheduled->kind, sr::AdaptiveFrameKind::ContentChange);
    EXPECT_EQ(changed.scheduled->source_capture_id, 11u);
    EXPECT_EQ(changed.scheduled->pts_100ns, 700 * kMs);
}

TEST(AdaptiveFramePacer, FutureOpeningRemainsPendingUntilSharedClockReachesOrigin) {
    auto pacer = make_pacer();
    EXPECT_EQ(pacer.observe_capture(77, 50 * kMs, false, true, 49 * kMs).status,
              sr::AdaptiveFrameStatus::FutureCapture);
    EXPECT_EQ(pacer.next_deadline_pts(), std::optional<int64_t>(50 * kMs));
    EXPECT_EQ(pacer.advance(49 * kMs).status, sr::AdaptiveFrameStatus::NoDueSample);
    const auto opened = pacer.advance(50 * kMs);
    ASSERT_TRUE(opened.scheduled.has_value());
    EXPECT_EQ(opened.scheduled->source_capture_id, 77u);
    EXPECT_EQ(opened.scheduled->kind, sr::AdaptiveFrameKind::Opening);
}

TEST(AdaptiveFramePacer, SharedClockAheadOfOpeningOriginIsUnavailableNotClamped) {
    EXPECT_EQ(sr::try_media_pts_since_origin(999, 1'000), std::nullopt);
    EXPECT_EQ(sr::try_media_pts_since_origin(1'000, 1'000), std::optional<int64_t>(0));
    EXPECT_EQ(sr::try_media_pts_since_origin(1'250, 1'000), std::optional<int64_t>(250));
}

TEST(AdaptiveFramePacer, StopBeforeFutureCaptureCancelsItAndClosesAtCutoff) {
    auto pacer = make_pacer(60, 1'000);
    ASSERT_TRUE(pacer.observe_capture(1, 0, false, true, 0).scheduled.has_value());
    EXPECT_EQ(pacer.observe_capture(2, 700 * kMs, true, true, 600 * kMs).status,
              sr::AdaptiveFrameStatus::FutureCapture);

    const auto stopped = pacer.stop(650 * kMs);
    EXPECT_EQ(stopped.status, sr::AdaptiveFrameStatus::Stopped);
    ASSERT_TRUE(stopped.finalized.has_value());
    EXPECT_EQ(stopped.finalized->duration_100ns, 650 * kMs);
    EXPECT_EQ(stopped.finalized->pts_100ns + *stopped.finalized->duration_100ns, 650 * kMs);
    ASSERT_EQ(stopped.cancelled_capture_ids.size(), 1u);
    EXPECT_EQ(stopped.cancelled_capture_ids.front(), 2u);
    EXPECT_TRUE(pacer.stopped());
}

TEST(AdaptiveFramePacer, StaticContentProducesBoundedHeartbeatDurations) {
    auto pacer = make_pacer();
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());

    const auto heartbeat = pacer.advance(250 * kMs);
    ASSERT_TRUE(heartbeat.finalized.has_value());
    ASSERT_TRUE(heartbeat.scheduled.has_value());
    EXPECT_EQ(heartbeat.finalized->duration_100ns, 250 * kMs);
    EXPECT_EQ(heartbeat.scheduled->pts_100ns, 250 * kMs);
    EXPECT_EQ(heartbeat.scheduled->kind, sr::AdaptiveFrameKind::StaticHeartbeat);
    EXPECT_NE(heartbeat.finalized->submission_id, heartbeat.scheduled->submission_id);

    const auto stopped = pacer.stop(500 * kMs);
    ASSERT_TRUE(stopped.finalized.has_value());
    EXPECT_EQ(stopped.finalized->duration_100ns, 250 * kMs);
    EXPECT_FALSE(pacer.advance(750 * kMs).scheduled.has_value());
}

TEST(AdaptiveFramePacer, CaptureAtFifteenThirtyAndSixtyFpsIsNotOverThrottled) {
    for (const uint32_t fps : {15u, 30u, 60u}) {
        auto pacer = make_pacer(fps, 2'000);
        constexpr int64_t duration = 2 * 10'000'000LL;
        const uint64_t count = static_cast<uint64_t>(fps) * 2;
        for (uint64_t index = 0; index < count; ++index) {
            const int64_t pts = static_cast<int64_t>(index * 10'000'000ULL / fps);
            const auto update = pacer.observe_capture(index + 1, pts, index != 0);
            EXPECT_EQ(update.status, sr::AdaptiveFrameStatus::Scheduled) << "fps=" << fps;
            EXPECT_TRUE(update.scheduled.has_value()) << "fps=" << fps;
        }
        EXPECT_EQ(pacer.stop(duration).status, sr::AdaptiveFrameStatus::Stopped);
    }
}

TEST(AdaptiveFramePacer, FractionalSixtyFpsIntervalsDoNotAccumulateRoundingDrift) {
    auto pacer = make_pacer(60, 2'000);
    ASSERT_TRUE(pacer.observe_capture(17, 0, false).scheduled.has_value());

    ASSERT_EQ(pacer.observe_capture(18, 1, true).status,
              sr::AdaptiveFrameStatus::Deferred);
    auto deadline = pacer.next_deadline_pts();
    ASSERT_EQ(deadline, std::optional<int64_t>(166'666));
    ASSERT_TRUE(pacer.advance(*deadline).scheduled.has_value());
    ASSERT_EQ(pacer.observe_capture(19, 166'667, true).status,
              sr::AdaptiveFrameStatus::Deferred);
    deadline = pacer.next_deadline_pts();
    ASSERT_EQ(deadline, std::optional<int64_t>(333'333));
    ASSERT_TRUE(pacer.advance(*deadline).scheduled.has_value());
    ASSERT_EQ(pacer.observe_capture(20, 333'334, true).status,
              sr::AdaptiveFrameStatus::Deferred);
    deadline = pacer.next_deadline_pts();
    ASSERT_EQ(deadline, std::optional<int64_t>(500'000));
    const auto last = pacer.advance(*deadline);
    ASSERT_TRUE(last.scheduled.has_value());
    EXPECT_EQ(last.scheduled->submission_id, 4u);
    EXPECT_EQ(last.scheduled->source_capture_id, 20u);
}

TEST(AdaptiveFramePacer, IrregularChangesKeepMonotonicPtsAndFinalizeEachSample) {
    auto pacer = make_pacer(60, 1'000);
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    const auto second = pacer.observe_capture(2, 200'000, true);
    ASSERT_TRUE(second.finalized.has_value());
    ASSERT_TRUE(second.scheduled.has_value());
    EXPECT_EQ(second.finalized->duration_100ns, 200'000);
    EXPECT_EQ(second.scheduled->pts_100ns, 200'000);

    const auto third = pacer.observe_capture(3, 450'000, true);
    ASSERT_TRUE(third.finalized.has_value());
    EXPECT_EQ(third.finalized->duration_100ns, 250'000);
    EXPECT_EQ(third.scheduled->pts_100ns, 450'000);
}

TEST(AdaptiveFramePacer, TooFastChangeBurstCoalescesToLatestAtNextLegalTime) {
    auto pacer = make_pacer(60, 1'000);
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    EXPECT_EQ(pacer.observe_capture(2, 100'000, true).status,
              sr::AdaptiveFrameStatus::Deferred);
    const auto coalesced = pacer.observe_capture(3, 120'000, true);
    EXPECT_EQ(coalesced.status, sr::AdaptiveFrameStatus::Coalesced);
    EXPECT_EQ(coalesced.coalesced_captures, 1u);

    const auto due = pacer.advance(166'666);
    ASSERT_TRUE(due.finalized.has_value());
    ASSERT_TRUE(due.scheduled.has_value());
    EXPECT_EQ(due.finalized->duration_100ns, 166'666);
    EXPECT_EQ(due.scheduled->source_capture_id, 3u);
    EXPECT_EQ(due.scheduled->source_pts_100ns, 120'000);
    EXPECT_EQ(due.scheduled->pts_100ns, 166'666);
}

TEST(AdaptiveFramePacer, ImmediateChangeReplacesAnOlderDeferredChange) {
    auto pacer = make_pacer(60, 1'000);
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    ASSERT_EQ(pacer.observe_capture(2, 100'000, true).status,
              sr::AdaptiveFrameStatus::Deferred);

    const auto admitted = pacer.observe_capture(3, 200'000, true);
    ASSERT_TRUE(admitted.scheduled.has_value());
    EXPECT_EQ(admitted.scheduled->source_capture_id, 3u);
    EXPECT_EQ(admitted.coalesced_captures, 1u);

    EXPECT_EQ(pacer.advance(300'000).status, sr::AdaptiveFrameStatus::NoDueSample);
    const auto stopped = pacer.stop(400'000);
    ASSERT_TRUE(stopped.finalized.has_value());
    EXPECT_EQ(stopped.finalized->source_capture_id, 3u);
}

TEST(AdaptiveFramePacer, UnchangedArrivalsDoNotGenerateSamplesBeforeHeartbeat) {
    auto pacer = make_pacer();
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    EXPECT_EQ(pacer.observe_capture(2, 50'000, false).status,
              sr::AdaptiveFrameStatus::NoChange);
    EXPECT_EQ(pacer.advance(249 * kMs).status, sr::AdaptiveFrameStatus::NoDueSample);
    EXPECT_EQ(pacer.advance(250 * kMs).status, sr::AdaptiveFrameStatus::Scheduled);
}

TEST(AdaptiveFramePacer, ChangeAtHeartbeatBoundaryUsesOneChangeSample) {
    auto pacer = make_pacer();
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());

    const auto changed = pacer.observe_capture(2, 250 * kMs, true);
    ASSERT_TRUE(changed.finalized.has_value());
    ASSERT_TRUE(changed.scheduled.has_value());
    EXPECT_EQ(changed.finalized->duration_100ns, 250 * kMs);
    EXPECT_EQ(changed.scheduled->kind, sr::AdaptiveFrameKind::ContentChange);
    EXPECT_EQ(changed.missed_refresh_deadlines, 0u);
}

TEST(AdaptiveFramePacer, ChangeAfterUnservicedHeartbeatReportsTheMiss) {
    auto pacer = make_pacer(60, 250);
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());

    const auto changed = pacer.observe_capture(2, 800 * kMs, true);
    ASSERT_TRUE(changed.finalized.has_value());
    ASSERT_TRUE(changed.scheduled.has_value());
    EXPECT_EQ(changed.finalized->duration_100ns, 800 * kMs);
    EXPECT_EQ(changed.missed_refresh_deadlines, 3u);
    EXPECT_EQ(pacer.missed_refresh_deadline_count(), 3u);
}

TEST(AdaptiveFramePacer, AdvanceWithoutAnOpeningFrameDoesNotInventVideo) {
    auto pacer = make_pacer();
    EXPECT_EQ(pacer.advance(10 * kMs).status, sr::AdaptiveFrameStatus::NoDueSample);
    EXPECT_FALSE(pacer.next_deadline_pts().has_value());
}

TEST(AdaptiveFramePacer, RejectsDuplicateAndRegressingCaptureTimestamps) {
    auto pacer = make_pacer();
    ASSERT_TRUE(pacer.observe_capture(1, 100'000, false).scheduled.has_value());
    EXPECT_EQ(pacer.observe_capture(2, 100'000, true).status,
              sr::AdaptiveFrameStatus::DuplicateTimestamp);
    EXPECT_EQ(pacer.observe_capture(3, 90'000, true).status,
              sr::AdaptiveFrameStatus::RegressingTimestamp);
}

TEST(AdaptiveFramePacer, AcceptsMonotonicCaptureDeliveredAfterClockAdvanced) {
    auto pacer = make_pacer(60, 25);
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    ASSERT_TRUE(pacer.advance(250'000).scheduled.has_value());

    // Source PTS is still monotonic relative to the prior capture, even though
    // the controller's clock has advanced beyond it while delivery was queued.
    const auto late = pacer.observe_capture(2, 240'000, true);
    EXPECT_EQ(late.status, sr::AdaptiveFrameStatus::Deferred);
    const auto admitted = pacer.advance(416'667);
    ASSERT_TRUE(admitted.scheduled.has_value());
    EXPECT_EQ(admitted.scheduled->source_pts_100ns, 240'000);
    EXPECT_EQ(admitted.scheduled->pts_100ns, 416'667);
}

TEST(AdaptiveFramePacer, DefersOpeningAndChangesWhenEncoderCapacityIsUnavailable) {
    auto pacer = make_pacer();
    EXPECT_EQ(pacer.observe_capture(1, 0, false, false).status,
              sr::AdaptiveFrameStatus::EncoderUnavailable);
    EXPECT_EQ(pacer.observe_capture(2, 100'000, true, false).status,
              sr::AdaptiveFrameStatus::Deferred);
    const auto coalesced = pacer.observe_capture(3, 200'000, true, false);
    EXPECT_EQ(coalesced.status, sr::AdaptiveFrameStatus::Coalesced);
    EXPECT_EQ(coalesced.coalesced_captures, 1u);

    const auto opening = pacer.advance(250'000, true);
    ASSERT_TRUE(opening.scheduled.has_value());
    EXPECT_EQ(opening.scheduled->source_capture_id, 1u);
    EXPECT_EQ(opening.scheduled->kind, sr::AdaptiveFrameKind::Opening);

    const auto changed = pacer.advance(250'000, true);
    ASSERT_TRUE(changed.finalized.has_value());
    ASSERT_TRUE(changed.scheduled.has_value());
    EXPECT_EQ(changed.scheduled->source_capture_id, 3u);
    EXPECT_EQ(changed.scheduled->pts_100ns, 200'000);
}

TEST(AdaptiveFramePacer, ReportsMissedHeartbeatInsteadOfUnboundedCatchup) {
    auto pacer = make_pacer(60, 250);
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());

    const auto late = pacer.advance(800 * kMs);
    ASSERT_TRUE(late.scheduled.has_value());
    ASSERT_TRUE(late.finalized.has_value());
    EXPECT_EQ(late.scheduled->pts_100ns, 800 * kMs);
    EXPECT_EQ(late.finalized->duration_100ns, 800 * kMs);
    EXPECT_EQ(late.missed_refresh_deadlines, 3u);
    EXPECT_FALSE(pacer.advance(800 * kMs).scheduled.has_value());
}

TEST(AdaptiveFramePacer, PauseClosesCurrentSampleAndResumeStartsNewEpoch) {
    auto pacer = make_pacer();
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    const auto paused = pacer.pause(100 * kMs);
    ASSERT_TRUE(paused.finalized.has_value());
    EXPECT_EQ(paused.finalized->duration_100ns, 100 * kMs);

    const auto resumed = pacer.resume(100 * kMs, 1);
    ASSERT_TRUE(resumed.scheduled.has_value());
    EXPECT_EQ(resumed.scheduled->kind, sr::AdaptiveFrameKind::Resume);
    EXPECT_EQ(resumed.scheduled->epoch, 2u);
    EXPECT_EQ(resumed.scheduled->pts_100ns, 100 * kMs);
    EXPECT_EQ(resumed.scheduled->source_capture_id, paused.finalized->source_capture_id);
    EXPECT_NE(resumed.scheduled->submission_id, paused.finalized->submission_id);
}

TEST(AdaptiveFramePacer, PauseCancelsDeferredCaptureAtItsCutoff) {
    auto pacer = make_pacer(60, 1'000);
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    ASSERT_EQ(pacer.observe_capture(2, 50'000, true).status,
              sr::AdaptiveFrameStatus::Deferred);

    const auto paused = pacer.pause(100'000);
    EXPECT_EQ(paused.status, sr::AdaptiveFrameStatus::Paused);
    ASSERT_TRUE(paused.finalized.has_value());
    EXPECT_EQ(paused.finalized->duration_100ns, 100'000);
    EXPECT_EQ(paused.cancelled_captures, 1u);
    EXPECT_TRUE(pacer.paused());
}

TEST(AdaptiveFramePacer, ResumeMustUseTheFinalizedPauseBoundary) {
    auto pacer = make_pacer();
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    ASSERT_TRUE(pacer.pause(100 * kMs).finalized.has_value());

    EXPECT_EQ(pacer.resume(101 * kMs, 1).status,
              sr::AdaptiveFrameStatus::InvalidBoundary);
    EXPECT_TRUE(pacer.paused());
    const auto resumed = pacer.resume(100 * kMs, 1);
    ASSERT_TRUE(resumed.scheduled.has_value());
    EXPECT_EQ(resumed.scheduled->pts_100ns, 100 * kMs);
}

TEST(AdaptiveFramePacer, PauseTimeDoesNotExtendTheResumedSampleTimeline) {
    auto pacer = make_pacer(60, 250);
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    ASSERT_TRUE(pacer.pause(100 * kMs).finalized.has_value());
    const auto resumed = pacer.resume(100 * kMs, 2);
    ASSERT_TRUE(resumed.scheduled.has_value());
    EXPECT_EQ(pacer.next_deadline_pts(), std::optional<int64_t>(350 * kMs));

    const auto stopped = pacer.stop(200 * kMs);
    ASSERT_TRUE(stopped.finalized.has_value());
    EXPECT_EQ(stopped.finalized->duration_100ns, 100 * kMs);
    EXPECT_EQ(stopped.finalized->epoch, 2u);
}

TEST(AdaptiveFramePacer, PauseCancelsDeferredChangeAtThePauseBoundary) {
    auto pacer = make_pacer(60, 1'000);
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    ASSERT_EQ(pacer.observe_capture(2, 100'000, true).status,
              sr::AdaptiveFrameStatus::Deferred);
    const auto paused = pacer.pause(200'000);
    EXPECT_EQ(paused.status, sr::AdaptiveFrameStatus::Paused);
    ASSERT_TRUE(paused.finalized.has_value());
    EXPECT_EQ(paused.finalized->duration_100ns, 200'000);
    EXPECT_EQ(paused.cancelled_captures, 1u);
}

TEST(AdaptiveFramePacer, StopCancelsPendingCaptureWhenEncoderIsUnavailable) {
    auto pacer = make_pacer(60, 1'000);
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    ASSERT_EQ(pacer.observe_capture(2, 100'000, true, false).status,
              sr::AdaptiveFrameStatus::EncoderUnavailable);
    const auto stopped = pacer.stop(100'000);
    EXPECT_EQ(stopped.status, sr::AdaptiveFrameStatus::Stopped);
    EXPECT_EQ(stopped.cancelled_captures, 1u);
    ASSERT_EQ(stopped.cancelled_capture_ids.size(), 1u);
    EXPECT_EQ(stopped.cancelled_capture_ids.front(), 2u);
    EXPECT_TRUE(pacer.stopped());
    ASSERT_TRUE(stopped.finalized.has_value());
    EXPECT_EQ(stopped.finalized->duration_100ns, 100'000);
    EXPECT_EQ(pacer.advance(200'000, true).status, sr::AdaptiveFrameStatus::Stopped);
}

TEST(AdaptiveFramePacer, StopBeforeNextLegalSampleCancelsInsteadOfExtendingTimeline) {
    auto pacer = make_pacer(60, 1'000);
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    ASSERT_EQ(pacer.observe_capture(2, 50'000, true).status,
              sr::AdaptiveFrameStatus::Deferred);

    const auto stopped = pacer.stop(100'000);
    ASSERT_TRUE(stopped.finalized.has_value());
    EXPECT_EQ(stopped.finalized->duration_100ns, 100'000);
    EXPECT_EQ(stopped.cancelled_captures, 1u);
    ASSERT_EQ(stopped.cancelled_capture_ids.size(), 1u);
    EXPECT_EQ(stopped.cancelled_capture_ids.front(), 2u);
    EXPECT_EQ(stopped.status, sr::AdaptiveFrameStatus::Stopped);
    EXPECT_FALSE(stopped.scheduled.has_value());
}

TEST(AdaptiveFramePacer, StopBeforeFirstFrameCancelsOpeningAndEndsWithoutVideo) {
    auto pacer = make_pacer();
    EXPECT_EQ(pacer.observe_capture(1, 0, false, false).status,
              sr::AdaptiveFrameStatus::EncoderUnavailable);

    const auto stopped = pacer.stop(100'000);
    EXPECT_EQ(stopped.status, sr::AdaptiveFrameStatus::Stopped);
    EXPECT_EQ(stopped.cancelled_captures, 1u);
    ASSERT_EQ(stopped.cancelled_capture_ids.size(), 1u);
    EXPECT_EQ(stopped.cancelled_capture_ids.front(), 1u);
    EXPECT_FALSE(stopped.finalized.has_value());
    EXPECT_FALSE(stopped.scheduled.has_value());
    EXPECT_TRUE(pacer.stopped());
}

TEST(AdaptiveFramePacer, StopAtAdmittedSampleBoundaryCancelsZeroDurationSubmission) {
    auto pacer = make_pacer();
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());

    const auto stopped = pacer.stop(0);
    EXPECT_EQ(stopped.status, sr::AdaptiveFrameStatus::Stopped);
    EXPECT_FALSE(stopped.finalized.has_value());
    EXPECT_EQ(stopped.cancelled_submissions, 1u);
    ASSERT_EQ(stopped.cancelled_submission_ids.size(), 1u);
    EXPECT_EQ(stopped.cancelled_submission_ids.front(), 1u);
    EXPECT_TRUE(pacer.stopped());
}

TEST(AdaptiveFramePacer, StopAtNewSampleBoundaryCancelsThatZeroDurationSubmission) {
    auto pacer = make_pacer();
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    const auto changed = pacer.observe_capture(2, 250 * kMs, true);
    ASSERT_TRUE(changed.scheduled.has_value());
    EXPECT_EQ(changed.finalized->duration_100ns, 250 * kMs);

    const auto stopped = pacer.stop(250 * kMs);
    EXPECT_EQ(stopped.status, sr::AdaptiveFrameStatus::Stopped);
    EXPECT_FALSE(stopped.finalized.has_value());
    EXPECT_EQ(stopped.cancelled_submissions, 1u);
    ASSERT_EQ(stopped.cancelled_submission_ids.size(), 1u);
    EXPECT_EQ(stopped.cancelled_submission_ids.front(), 2u);
}

TEST(AdaptiveFramePacer, StopWhilePausedUsesThePauseMediaCutoff) {
    auto pacer = make_pacer();
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    ASSERT_TRUE(pacer.pause(100 * kMs).finalized.has_value());

    EXPECT_EQ(pacer.stop(101 * kMs).status, sr::AdaptiveFrameStatus::InvalidBoundary);
    EXPECT_FALSE(pacer.stopped());
    EXPECT_EQ(pacer.stop(100 * kMs).status, sr::AdaptiveFrameStatus::Stopped);
}

TEST(AdaptiveFramePacer, UnavailableEncoderHasNoExpiredDeadlineToPoll) {
    auto pacer = make_pacer(60, 250);
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    EXPECT_EQ(pacer.next_deadline_pts(false), std::nullopt);
    EXPECT_EQ(pacer.advance(250 * kMs, false).status,
              sr::AdaptiveFrameStatus::EncoderUnavailable);
    EXPECT_EQ(pacer.next_deadline_pts(false), std::nullopt);
    EXPECT_EQ(pacer.next_deadline_pts(true),
              std::optional<int64_t>(250 * kMs));
    const auto recovered = pacer.advance(250 * kMs, true);
    ASSERT_TRUE(recovered.scheduled.has_value());
    EXPECT_EQ(recovered.scheduled->kind, sr::AdaptiveFrameKind::StaticHeartbeat);
}

TEST(AdaptiveFramePacer, LongStaticTimelineEmitsOneSampleAndCountsMissedHeartbeats) {
    auto pacer = make_pacer(60, 250);
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    constexpr int64_t one_day = 24LL * 60 * 60 * 10'000'000;

    const auto heartbeat = pacer.advance(one_day);
    ASSERT_TRUE(heartbeat.finalized.has_value());
    ASSERT_TRUE(heartbeat.scheduled.has_value());
    EXPECT_EQ(heartbeat.scheduled->pts_100ns, one_day);
    EXPECT_EQ(heartbeat.missed_refresh_deadlines, 345'599u);
    EXPECT_EQ(pacer.next_deadline_pts(), std::optional<int64_t>(one_day + 250 * kMs));
}

TEST(AdaptiveFramePacer, StopWhilePausedAndRepeatedSessionResetAreSafe) {
    auto pacer = make_pacer();
    ASSERT_TRUE(pacer.observe_capture(1, 0, false).scheduled.has_value());
    ASSERT_TRUE(pacer.pause(100 * kMs).finalized.has_value());
    EXPECT_EQ(pacer.stop(100 * kMs).status, sr::AdaptiveFrameStatus::Stopped);
    EXPECT_EQ(pacer.advance(200 * kMs).status, sr::AdaptiveFrameStatus::Stopped);

    auto next_session = make_pacer();
    const auto opening = next_session.observe_capture(1, 0, false);
    ASSERT_TRUE(opening.scheduled.has_value());
    EXPECT_EQ(opening.scheduled->epoch, 1u);
}

TEST(AdaptiveFramePacer, RejectsTimestampAndDeadlineOverflowSafely) {
    auto pacer = make_pacer();
    const int64_t near_max = (std::numeric_limits<int64_t>::max)() - 100;
    ASSERT_TRUE(pacer.observe_capture(1, near_max, false).scheduled.has_value());
    EXPECT_EQ(pacer.next_deadline_pts(), std::nullopt);
    const auto stopped = pacer.stop((std::numeric_limits<int64_t>::max)());
    ASSERT_TRUE(stopped.finalized.has_value());
    EXPECT_EQ(stopped.finalized->duration_100ns, 100);
    EXPECT_EQ(pacer.observe_capture(2, -1, true).status,
              sr::AdaptiveFrameStatus::Stopped);
}

TEST(AdaptiveFramePacer, InvalidConfigurationDoesNotScheduleSamples) {
    sr::AdaptiveFramePacer zero_fps({0, 2'500'000});
    EXPECT_FALSE(zero_fps.valid());
    EXPECT_EQ(zero_fps.observe_capture(1, 0, false).status,
              sr::AdaptiveFrameStatus::InvalidConfiguration);

    sr::AdaptiveFramePacer too_short({60, 1});
    EXPECT_FALSE(too_short.valid());
}
