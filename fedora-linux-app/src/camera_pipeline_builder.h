#pragma once

#include <cstddef>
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

inline std::string build_camera_capture_source(std::string_view device,
                                               bool high_quality) {
    if (high_quality) {
        return std::format(
            "v4l2src device=\"{}\" io-mode=mmap do-timestamp=true "
            "! image/jpeg,width=1280,height=720,framerate=30/1 "
            // Bound/drop stale complete V4L2 JPEG frames before VA decode.
            "! queue name=camera_source_queue max-size-buffers=1 max-size-bytes=0 max-size-time=0 leaky=downstream "
            "! jpegparse ! vajpegdec "
            "! tee name=camera_tee ", device);
    }
    // The integrated webcam's 640x480 YUY2 mode exports DMA-BUFs at 30 fps.
    // VA VPP scales/drops frames on the GPU for the selected overlay profile.
    return std::format(
        "v4l2src device=\"{}\" io-mode=dmabuf do-timestamp=true "
        "! video/x-raw,format=YUY2,width=640,height=480,framerate=30/1 "
        "! queue name=camera_source_queue max-size-buffers=1 max-size-bytes=0 max-size-time=0 leaky=downstream "
        "! tee name=camera_tee ", device);
}

inline std::string build_va_camera_preview_branch(
    bool enabled, int width, int height, int fps, bool horizontal_flip,
    std::size_t queue_buffers = 3) {
    if (!enabled) return {};
    return std::format(
        "camera_tee. ! queue name=camera_preview_queue max-size-buffers={} "
        "max-size-bytes=0 max-size-time=0 leaky=downstream "
        "! videorate name=camera_preview_rate drop-only=true "
        "! video/x-raw,framerate={}/1 "
        "! vapostproc name=camera_preview_vpp video-direction={} "
        "! video/x-raw(memory:DMABuf),format=DMA_DRM,width={},height={},framerate={}/1 "
        "! gtk4paintablesink name=recording_camera_preview_sink sync=false ",
        queue_buffers, fps, horizontal_flip ? "horiz" : "identity",
        width, height, fps);
}

inline std::string build_va_camera_preview_graph(
    std::string_view device, bool high_quality, int width, int height, int fps,
    bool horizontal_flip, std::size_t queue_buffers = 1) {
    const auto source = high_quality
        ? std::format(
            "v4l2src device=\"{}\" io-mode=mmap do-timestamp=true "
            "! image/jpeg,width=1280,height=720,framerate=30/1 ", device)
        : std::format(
            "v4l2src device=\"{}\" io-mode=dmabuf do-timestamp=true "
            "! video/x-raw,format=YUY2,width=640,height=480,framerate=30/1 ",
            device);
    return std::format(
        "{}! queue name=camera_preview_input_queue max-size-buffers={} "
        "max-size-bytes=0 max-size-time=0 leaky=downstream "
        "{}"
        "! vapostproc name=camera_preview_vpp video-direction={} "
        "! video/x-raw(memory:DMABuf),format=DMA_DRM,width={},height={},framerate={}/1 "
        "! gtk4paintablesink name=camera_preview_sink sync=false",
        source, queue_buffers, high_quality ? "! jpegparse ! vajpegdec " : "",
        horizontal_flip ? "horiz" : "identity",
        width, height, fps);
}

inline std::string build_software_camera_preview_graph(
    std::string_view device, int width, int height, int fps,
    bool horizontal_flip, std::size_t queue_buffers = 1) {
    return std::format(
        "v4l2src device=\"{}\" do-timestamp=true "
        "! queue name=camera_preview_input_queue max-size-buffers={} "
        "max-size-bytes=0 max-size-time=0 leaky=downstream "
        "! videoconvert name=camera_preview_convert ! videoscale "
        "! videorate drop-only=true "
        "! video/x-raw,format=BGRA,width={},height={},framerate={}/1 {} "
        "! gtk4paintablesink name=camera_preview_sink sync=false",
        device, queue_buffers, width, height, fps,
        horizontal_flip ? "! videoflip method=horizontal-flip" : "");
}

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
        "! videorate name=camera_record_rate drop-only=true ! video/x-raw,framerate={}/1 "
        "! vapostproc name=camera_vpp video-direction={} "
        "! video/x-raw(memory:VAMemory),format=NV12,width={},height={},framerate={}/1 "
        "! queue name=camera_record_gpu_queue max-size-buffers=1 max-size-bytes=0 max-size-time=0 leaky=downstream "
        "! camera_compositor.sink_1 {}",
        screen_processing,
        config.camera_width, config.camera_height, config.width, config.height,
        config.fps, config.encoded_output, config.camera_source,
        config.camera_fps, config.horizontal_flip ? "horiz" : "identity",
        config.camera_width, config.camera_height, config.camera_fps,
        config.preview_branch);
}

}  // namespace sr::fedora
