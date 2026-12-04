#include <gtest/gtest.h>

#include "sync/adaptive_probe_outcome.h"

TEST(AdaptiveProbeOutcome, IntentionalPausedStopIsSuccessfulAndDistinct) {
    const auto outcome = sr::classify_adaptive_probe_outcome(false, true);
    EXPECT_EQ(outcome, sr::AdaptiveProbeOutcome::StoppedSuccessfully);
    EXPECT_STREQ(sr::adaptive_probe_outcome_name(outcome), L"stopped_successfully");
}

TEST(AdaptiveProbeOutcome, PipelineFailureTakesPrecedenceAfterIntentionalStop) {
    const auto outcome = sr::classify_adaptive_probe_outcome(true, true);
    EXPECT_EQ(outcome, sr::AdaptiveProbeOutcome::Failed);
    EXPECT_STREQ(sr::adaptive_probe_outcome_name(outcome), L"failed");
}

TEST(AdaptiveProbeOutcome, NaturalWorkloadCompletionRemainsComplete) {
    const auto outcome = sr::classify_adaptive_probe_outcome(false, false);
    EXPECT_EQ(outcome, sr::AdaptiveProbeOutcome::Complete);
    EXPECT_STREQ(sr::adaptive_probe_outcome_name(outcome), L"complete");
}
