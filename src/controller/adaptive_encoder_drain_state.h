#pragma once

#include <atomic>
#include <cstdint>

namespace sr {

enum class AdaptiveEncoderDrainStatus : uint8_t {
    NotAttempted,
    InProgress,
    Complete,
    Failed
};

// Tracks the coordinator-owned adaptive drain independently of general
// recording outcome. CFR fallback must only see Complete as success.
class AdaptiveEncoderDrainState {
public:
    void reset() noexcept {
        status_.store(AdaptiveEncoderDrainStatus::NotAttempted,
                      std::memory_order_release);
    }

    void begin() noexcept {
        status_.store(AdaptiveEncoderDrainStatus::InProgress,
                      std::memory_order_release);
    }

    void finish(bool encoder_flush_succeeded, bool coordinator_resolved) noexcept {
        if (status_.load(std::memory_order_acquire) !=
            AdaptiveEncoderDrainStatus::InProgress) return;
        const bool complete = encoder_flush_succeeded && coordinator_resolved;
        status_.store(complete ? AdaptiveEncoderDrainStatus::Complete
                               : AdaptiveEncoderDrainStatus::Failed,
                      std::memory_order_release);
    }

    AdaptiveEncoderDrainStatus status() const noexcept {
        return status_.load(std::memory_order_acquire);
    }

    bool completed() const noexcept {
        return status() == AdaptiveEncoderDrainStatus::Complete;
    }

private:
    std::atomic<AdaptiveEncoderDrainStatus> status_{
        AdaptiveEncoderDrainStatus::NotAttempted};
};

} // namespace sr
