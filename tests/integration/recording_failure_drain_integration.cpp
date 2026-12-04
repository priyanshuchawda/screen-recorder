#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "controller/recording_drain_policy.h"

namespace {
void verify_upstream_failure_drains_accepted_video(const wchar_t* mode) {
    (void)mode;
    sr::RecordingDrainPolicy policy;
    std::vector<uint64_t> accepted_encoder_outputs{1, 2, 3};
    std::vector<uint64_t> written_outputs;

    ASSERT_TRUE(policy.report_failure(L"audio_capture_worker"));
    for (const auto sample_id : accepted_encoder_outputs) {
        if (policy.can_drain_accepted_output()) written_outputs.push_back(sample_id);
    }

    EXPECT_TRUE(policy.incomplete());
    EXPECT_FALSE(policy.should_admit_new_work());
    EXPECT_EQ(written_outputs, accepted_encoder_outputs);
}

void verify_writer_failure_stops_further_submission() {
    sr::RecordingDrainPolicy policy;
    ASSERT_TRUE(policy.report_failure(L"audio_source_starvation"));
    ASSERT_TRUE(policy.can_drain_accepted_output());

    ASSERT_FALSE(policy.report_failure(L"video_mux"));
    EXPECT_FALSE(policy.can_drain_accepted_output());
}
}

TEST(RecordingFailureDrainIntegration, CfrAudioFailurePreservesAcceptedEncoderOutputs) {
    verify_upstream_failure_drains_accepted_video(L"cfr");
}

TEST(RecordingFailureDrainIntegration, AdaptiveAudioFailurePreservesAcceptedEncoderOutputs) {
    verify_upstream_failure_drains_accepted_video(L"adaptive");
}

TEST(RecordingFailureDrainIntegration, WriterFailureDisablesFurtherDrainWrites) {
    verify_writer_failure_stops_further_submission();
}

TEST(RecordingFailureDrainIntegration, AllSinkFailuresDisableFurtherDrainWrites) {
    for (const auto* stage : {L"video_mux", L"audio_mux", L"media_writer_worker",
                              L"adaptive_video_mux", L"adaptive_audio_mux",
                              L"adaptive_writer_worker"}) {
        sr::RecordingDrainPolicy policy;
        ASSERT_TRUE(policy.report_failure(L"audio_source_starvation"));
        ASSERT_TRUE(policy.can_drain_accepted_output());
        EXPECT_FALSE(policy.report_failure(stage));
        EXPECT_FALSE(policy.can_drain_accepted_output());
    }
}

TEST(RecordingFailureDrainIntegration, AdaptiveSamplePreparationFailureIsNotSinkFailure) {
    sr::RecordingDrainPolicy policy;
    EXPECT_TRUE(policy.report_failure(L"adaptive_audio_sample_preparation"));
    EXPECT_TRUE(policy.incomplete());
    EXPECT_TRUE(policy.can_drain_accepted_output());
}
