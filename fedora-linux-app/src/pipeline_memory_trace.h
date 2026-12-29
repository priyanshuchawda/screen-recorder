#pragma once

#include <cstdint>
#include <format>
#include <string>
#include <string_view>

namespace sr::fedora {

struct PipelineMemoryObservation {
    std::string_view stage;
    std::string_view caps;
    std::string_view memory_types;
    std::string_view drm_format;
    std::string_view plane_layout;
    std::uint32_t memory_count{};
    std::uint32_t dmabuf_memory_count{};
    std::uint64_t buffer_size_bytes{};
    std::int64_t buffer_offset{-1};
    std::int64_t buffer_offset_end{-1};
    std::int64_t pts_ns{-1};
    std::int64_t duration_ns{-1};
};

inline std::string format_pipeline_memory_observation(
    const PipelineMemoryObservation& observation) {
    return std::format(
        "stage={} caps={} memories={} dmabuf_memories={} memory_types={} "
        "buffer_size_bytes={} buffer_offset={} buffer_offset_end={} "
        "drm_format={} plane_layout={} pts_ns={} duration_ns={}",
        observation.stage, observation.caps, observation.memory_count,
        observation.dmabuf_memory_count,
        observation.memory_types.empty() ? "unavailable" : observation.memory_types,
        observation.buffer_size_bytes, observation.buffer_offset,
        observation.buffer_offset_end,
        observation.drm_format.empty() ? "unavailable" : observation.drm_format,
        observation.plane_layout.empty() ? "unavailable" : observation.plane_layout,
        observation.pts_ns, observation.duration_ns);
}

}  // namespace sr::fedora
