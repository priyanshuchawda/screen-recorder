#pragma once

#include <cstdint>
#include <string_view>

namespace sr::fedora {

inline constexpr std::string_view pipewire_dmabuf_caps_fragment(bool requested) {
    return requested
        // Leave drm-format unconstrained so PipeWire and the downstream VA
        // importer can intersect their supported modifiers.
        ? "capsfilter name=pipewire_dmabuf_caps caps=\"video/x-raw(memory:DMABuf),format=DMA_DRM\" ! "
        : "";
}

inline constexpr bool should_retry_without_pipewire_dmabuf(
    bool probe_active, std::uint64_t encoded_frames, std::string_view source_name) {
    const bool capture_path_error = source_name == "screen_capture_source" ||
        source_name == "pipewire_dmabuf_caps" || source_name == "raw_video_queue" ||
        source_name == "video_rate" || source_name == "video_vpp";
    return probe_active && encoded_frames == 0 && capture_path_error;
}

inline constexpr std::string_view pipewire_dmabuf_probe_status(
    bool active, bool fell_back, bool requested) {
    return active ? "attempted"
        : fell_back ? "baseline-retry"
        : requested ? "not-applicable"
        : "off";
}

} // namespace sr::fedora
