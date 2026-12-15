#include <gtest/gtest.h>

#include <atomic>
#include <thread>
#include <vector>

#include "streaming/workflow_state.h"

namespace sr {
namespace {

TEST(RecordingLifecycle, RequiresLiveConfirmationAndFinalizationOrder) {
    AtomicLifecycle<RecordingState> lifecycle{RecordingState::Idle};
    EXPECT_EQ(lifecycle.transition(RecordingState::Preparing),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(RecordingState::Authorizing),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(RecordingState::CreatingBroadcast),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(RecordingState::Connecting),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(RecordingState::Recording),
              TransitionResult::Invalid);
    EXPECT_EQ(lifecycle.transition(RecordingState::WaitingForLive),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(RecordingState::Recording),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(RecordingState::Stopping),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(RecordingState::Finalizing),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(RecordingState::Completed),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(RecordingState::Preparing),
              TransitionResult::Invalid);
    EXPECT_EQ(lifecycle.transition(RecordingState::Idle),
              TransitionResult::Applied);
}

TEST(RecordingLifecycle, AllowsLocalRecordingAndBoundedReconnectPath) {
    AtomicLifecycle<RecordingState> local{RecordingState::Idle};
    EXPECT_EQ(local.transition(RecordingState::Preparing),
              TransitionResult::Applied);
    EXPECT_EQ(local.transition(RecordingState::Recording),
              TransitionResult::Applied);
    EXPECT_EQ(local.transition(RecordingState::Reconnecting),
              TransitionResult::Applied);
    EXPECT_EQ(local.transition(RecordingState::Recording),
              TransitionResult::Applied);
    EXPECT_EQ(local.transition(RecordingState::Stopping),
              TransitionResult::Applied);
}

TEST(RecordingLifecycle, ConcurrentDuplicateTransitionsAreIdempotent) {
    AtomicLifecycle<RecordingState> lifecycle{RecordingState::Idle};
    std::atomic<int> applied{0};
    std::vector<std::thread> workers;
    workers.reserve(12);
    for (int i = 0; i < 12; ++i) {
        workers.emplace_back([&] {
            if (lifecycle.transition(RecordingState::Preparing) ==
                TransitionResult::Applied) {
                applied.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& worker : workers) worker.join();
    EXPECT_EQ(applied.load(std::memory_order_relaxed), 1);
    EXPECT_EQ(lifecycle.state(), RecordingState::Preparing);
}

TEST(TranscriptionLifecycle, RetryAndSubtitleStagesAreIndependent) {
    AtomicLifecycle<TranscriptionState> lifecycle{TranscriptionState::NotRequested};
    EXPECT_EQ(lifecycle.transition(TranscriptionState::Queued),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(TranscriptionState::PreparingAudio),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(TranscriptionState::LoadingModel),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(TranscriptionState::Transcribing),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(TranscriptionState::Failed),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(TranscriptionState::Queued),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(TranscriptionState::PreparingAudio),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(TranscriptionState::LoadingModel),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(TranscriptionState::Transcribing),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(TranscriptionState::GeneratingSubtitles),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(TranscriptionState::WaitingForArchive),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(TranscriptionState::UploadingSubtitles),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(TranscriptionState::Completed),
              TransitionResult::Applied);
    EXPECT_EQ(lifecycle.transition(TranscriptionState::Queued),
              TransitionResult::Invalid);
}

} // namespace
} // namespace sr
