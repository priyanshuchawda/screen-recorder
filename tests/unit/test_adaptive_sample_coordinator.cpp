#include <gtest/gtest.h>

#include <cstdint>
#include <memory>

#include "sync/adaptive_sample_coordinator.h"

namespace {
using Coordinator = sr::AdaptiveSampleCoordinator<int>;

Coordinator make_coordinator() {
    return Coordinator({.max_pending_samples = 2,
                        .max_retained_bytes = 32,
                        .max_unresolved_age_100ns = 100,
                        .max_audio_lead_100ns = 50});
}

sr::AdaptiveVideoSampleTiming timing(uint64_t id, uint64_t epoch, int64_t pts) {
    sr::AdaptiveVideoSampleTiming value{};
    value.source_capture_id = id + 100;
    value.submission_id = id;
    value.source_pts_100ns = pts;
    value.pts_100ns = pts;
    value.epoch = epoch;
    return value;
}
}

TEST(AdaptiveSampleCoordinator, ReleasesOnlyAfterOutputAndDurationArrive) {
    auto coordinator = make_coordinator();
    ASSERT_EQ(coordinator.register_submission(timing(1, 1, 0), 0),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    ASSERT_EQ(coordinator.finalize_duration(1, 1, 20, 10),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    EXPECT_FALSE(coordinator.take_ready().has_value());

    auto payload = std::make_shared<int>(7);
    ASSERT_EQ(coordinator.accept_output(1, 1, 0, payload, 8, 15),
              sr::AdaptiveSampleCoordinatorStatus::Ready);
    auto ready = coordinator.take_ready();
    ASSERT_TRUE(ready.has_value());
    EXPECT_EQ(ready->timing.duration_100ns, 20);
    EXPECT_EQ(*ready->payload, 7);
    EXPECT_EQ(coordinator.retained_bytes(), 0u);
}

TEST(AdaptiveSampleCoordinator, DurationFinalizationMakesAlreadyEncodedOutputImmediatelyReady) {
    auto coordinator = make_coordinator();
    ASSERT_EQ(coordinator.register_submission(timing(1, 1, 0), 0),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    auto payload = std::make_shared<int>(9);
    ASSERT_EQ(coordinator.accept_output(1, 1, 0, payload, 8, 5),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);

    EXPECT_EQ(coordinator.finalize_duration(1, 1, 20, 10),
              sr::AdaptiveSampleCoordinatorStatus::Ready);
    const auto ready = coordinator.take_ready();
    ASSERT_TRUE(ready.has_value());
    EXPECT_EQ(ready->timing.submission_id, 1u);
    EXPECT_EQ(coordinator.pending_samples(), 0u);
}

TEST(AdaptiveSampleCoordinator, SupportsOutputBeforeDurationFinalization) {
    auto coordinator = make_coordinator();
    ASSERT_EQ(coordinator.register_submission(timing(1, 1, 10), 0),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    auto payload = std::make_shared<int>(9);
    ASSERT_EQ(coordinator.accept_output(1, 1, 10, payload, 8, 5),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    EXPECT_FALSE(coordinator.take_ready().has_value());
    ASSERT_EQ(coordinator.finalize_duration(1, 1, 30, 10),
              sr::AdaptiveSampleCoordinatorStatus::Ready);
    EXPECT_TRUE(coordinator.take_ready().has_value());
}

TEST(AdaptiveSampleCoordinator, RejectsDuplicateUnknownAndMismatchedOutputs) {
    auto coordinator = make_coordinator();
    EXPECT_EQ(coordinator.accept_output(1, 1, 0, std::make_shared<int>(1), 1, 0),
              sr::AdaptiveSampleCoordinatorStatus::UnknownSubmission);
    ASSERT_EQ(coordinator.register_submission(timing(1, 1, 0), 0),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    EXPECT_EQ(coordinator.register_submission(timing(1, 1, 10), 1),
              sr::AdaptiveSampleCoordinatorStatus::DuplicateSubmission);
    EXPECT_EQ(coordinator.accept_output(1, 1, 1, std::make_shared<int>(1), 1, 2),
              sr::AdaptiveSampleCoordinatorStatus::OutputTimestampMismatch);
    ASSERT_EQ(coordinator.accept_output(1, 1, 0, std::make_shared<int>(1), 1, 3),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    EXPECT_EQ(coordinator.accept_output(1, 1, 0, std::make_shared<int>(2), 1, 4),
              sr::AdaptiveSampleCoordinatorStatus::DuplicateOutput);
}

TEST(AdaptiveSampleCoordinator, RejectsStaleEpochAndNonMonotonicPts) {
    auto coordinator = make_coordinator();
    ASSERT_EQ(coordinator.register_submission(timing(1, 1, 10), 0),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    EXPECT_EQ(coordinator.register_submission(timing(2, 2, 20), 1),
              sr::AdaptiveSampleCoordinatorStatus::StaleEpoch);
    EXPECT_EQ(coordinator.register_submission(timing(2, 1, 10), 1),
              sr::AdaptiveSampleCoordinatorStatus::NonMonotonicPts);
}

TEST(AdaptiveSampleCoordinator, RequiresContiguousPositiveDurationBoundaries) {
    auto coordinator = make_coordinator();
    ASSERT_EQ(coordinator.register_submission(timing(1, 1, 10), 0),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    ASSERT_EQ(coordinator.finalize_duration(1, 1, 20, 1),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    EXPECT_EQ(coordinator.register_submission(timing(2, 1, 31), 2),
              sr::AdaptiveSampleCoordinatorStatus::TimelineGap);
    EXPECT_EQ(coordinator.register_submission(timing(2, 1, 30), 2),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    EXPECT_EQ(coordinator.finalize_duration(2, 1, 0, 3),
              sr::AdaptiveSampleCoordinatorStatus::InvalidDuration);
}

TEST(AdaptiveSampleCoordinator, EnforcesPendingAndRetainedByteBounds) {
    auto coordinator = make_coordinator();
    ASSERT_EQ(coordinator.register_submission(timing(1, 1, 0), 0),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    ASSERT_EQ(coordinator.accept_output(1, 1, 0, std::make_shared<int>(1), 20, 1),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    ASSERT_EQ(coordinator.finalize_duration(1, 1, 10, 1),
              sr::AdaptiveSampleCoordinatorStatus::Ready);
    ASSERT_EQ(coordinator.register_submission(timing(2, 1, 10), 2),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    EXPECT_EQ(coordinator.accept_output(2, 1, 10, std::make_shared<int>(2), 13, 3),
              sr::AdaptiveSampleCoordinatorStatus::RetainedBytesLimit);
    ASSERT_EQ(coordinator.finalize_duration(2, 1, 10, 3),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    EXPECT_EQ(coordinator.register_submission(timing(3, 1, 20), 4),
              sr::AdaptiveSampleCoordinatorStatus::PendingSamplesLimit);
    EXPECT_EQ(coordinator.retained_bytes(), 20u);
}

TEST(AdaptiveSampleCoordinator, BoundsAudioLeadAgainstOldestUnresolvedSubmission) {
    auto coordinator = make_coordinator();
    ASSERT_EQ(coordinator.register_submission(timing(1, 1, 100), 0),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    EXPECT_TRUE(coordinator.can_admit_audio(150));
    EXPECT_FALSE(coordinator.can_admit_audio(151));
    ASSERT_EQ(coordinator.finalize_duration(1, 1, 20, 1),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    EXPECT_TRUE(coordinator.can_admit_audio(150));
}

TEST(AdaptiveSampleCoordinator, BoundsAudioBeforeOpeningFrameExists) {
    auto coordinator = make_coordinator();
    EXPECT_EQ(coordinator.audio_admission_limit_100ns(), 50);
    EXPECT_TRUE(coordinator.can_admit_audio(50));
    EXPECT_FALSE(coordinator.can_admit_audio(51));
}

TEST(AdaptiveSampleCoordinator, KeepsAudioLeadBoundedAfterSampleTransfer) {
    auto coordinator = make_coordinator();
    ASSERT_EQ(coordinator.register_submission(timing(1, 1, 100), 0),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    ASSERT_EQ(coordinator.finalize_duration(1, 1, 20, 1),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    ASSERT_EQ(coordinator.accept_output(1, 1, 100, std::make_shared<int>(1), 4, 2),
              sr::AdaptiveSampleCoordinatorStatus::Ready);
    ASSERT_TRUE(coordinator.take_ready().has_value());
    EXPECT_EQ(coordinator.audio_admission_limit_100ns(), 170);
    EXPECT_TRUE(coordinator.can_admit_audio(170));
    EXPECT_FALSE(coordinator.can_admit_audio(171));
}

TEST(AdaptiveSampleCoordinator, CancelsAndReleasesOwnershipExplicitly) {
    auto coordinator = make_coordinator();
    ASSERT_EQ(coordinator.register_submission(timing(1, 1, 0), 0),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    auto payload = std::make_shared<int>(5);
    ASSERT_EQ(coordinator.accept_output(1, 1, 0, payload, 16, 1),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    const auto cancelled = coordinator.cancel_submission(1, 1);
    EXPECT_EQ(cancelled.status, sr::AdaptiveSampleCoordinatorStatus::Cancelled);
    ASSERT_TRUE(cancelled.cancelled.has_value());
    EXPECT_EQ(cancelled.cancelled->submission_id, 1u);
    EXPECT_EQ(cancelled.cancelled->source_capture_id, 101u);
    EXPECT_EQ(cancelled.cancelled->epoch, 1u);
    EXPECT_EQ(cancelled.cancelled->retained_allocation_bytes, 16u);
    EXPECT_EQ(coordinator.pending_samples(), 0u);
    EXPECT_EQ(coordinator.retained_bytes(), 0u);
    EXPECT_FALSE(coordinator.take_ready().has_value());
    EXPECT_EQ(coordinator.accept_output(1, 1, 0, payload, 16, 2),
              sr::AdaptiveSampleCoordinatorStatus::UnknownSubmission);
}

TEST(AdaptiveSampleCoordinator, TransfersAndReleasesPayloadOwnershipExactlyOnce) {
    auto coordinator = make_coordinator();
    ASSERT_EQ(coordinator.register_submission(timing(1, 1, 0), 0),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    auto payload = std::make_shared<int>(5);
    std::weak_ptr<int> weak = payload;
    ASSERT_EQ(coordinator.accept_output(1, 1, 0, payload, 16, 1),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    payload.reset();
    ASSERT_EQ(coordinator.finalize_duration(1, 1, 10, 2),
              sr::AdaptiveSampleCoordinatorStatus::Ready);
    EXPECT_FALSE(weak.expired());
    auto ready = coordinator.take_ready();
    ASSERT_TRUE(ready.has_value());
    EXPECT_EQ(coordinator.retained_bytes(), 0u);
    ready->payload.reset();
    EXPECT_TRUE(weak.expired());
}

TEST(AdaptiveSampleCoordinator, ReportsUnresolvedAgeWithoutSilentlyDropping) {
    auto coordinator = make_coordinator();
    ASSERT_EQ(coordinator.register_submission(timing(1, 1, 0), 10),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    EXPECT_FALSE(coordinator.has_expired(110));
    EXPECT_TRUE(coordinator.has_expired(111));
    EXPECT_EQ(coordinator.pending_samples(), 1u);
}

TEST(AdaptiveSampleCoordinator, EpochAdvanceRetainsValidOutputAndRejectsStaleEvents) {
    auto coordinator = make_coordinator();
    ASSERT_EQ(coordinator.register_submission(timing(1, 1, 0), 0),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    ASSERT_EQ(coordinator.accept_output(1, 1, 0, std::make_shared<int>(1), 12, 1),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    EXPECT_TRUE(coordinator.advance_epoch(2));
    EXPECT_EQ(coordinator.pending_samples(), 1u);
    EXPECT_EQ(coordinator.retained_bytes(), 12u);
    // A valid output from the old epoch may arrive after resume and must still
    // complete its pre-pause sample instead of being discarded as stale.
    ASSERT_EQ(coordinator.finalize_duration(1, 1, 10, 2),
              sr::AdaptiveSampleCoordinatorStatus::Ready);
    ASSERT_TRUE(coordinator.take_ready().has_value());
    EXPECT_EQ(coordinator.finalize_duration(1, 1, 10, 2),
              sr::AdaptiveSampleCoordinatorStatus::StaleEpoch);
    EXPECT_EQ(coordinator.register_submission(timing(2, 2, 10), 3),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
}

TEST(AdaptiveSampleCoordinator, AudioAdmissionChecksWholeBlockDuration) {
    auto coordinator = make_coordinator();
    ASSERT_EQ(coordinator.register_submission(timing(1, 1, 100), 0),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    EXPECT_TRUE(coordinator.can_admit_audio_interval(140, 10));
    EXPECT_FALSE(coordinator.can_admit_audio_interval(145, 10));
    EXPECT_FALSE(coordinator.can_admit_audio_interval(140, 0));
}

TEST(AdaptiveSampleCoordinator, BulkCancellationReturnsExactIdentities) {
    auto coordinator = make_coordinator();
    ASSERT_EQ(coordinator.register_submission(timing(1, 1, 0), 0),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    ASSERT_EQ(coordinator.finalize_duration(1, 1, 10, 1),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    ASSERT_EQ(coordinator.register_submission(timing(2, 1, 10), 1),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    ASSERT_EQ(coordinator.accept_output(2, 1, 10, std::make_shared<int>(2), 7, 2),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    const auto cancelled = coordinator.cancel_all();
    ASSERT_EQ(cancelled.size(), 2u);
    EXPECT_EQ(cancelled[0].submission_id, 1u);
    EXPECT_EQ(cancelled[0].source_capture_id, 101u);
    EXPECT_EQ(cancelled[1].submission_id, 2u);
    EXPECT_EQ(cancelled[1].source_capture_id, 102u);
    EXPECT_EQ(cancelled[1].retained_allocation_bytes, 7u);
    EXPECT_EQ(coordinator.pending_samples(), 0u);
    EXPECT_EQ(coordinator.retained_bytes(), 0u);
}

TEST(AdaptiveSampleCoordinator, DoesNotReleaseLaterVideoBeforeEarlierVideoIsResolved) {
    auto coordinator = make_coordinator();
    ASSERT_EQ(coordinator.register_submission(timing(1, 1, 0), 0),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    ASSERT_EQ(coordinator.finalize_duration(1, 1, 20, 1),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    ASSERT_EQ(coordinator.register_submission(timing(2, 1, 20), 1),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    ASSERT_EQ(coordinator.finalize_duration(2, 1, 10, 2),
              sr::AdaptiveSampleCoordinatorStatus::Accepted);
    ASSERT_EQ(coordinator.accept_output(2, 1, 20, std::make_shared<int>(2), 4, 3),
              sr::AdaptiveSampleCoordinatorStatus::Ready);
    EXPECT_FALSE(coordinator.take_ready().has_value());

    ASSERT_EQ(coordinator.accept_output(1, 1, 0, std::make_shared<int>(1), 4, 5),
              sr::AdaptiveSampleCoordinatorStatus::Ready);
    ASSERT_EQ(coordinator.take_ready()->timing.submission_id, 1u);
    ASSERT_EQ(coordinator.take_ready()->timing.submission_id, 2u);
}
