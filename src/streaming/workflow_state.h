#pragma once

#include <atomic>
#include <cstdint>

namespace sr {

enum class RecordingState : uint8_t {
    Idle,
    Preparing,
    Authorizing,
    CreatingBroadcast,
    Connecting,
    WaitingForLive,
    Recording,
    Reconnecting,
    Stopping,
    Finalizing,
    Completed,
    Failed,
    Cancelled,
};

enum class TranscriptionState : uint8_t {
    NotRequested,
    Queued,
    PreparingAudio,
    LoadingModel,
    Transcribing,
    GeneratingSubtitles,
    WaitingForArchive,
    UploadingSubtitles,
    Completed,
    Failed,
    Cancelled,
};

constexpr bool can_transition(RecordingState from, RecordingState to) noexcept {
    if (from == to) return true;
    switch (from) {
    case RecordingState::Idle:
        return to == RecordingState::Preparing;
    case RecordingState::Preparing:
        return to == RecordingState::Authorizing ||
               to == RecordingState::CreatingBroadcast ||
               to == RecordingState::Recording ||
               to == RecordingState::Failed || to == RecordingState::Cancelled;
    case RecordingState::Authorizing:
        return to == RecordingState::CreatingBroadcast ||
               to == RecordingState::Failed || to == RecordingState::Cancelled;
    case RecordingState::CreatingBroadcast:
        return to == RecordingState::Connecting ||
               to == RecordingState::Failed || to == RecordingState::Cancelled;
    case RecordingState::Connecting:
        return to == RecordingState::WaitingForLive ||
               to == RecordingState::Reconnecting ||
               to == RecordingState::Failed || to == RecordingState::Cancelled;
    case RecordingState::WaitingForLive:
        return to == RecordingState::Recording ||
               to == RecordingState::Reconnecting ||
               to == RecordingState::Stopping ||
               to == RecordingState::Failed || to == RecordingState::Cancelled;
    case RecordingState::Recording:
        return to == RecordingState::Reconnecting ||
               to == RecordingState::Stopping || to == RecordingState::Failed;
    case RecordingState::Reconnecting:
        return to == RecordingState::Connecting ||
               to == RecordingState::Recording ||
               to == RecordingState::Stopping ||
               to == RecordingState::Failed || to == RecordingState::Cancelled;
    case RecordingState::Stopping:
        return to == RecordingState::Finalizing ||
               to == RecordingState::Failed || to == RecordingState::Cancelled;
    case RecordingState::Finalizing:
        return to == RecordingState::Completed || to == RecordingState::Failed;
    case RecordingState::Completed:
    case RecordingState::Failed:
    case RecordingState::Cancelled:
        return to == RecordingState::Idle;
    }
    return false;
}

constexpr bool can_transition(TranscriptionState from,
                              TranscriptionState to) noexcept {
    if (from == to) return true;
    switch (from) {
    case TranscriptionState::NotRequested:
        return to == TranscriptionState::Queued;
    case TranscriptionState::Queued:
        return to == TranscriptionState::PreparingAudio ||
               to == TranscriptionState::Failed ||
               to == TranscriptionState::Cancelled;
    case TranscriptionState::PreparingAudio:
        return to == TranscriptionState::LoadingModel ||
               to == TranscriptionState::Failed ||
               to == TranscriptionState::Cancelled;
    case TranscriptionState::LoadingModel:
        return to == TranscriptionState::Transcribing ||
               to == TranscriptionState::Failed ||
               to == TranscriptionState::Cancelled;
    case TranscriptionState::Transcribing:
        return to == TranscriptionState::GeneratingSubtitles ||
               to == TranscriptionState::Completed ||
               to == TranscriptionState::Failed ||
               to == TranscriptionState::Cancelled;
    case TranscriptionState::GeneratingSubtitles:
        return to == TranscriptionState::WaitingForArchive ||
               to == TranscriptionState::Completed ||
               to == TranscriptionState::Failed ||
               to == TranscriptionState::Cancelled;
    case TranscriptionState::WaitingForArchive:
        return to == TranscriptionState::UploadingSubtitles ||
               to == TranscriptionState::Completed ||
               to == TranscriptionState::Failed ||
               to == TranscriptionState::Cancelled;
    case TranscriptionState::UploadingSubtitles:
        return to == TranscriptionState::Completed ||
               to == TranscriptionState::Failed ||
               to == TranscriptionState::Cancelled;
    case TranscriptionState::Failed:
        return to == TranscriptionState::Queued;
    case TranscriptionState::Completed:
    case TranscriptionState::Cancelled:
        return false;
    }
    return false;
}

enum class TransitionResult : uint8_t { Applied, AlreadyAtState, Invalid };

// The atomic state is the synchronization boundary. Side effects for a
// transition must run only for Applied; observers can safely read snapshots.
template <typename State>
class AtomicLifecycle {
public:
    explicit AtomicLifecycle(State initial) noexcept : state_(initial) {}

    State state() const noexcept {
        return state_.load(std::memory_order_acquire);
    }

    TransitionResult transition(State next) noexcept {
        auto current = state_.load(std::memory_order_acquire);
        for (;;) {
            if (current == next) return TransitionResult::AlreadyAtState;
            if (!can_transition(current, next)) return TransitionResult::Invalid;
            if (state_.compare_exchange_weak(current, next,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                return TransitionResult::Applied;
            }
        }
    }

private:
    std::atomic<State> state_;
};

} // namespace sr
