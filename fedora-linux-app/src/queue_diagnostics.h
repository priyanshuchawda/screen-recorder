#pragma once

#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>

namespace sr::fedora {

struct QueueLimits {
    std::string_view name;
    std::uint64_t max_buffers{};
    std::uint64_t max_bytes{};
    std::uint64_t max_time_ns{};
};

inline std::string format_queue_limits(const QueueLimits& limits) {
    return std::format("queue={} max_buffers={} max_bytes={} max_time_ns={}",
                       limits.name, limits.max_buffers, limits.max_bytes,
                       limits.max_time_ns);
}

struct QueueSnapshot {
    QueueLimits limits;
    std::uint64_t current_buffers{};
    std::uint64_t current_bytes{};
    std::uint64_t current_time_ns{};
    std::optional<std::uint64_t> overrun_events;
};

inline std::string format_queue_snapshot(const QueueSnapshot& snapshot) {
    const auto overruns = snapshot.overrun_events
        ? std::to_string(*snapshot.overrun_events) : "not-traced";
    return std::format(
        "queue={} max_buffers={} max_bytes={} max_time_ns={} "
        "current_buffers={} current_bytes={} current_time_ns={} overrun_events={}",
        snapshot.limits.name, snapshot.limits.max_buffers, snapshot.limits.max_bytes,
        snapshot.limits.max_time_ns, snapshot.current_buffers,
        snapshot.current_bytes, snapshot.current_time_ns, overruns);
}

}  // namespace sr::fedora
