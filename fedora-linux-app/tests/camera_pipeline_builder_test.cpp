#include "camera_pipeline_builder.h"

#include <gst/gst.h>
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace {

struct GstPipelineUnref {
    void operator()(GstElement* pipeline) const {
        if (pipeline) gst_object_unref(pipeline);
    }
};

void count_handoff(GstElement*, GstBuffer*, GstPad*, gpointer data) {
    static_cast<std::atomic_uint64_t*>(data)->fetch_add(1, std::memory_order_relaxed);
}

}  // namespace

TEST(CameraPipelineBuilder, KeepsThirtyFpsScreenAndTenFpsCameraInVaMemory) {
    gst_init(nullptr, nullptr);
    const auto has_factory = [](const char* name) {
        GstElementFactory* factory = gst_element_factory_find(name);
        if (!factory) return false;
        gst_object_unref(factory);
        return true;
    };
    if (!has_factory("vapostproc") || !has_factory("vacompositor")) {
        GTEST_SKIP() << "GStreamer VA post-processing/composition is unavailable";
    }

    const auto graph = sr::fedora::build_va_camera_composition_graph({
        "videotestsrc num-buffers=60 pattern=smpte ! "
        "video/x-raw,format=BGRA,width=848,height=480,framerate=30/1 ",
        "videotestsrc num-buffers=20 pattern=ball ! "
        "video/x-raw,format=BGRA,width=320,height=180,framerate=10/1 ! tee name=camera_tee ",
        "", "! fakesink name=output sync=false signal-handoffs=true",
        848, 480, 30, 320, 180, 10, true});
    EXPECT_NE(graph.find("vapostproc name=camera_vpp video-direction=horiz"), std::string::npos);
    const auto natural_graph = sr::fedora::build_va_camera_composition_graph({
        "videotestsrc ! video/x-raw,format=BGRA,width=848,height=480,framerate=30/1 ",
        "videotestsrc ! video/x-raw,format=BGRA,width=320,height=180,framerate=10/1 ! tee name=camera_tee ",
        "", "! fakesink", 848, 480, 30, 320, 180, 10, false});
    EXPECT_NE(natural_graph.find("vapostproc name=camera_vpp video-direction=identity"), std::string::npos);

    const auto dmabuf_graph = sr::fedora::build_va_camera_composition_graph({
        "pipewiresrc ! capsfilter name=pipewire_dmabuf_caps caps=video/x-raw(memory:DMABuf),format=DMA_DRM ! "
        "queue name=raw_video_queue ",
        "v4l2src ! video/x-raw,format=YUY2 ! tee name=camera_tee ",
        "", "! fakesink", 848, 480, 30, 320, 180, 10, false, true});
    const auto import_position = dmabuf_graph.find("vapostproc name=screen_vpp");
    const auto cadence_position = dmabuf_graph.find("videorate name=video_rate");
    const auto compositor_position = dmabuf_graph.find("vacompositor name=camera_compositor");
    ASSERT_NE(import_position, std::string::npos);
    ASSERT_NE(cadence_position, std::string::npos);
    ASSERT_NE(compositor_position, std::string::npos);
    EXPECT_LT(import_position, cadence_position);
    EXPECT_LT(cadence_position, compositor_position);
    EXPECT_NE(dmabuf_graph.find("video/x-raw(memory:VAMemory),format=NV12"), std::string::npos);
    const auto camera_branch = graph.find("camera_tee.");
    ASSERT_NE(camera_branch, std::string::npos);
    EXPECT_EQ(graph.find("videoscale", camera_branch), std::string::npos);
    EXPECT_EQ(graph.find("format=BGRA", camera_branch), std::string::npos);

    const auto efficient_source = sr::fedora::build_camera_capture_source(
        "/dev/video0", false);
    EXPECT_NE(efficient_source.find("io-mode=dmabuf"), std::string::npos);
    EXPECT_NE(efficient_source.find("format=YUY2,width=640,height=480"), std::string::npos);
    const auto high_quality_source = sr::fedora::build_camera_capture_source(
        "/dev/video0", true);
    EXPECT_NE(high_quality_source.find("io-mode=mmap"), std::string::npos);
    EXPECT_NE(high_quality_source.find("jpegparse ! vajpegdec"), std::string::npos);
    EXPECT_LT(high_quality_source.find("camera_source_queue"),
              high_quality_source.find("jpegparse ! vajpegdec"));
    const auto preview = sr::fedora::build_va_camera_preview_branch(
        true, 640, 360, 30, true, 3);
    EXPECT_NE(preview.find("vapostproc name=camera_preview_vpp video-direction=horiz"),
              std::string::npos);
    EXPECT_NE(preview.find("memory:DMABuf"), std::string::npos);
    EXPECT_NE(preview.find("gtk4paintablesink"), std::string::npos);
    EXPECT_EQ(preview.find("videoconvert"), std::string::npos);

    GError* error = nullptr;
    GstElement* parsed = gst_parse_launch(graph.c_str(), &error);
    if (error) {
        const std::string detail{error->message};
        g_clear_error(&error);
        if (parsed) gst_object_unref(parsed);
        FAIL() << detail;
    }
    ASSERT_NE(parsed, nullptr);
    std::unique_ptr<GstElement, GstPipelineUnref> pipeline(parsed);

    GstElement* output = gst_bin_get_by_name(GST_BIN(pipeline.get()), "output");
    ASSERT_NE(output, nullptr);
    std::unique_ptr<GstElement, GstPipelineUnref> output_ref(output);
    std::atomic_uint64_t output_frames{};
    g_signal_connect(output, "handoff", G_CALLBACK(count_handoff), &output_frames);

    ASSERT_NE(gst_element_set_state(pipeline.get(), GST_STATE_PLAYING),
              GST_STATE_CHANGE_FAILURE);
    GstBus* bus = gst_element_get_bus(pipeline.get());
    GstMessage* message = gst_bus_timed_pop_filtered(
        bus, 15 * GST_SECOND,
        static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    gst_object_unref(bus);
    ASSERT_NE(message, nullptr) << "synthetic VA camera graph did not finish";
    if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
        GError* pipeline_error = nullptr;
        gchar* debug = nullptr;
        gst_message_parse_error(message, &pipeline_error, &debug);
        const std::string detail = pipeline_error ? pipeline_error->message : "unknown error";
        g_clear_error(&pipeline_error);
        g_free(debug);
        gst_message_unref(message);
        FAIL() << detail;
    }
    gst_message_unref(message);

    EXPECT_GE(output_frames.load(std::memory_order_relaxed), 60U);
    EXPECT_LE(output_frames.load(std::memory_order_relaxed), 70U);
    GstPad* sink_pad = gst_element_get_static_pad(output, "sink");
    ASSERT_NE(sink_pad, nullptr);
    GstCaps* caps = gst_pad_get_current_caps(sink_pad);
    gst_object_unref(sink_pad);
    ASSERT_NE(caps, nullptr);
    gchar* caps_text = gst_caps_to_string(caps);
    const std::string negotiated_caps = caps_text ? caps_text : "";
    g_free(caps_text);
    gst_caps_unref(caps);
    EXPECT_NE(negotiated_caps.find("memory:VAMemory"), std::string::npos);
    EXPECT_NE(negotiated_caps.find("NV12"), std::string::npos);
    gst_element_set_state(pipeline.get(), GST_STATE_NULL);
}

