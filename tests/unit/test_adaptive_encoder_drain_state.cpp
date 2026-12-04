#include <gtest/gtest.h>

#include "controller/adaptive_encoder_drain_state.h"

TEST(AdaptiveEncoderDrainState, DistinguishesNotAttemptedInProgressAndComplete) {
    sr::AdaptiveEncoderDrainState state;
    EXPECT_EQ(state.status(), sr::AdaptiveEncoderDrainStatus::NotAttempted);
    EXPECT_FALSE(state.completed());

    state.begin();
    EXPECT_EQ(state.status(), sr::AdaptiveEncoderDrainStatus::InProgress);
    EXPECT_FALSE(state.completed());

    state.finish(true, true);
    EXPECT_EQ(state.status(), sr::AdaptiveEncoderDrainStatus::Complete);
    EXPECT_TRUE(state.completed());
}

TEST(AdaptiveEncoderDrainState, FailedFlushOrUnresolvedCoordinatorNeverReportsSuccess) {
    sr::AdaptiveEncoderDrainState state;
    state.begin();
    state.finish(false, true);
    EXPECT_EQ(state.status(), sr::AdaptiveEncoderDrainStatus::Failed);
    EXPECT_FALSE(state.completed());

    state.reset();
    state.begin();
    state.finish(true, false);
    EXPECT_EQ(state.status(), sr::AdaptiveEncoderDrainStatus::Failed);
    EXPECT_FALSE(state.completed());
}

TEST(AdaptiveEncoderDrainState, ResetStartsANewSessionAsNotAttempted) {
    sr::AdaptiveEncoderDrainState state;
    state.begin();
    state.finish(true, true);
    state.reset();
    EXPECT_EQ(state.status(), sr::AdaptiveEncoderDrainStatus::NotAttempted);
    EXPECT_FALSE(state.completed());
}

TEST(AdaptiveEncoderDrainState, CannotCompleteWithoutAnAttempt) {
    sr::AdaptiveEncoderDrainState state;
    state.finish(true, true);
    EXPECT_EQ(state.status(), sr::AdaptiveEncoderDrainStatus::NotAttempted);
    EXPECT_FALSE(state.completed());
}
