#pragma once

#include <cstdint>

namespace sr {

// Shared by the WASAPI worker and deterministic control-flow tests. A terminal
// error is acted on immediately after the current GetBuffer/ReleaseBuffer pair.
class AudioCaptureWorkerTermination {
public:
    void fail(int32_t error) noexcept {
        failed_ = true;
        error_ = error;
    }
    bool should_exit_event_loop() const noexcept { return failed_; }
    bool should_publish_failure(bool running) const noexcept { return failed_ && running; }
    int32_t error() const noexcept { return error_; }
private:
    bool failed_ = false;
    int32_t error_ = 0;
};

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
    static constexpr uint32_t kMaxConsecutiveCaptureErrors = 8;

    static bool should_fail_capture_worker(bool terminal_hresult,
                                           uint32_t consecutive_errors) noexcept {
        return terminal_hresult || consecutive_errors >= kMaxConsecutiveCaptureErrors;
    }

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