TEST(CameraPipelineBuilder, IdlePreviewPrefersVaDmaBufAndKeepsSoftwareFallback) {
    const auto gpu_preview = sr::fedora::build_va_camera_preview_graph(
        "/dev/video0", true, 1280, 720, 30, false);
    EXPECT_NE(gpu_preview.find("io-mode=mmap"), std::string::npos);
    EXPECT_NE(gpu_preview.find("jpegparse ! vajpegdec"), std::string::npos);
    EXPECT_LT(gpu_preview.find("camera_preview_input_queue"),
              gpu_preview.find("jpegparse ! vajpegdec"));
    EXPECT_NE(gpu_preview.find("vapostproc name=camera_preview_vpp video-direction=identity"),
              std::string::npos);
    EXPECT_NE(gpu_preview.find("video/x-raw(memory:DMABuf),format=DMA_DRM"),
              std::string::npos);
    EXPECT_EQ(gpu_preview.find("drm-format=NV12:0x0100000000000002"),
              std::string::npos);
    EXPECT_NE(gpu_preview.find("gtk4paintablesink"), std::string::npos);
    EXPECT_EQ(gpu_preview.find("videoconvert"), std::string::npos);
    EXPECT_EQ(gpu_preview.find("videoscale"), std::string::npos);

    const auto efficient_gpu_preview = sr::fedora::build_va_camera_preview_graph(
        "/dev/video0", false, 640, 480, 30, false);
    EXPECT_NE(efficient_gpu_preview.find("io-mode=dmabuf"), std::string::npos);
    EXPECT_NE(efficient_gpu_preview.find("format=YUY2,width=640,height=480"),
              std::string::npos);

    const auto fallback = sr::fedora::build_software_camera_preview_graph(
        "/dev/video0", 1280, 720, 30, false);
    EXPECT_NE(fallback.find("videoconvert"), std::string::npos);
    EXPECT_NE(fallback.find("videoscale"), std::string::npos);
    EXPECT_NE(fallback.find("gtk4paintablesink"), std::string::npos);
}
