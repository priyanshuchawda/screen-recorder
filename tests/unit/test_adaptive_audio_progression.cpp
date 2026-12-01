#include <gtest/gtest.h>
#include <cstdint>
#include <limits>

#include "audio/adaptive_audio_progression.h"

TEST(AdaptiveAudioProgression, DoesNotAdvanceBeforeTheVideoOrigin) {
    sr::AdaptiveAudioProgression audio(30);
    EXPECT_FALSE(audio.safe_watermark(1'000, 1'000).has_value());
    ASSERT_EQ(audio.begin(1'000), sr::AdaptiveAudioTimelineStatus::Ok);
    EXPECT_EQ(audio.safe_watermark(1'020, 100), 0);
}

TEST(AdaptiveAudioProgression, AdvancesOnSharedClockWhileVideoIsStatic) {
    sr::AdaptiveAudioProgression audio(30);
    ASSERT_EQ(audio.begin(5'000), sr::AdaptiveAudioTimelineStatus::Ok);
    EXPECT_EQ(audio.safe_watermark(5'530, 900), 500);
    EXPECT_EQ(audio.safe_watermark(6'030, 900), 900);
}

TEST(AdaptiveAudioProgression, ReorderMarginAndCoordinatorHorizonBothBoundOutput) {
    sr::AdaptiveAudioProgression audio(30);
    ASSERT_EQ(audio.begin(0), sr::AdaptiveAudioTimelineStatus::Ok);
    EXPECT_EQ(audio.safe_watermark(500, 200), 200);
    EXPECT_EQ(audio.safe_watermark(500, 1'000), 470);
}

TEST(AdaptiveAudioProgression, PauseFreezesAndResumePreservesMediaContinuity) {
    sr::AdaptiveAudioProgression audio(0);
    ASSERT_EQ(audio.begin(0), sr::AdaptiveAudioTimelineStatus::Ok);
    EXPECT_EQ(audio.safe_watermark(1'000, 2'000), 1'000);
    ASSERT_EQ(audio.pause(1'000), sr::AdaptiveAudioTimelineStatus::Ok);
    EXPECT_EQ(audio.safe_watermark(8'000, 9'000), 1'000);
    EXPECT_EQ(audio.resume(1'001), sr::AdaptiveAudioTimelineStatus::InvalidBoundary);
    ASSERT_EQ(audio.resume(1'000), sr::AdaptiveAudioTimelineStatus::Ok);
    EXPECT_EQ(audio.safe_watermark(1'500, 2'000), 1'500);
}

TEST(AdaptiveAudioProgression, StopClampsTheFinalWatermarkAndSupportsPausedStop) {
    sr::AdaptiveAudioProgression audio(0);
    ASSERT_EQ(audio.begin(100), sr::AdaptiveAudioTimelineStatus::Ok);
    EXPECT_EQ(audio.safe_watermark(1'100, 2'000), 1'000);
    ASSERT_EQ(audio.stop(1'050), sr::AdaptiveAudioTimelineStatus::Ok);
    EXPECT_EQ(audio.safe_watermark(2'000, 2'000), 1'050);

    sr::AdaptiveAudioProgression paused_audio(0);
    ASSERT_EQ(paused_audio.begin(0), sr::AdaptiveAudioTimelineStatus::Ok);
    ASSERT_EQ(paused_audio.pause(500), sr::AdaptiveAudioTimelineStatus::Ok);
    ASSERT_EQ(paused_audio.stop(500), sr::AdaptiveAudioTimelineStatus::Ok);
    EXPECT_EQ(paused_audio.safe_watermark(10'000, 10'000), 500);
    EXPECT_EQ(paused_audio.stop_cutoff_pts(), 500);
}

TEST(AdaptiveAudioProgression, AdmissionHorizonExcludesReorderMargin) {
    sr::AdaptiveAudioProgression audio(300'000);
    // The complete 10 ms block fits within the lead limit. The 30 ms reorder
    // margin moves only the clock wake deadline, not the admission boundary.
    EXPECT_EQ(audio.next_block_wakeup_pts(0, 100'000, 100'000), 400'000);
    EXPECT_FALSE(audio.next_block_wakeup_pts(0, 100'001, 100'000).has_value());
}

TEST(AdaptiveAudioProgression, BlockDeadlineRejectsOverflowAndInvalidDurations) {
    sr::AdaptiveAudioProgression audio(300'000);
    EXPECT_FALSE(audio.next_block_wakeup_pts(0, 0, 100).has_value());
    EXPECT_FALSE(audio.next_block_wakeup_pts(0, 1, -1).has_value());
    EXPECT_FALSE(audio.next_block_wakeup_pts(
        (std::numeric_limits<int64_t>::max)() - 1, 2,
        (std::numeric_limits<int64_t>::max)()).has_value());
}
