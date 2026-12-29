#pragma once

#include <cstdint>
#include <format>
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

}  // namespace sr::fedora
