#pragma once

#include <format>
#include <string>
#include <string_view>

namespace sr::fedora {

struct VaCameraCompositionConfig {
    std::string_view screen_source;
    std::string_view camera_source;
    std::string_view preview_branch;
    std::string_view encoded_output;
    int width{};
    int height{};
    int fps{};
    int camera_width{};
    int camera_height{};
    int camera_fps{};
    bool horizontal_flip{};
    bool screen_dmabuf{};
};

inline std::string build_va_camera_composition_graph(
    const VaCameraCompositionConfig& config) {
    const auto screen_processing = config.screen_dmabuf
        ? std::format(
            "{}! vapostproc name=screen_vpp ! "
            "video/x-raw(memory:VAMemory),format=NV12,width={},height={} "
            "! videorate name=video_rate ! "
            "video/x-raw(memory:VAMemory),format=NV12,width={},height={},framerate={}/1 ",
            config.screen_source, config.width, config.height,
            config.width, config.height, config.fps)
        : std::format(
            "{}! videorate name=video_rate ! video/x-raw,framerate={}/1 "
            "! vapostproc name=screen_vpp ! "
            "video/x-raw(memory:VAMemory),format=NV12,width={},height={},framerate={}/1 ",
            config.screen_source, config.fps, config.width, config.height, config.fps);
    return std::format(
        "{}"
        "! queue name=screen_gpu_queue max-size-buffers=3 max-size-bytes=0 max-size-time=0 leaky=downstream "
        "! vacompositor name=camera_compositor sink_1::xpos=24 sink_1::ypos=24 sink_1::width={} sink_1::height={} "
        "! video/x-raw(memory:VAMemory),format=NV12,width={},height={},framerate={}/1 {} "
        "{} "
        "camera_tee. ! queue name=camera_record_input_queue max-size-buffers=1 max-size-bytes=0 max-size-time=0 leaky=downstream "
        "! videoscale ! videorate name=camera_record_rate "
        "! video/x-raw,format=BGRA,width={},height={},framerate={}/1 "
        "! vapostproc name=camera_vpp video-direction={} ! video/x-raw(memory:VAMemory),format=NV12,width={},height={},framerate={}/1 "
        "! queue name=camera_record_gpu_queue max-size-buffers=1 max-size-bytes=0 max-size-time=0 leaky=downstream "
        "! camera_compositor.sink_1 {}",
        screen_processing,
        config.camera_width, config.camera_height, config.width, config.height,
        config.fps, config.encoded_output, config.camera_source,
        config.camera_width, config.camera_height, config.camera_fps,
        config.horizontal_flip ? "horiz" : "identity",
        config.camera_width, config.camera_height, config.camera_fps,
        config.preview_branch);
}

}  // namespace sr::fedora
