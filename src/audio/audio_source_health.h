#pragma once

#include <cstdint>

namespace sr {

enum class AudioCaptureWorkerState : uint8_t {
    Stopped,
    Starting,
    Running,
    RecoverableError,
    Stopping,
    Failed,
};

// Packet starvation is a microphone policy. Loopback may legitimately stop
// producing packets when no render stream is active. Capture-worker failures
// are detected independently for both sources.
class AudioSourceHealth {
public:
    static constexpr uint64_t kStarvationTimeoutMs = 2'000;

    static bool worker_failed(bool enabled, AudioCaptureWorkerState state) noexcept {
        return enabled && state == AudioCaptureWorkerState::Failed;
    }

    static bool is_starved(bool enabled, bool started, bool monitor_packet_progress,
                           uint64_t started_at_ms,
                           uint64_t last_packet_ms, uint64_t now_ms) noexcept {
        if (!enabled || !started || !monitor_packet_progress ||
            started_at_ms == 0 || now_ms < started_at_ms)
            return false;
        const uint64_t last_activity = last_packet_ms >= started_at_ms
            ? last_packet_ms : started_at_ms;
        return now_ms >= last_activity && now_ms - last_activity >= kStarvationTimeoutMs;
    }

    static uint64_t milliseconds_until_starvation(bool enabled, bool started,
                                                   bool monitor_packet_progress,
                                                   uint64_t started_at_ms,
                                                   uint64_t last_packet_ms,
                                                   uint64_t now_ms) noexcept {
        if (!enabled || !started || !monitor_packet_progress ||
            started_at_ms == 0 || now_ms < started_at_ms)
            return UINT64_MAX;
        const uint64_t last_activity = last_packet_ms >= started_at_ms
            ? last_packet_ms : started_at_ms;
        const uint64_t elapsed = now_ms >= last_activity ? now_ms - last_activity : 0;
        return elapsed >= kStarvationTimeoutMs ? 0 : kStarvationTimeoutMs - elapsed;
    }
};

} // namespace sr
