#pragma once

#include <cstdint>
#include <string_view>

namespace sr::fedora {

inline constexpr bool pipewire_dmabuf_enabled_by_default(std::string_view disable_value) {
    return disable_value != "1";
}

inline constexpr std::string_view pipewire_dmabuf_caps_fragment(bool requested) {
    return requested
        // GNOME's live screen node advertises BGRA with Intel Y tiling, and
        // this device's vapostproc sink accepts its AR24 DRM representation.
        // PipeWire's GStreamer format filter rejects DMA_DRM without this
        // explicit fourcc/modifier pair.
        ? "capsfilter name=pipewire_dmabuf_caps caps=\"video/x-raw(memory:DMABuf),format=DMA_DRM,drm-format=AR24:0x0100000000000002\" ! "
        : "";
}

inline constexpr bool should_retry_without_pipewire_dmabuf(
    bool probe_active, std::uint64_t encoded_frames, std::string_view source_name) {
    const bool capture_path_error = source_name == "screen_capture_source" ||
        source_name == "pipewire_dmabuf_caps" || source_name == "raw_video_queue" ||
        source_name == "video_rate" || source_name == "video_vpp" ||
        source_name == "screen_vpp";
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
