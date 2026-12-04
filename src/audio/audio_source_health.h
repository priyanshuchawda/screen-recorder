#pragma once

#include <cstdint>

namespace sr {

// WASAPI shared-mode capture should continue yielding packets even when the
// input is silent; silence is delivered as packets with a silent flag. Treat a
// prolonged absence of all packets as a stalled source, separately from
// packet-local mixer loss.
class AudioSourceHealth {
public:
    static constexpr uint64_t kStarvationTimeoutMs = 2'000;

    static bool is_starved(bool enabled, bool started, bool require_first_packet,
                           uint64_t capture_packets, uint64_t started_at_ms,
                           uint64_t last_packet_ms, uint64_t now_ms) noexcept {
        if (!enabled || !started || (!require_first_packet && capture_packets == 0) ||
            started_at_ms == 0 || now_ms < started_at_ms)
            return false;
        const uint64_t last_activity = last_packet_ms >= started_at_ms
            ? last_packet_ms : started_at_ms;
        return now_ms >= last_activity && now_ms - last_activity >= kStarvationTimeoutMs;
    }

    static uint64_t milliseconds_until_starvation(bool enabled, bool started,
                                                   bool require_first_packet,
                                                   uint64_t capture_packets,
                                                   uint64_t started_at_ms,
                                                   uint64_t last_packet_ms,
                                                   uint64_t now_ms) noexcept {
        if (!enabled || !started || (!require_first_packet && capture_packets == 0) ||
            started_at_ms == 0 || now_ms < started_at_ms)
            return UINT64_MAX;
        const uint64_t last_activity = last_packet_ms >= started_at_ms
            ? last_packet_ms : started_at_ms;
        const uint64_t elapsed = now_ms >= last_activity ? now_ms - last_activity : 0;
        return elapsed >= kStarvationTimeoutMs ? 0 : kStarvationTimeoutMs - elapsed;
    }
};

} // namespace sr
