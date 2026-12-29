#pragma once

#include <gst/allocators/gstdmabuf.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <gst/video/video-info-dma.h>

#include <cstdint>
#include <format>
#include <string>
#include <string_view>

namespace sr::fedora {

struct PipelineMemoryObservation {
    std::string stage;
    std::string caps;
    std::string memory_types;
    std::string drm_format;
    std::string plane_layout;
    std::uint32_t memory_count{};
    std::uint32_t dmabuf_memory_count{};
    std::uint64_t buffer_size_bytes{};
    std::int64_t buffer_offset{-1};
    std::int64_t buffer_offset_end{-1};
    std::int64_t pts_ns{-1};
    std::int64_t duration_ns{-1};
};

inline std::string pipeline_caps_to_string(const GstCaps* caps) {
    if (!caps) return "unavailable";
    gchar* raw = gst_caps_to_string(caps);
    std::string result = raw ? raw : "unavailable";
    g_free(raw);
    return result;
}

inline std::string pipeline_drm_format_from_caps(const GstCaps* caps) {
    if (!caps || !gst_video_is_dma_drm_caps(caps)) return {};

    GstVideoInfoDmaDrm info{};
    gst_video_info_dma_drm_init(&info);
    if (!gst_video_info_dma_drm_from_caps(&info, caps)) return {};

    gchar* raw = gst_video_dma_drm_fourcc_to_string(info.drm_fourcc, info.drm_modifier);
    std::string result = raw ? raw : "unavailable";
    g_free(raw);
    return result;
}

inline std::string pipeline_plane_layout(GstBuffer* buffer) {
    if (!buffer) return {};
    GstVideoMeta* meta = gst_buffer_get_video_meta(buffer);
    if (!meta) return {};

    std::string result = std::format("planes={} offsets=", meta->n_planes);
    for (guint plane = 0; plane < meta->n_planes; ++plane) {
        if (plane != 0) result += ',';
        result += std::to_string(meta->offset[plane]);
    }
    result += " strides=";
    for (guint plane = 0; plane < meta->n_planes; ++plane) {
        if (plane != 0) result += ',';
        result += std::to_string(meta->stride[plane]);
    }
    return result;
}

inline PipelineMemoryObservation observe_pipeline_memory(
    std::string_view stage, const GstCaps* caps, GstBuffer* buffer) {
    PipelineMemoryObservation observation;
    observation.stage = stage;
    observation.caps = pipeline_caps_to_string(caps);
    observation.drm_format = pipeline_drm_format_from_caps(caps);
    observation.plane_layout = pipeline_plane_layout(buffer);
    if (!buffer) return observation;

    observation.memory_count = gst_buffer_n_memory(buffer);
    for (guint index = 0; index < observation.memory_count; ++index) {
        GstMemory* memory = gst_buffer_peek_memory(buffer, index);
        if (index != 0) observation.memory_types += ',';
        observation.memory_types += memory && memory->allocator
            ? memory->allocator->mem_type : "unknown";
        if (memory && gst_is_dmabuf_memory(memory)) ++observation.dmabuf_memory_count;
    }
    observation.buffer_size_bytes = gst_buffer_get_size(buffer);
    observation.buffer_offset = GST_BUFFER_OFFSET(buffer) != GST_BUFFER_OFFSET_NONE
        ? static_cast<std::int64_t>(GST_BUFFER_OFFSET(buffer)) : -1;
    observation.buffer_offset_end = GST_BUFFER_OFFSET_END(buffer) != GST_BUFFER_OFFSET_NONE
        ? static_cast<std::int64_t>(GST_BUFFER_OFFSET_END(buffer)) : -1;
    observation.pts_ns = GST_BUFFER_PTS_IS_VALID(buffer)
        ? static_cast<std::int64_t>(GST_BUFFER_PTS(buffer)) : -1;
    observation.duration_ns = GST_BUFFER_DURATION_IS_VALID(buffer)
        ? static_cast<std::int64_t>(GST_BUFFER_DURATION(buffer)) : -1;
    return observation;
}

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
