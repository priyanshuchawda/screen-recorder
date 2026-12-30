#include <gst/allocators/gstdmabuf.h>
#include <gst/app/gstappsink.h>
#include <gst/gst.h>

#include <cstdio>
#include <string>
#include <string_view>

namespace {
constexpr guint kFramesToProbe = 12;
constexpr GstClockTime kPullTimeout = 2 * GST_SECOND;

void release_pipeline(GstElement* pipeline) {
    if (!pipeline) return;
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
}
} // namespace

int main(int argc, char** argv) {
    gst_init(&argc, &argv);
    const std::string_view device = argc > 1 ? argv[1] : "/dev/video0";

    GstElement* pipeline = gst_pipeline_new("v4l2-dmabuf-probe");
    GstElement* source = gst_element_factory_make("v4l2src", "source");
    GstElement* filter = gst_element_factory_make("capsfilter", "capture-caps");
    GstElement* sink = gst_element_factory_make("appsink", "probe-sink");
    if (!pipeline || !source || !filter || !sink) {
        std::fprintf(stderr, "Required GStreamer elements are unavailable.\n");
        if (pipeline) gst_object_unref(pipeline);
        if (source) gst_object_unref(source);
        if (filter) gst_object_unref(filter);
        if (sink) gst_object_unref(sink);
        return 2;
    }

    const std::string device_path(device);
    g_object_set(source,
                 "device", device_path.c_str(),
                 "io-mode", 4, // GST_V4L2_IO_DMABUF
                 "num-buffers", static_cast<gint>(kFramesToProbe),
                 nullptr);
    GstCaps* caps = gst_caps_from_string(
        "video/x-raw,format=YUY2,width=640,height=480,framerate=30/1");
    g_object_set(filter, "caps", caps, nullptr);
    gst_caps_unref(caps);
    g_object_set(sink,
                 "emit-signals", FALSE,
                 "sync", FALSE,
                 "max-buffers", kFramesToProbe,
                 nullptr);

    gst_bin_add_many(GST_BIN(pipeline), source, filter, sink, nullptr);
    if (!gst_element_link_many(source, filter, sink, nullptr)) {
        std::fprintf(stderr, "Could not link the requested V4L2 capture mode.\n");
        release_pipeline(pipeline);
        return 2;
    }
    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        std::fprintf(stderr, "Could not start V4L2 DMA-BUF capture.\n");
        release_pipeline(pipeline);
        return 2;
    }

    guint buffers = 0;
    guint dmabuf_buffers = 0;
    guint dmabuf_memories = 0;
    while (buffers < kFramesToProbe) {
        GstSample* sample = gst_app_sink_try_pull_sample(
            GST_APP_SINK(sink), kPullTimeout);
        if (!sample) break;

        GstBuffer* buffer = gst_sample_get_buffer(sample);
        bool all_dmabuf = gst_buffer_n_memory(buffer) != 0;
        for (guint i = 0; i < gst_buffer_n_memory(buffer); ++i) {
            if (gst_is_dmabuf_memory(gst_buffer_peek_memory(buffer, i))) {
                ++dmabuf_memories;
            } else {
                all_dmabuf = false;
            }
        }
        ++buffers;
        if (all_dmabuf) ++dmabuf_buffers;
        gst_sample_unref(sample);
    }

    release_pipeline(pipeline);
    std::printf("device=%s buffers=%u dmabuf_buffers=%u dmabuf_memories=%u\n",
                device_path.c_str(), buffers, dmabuf_buffers, dmabuf_memories);
    return buffers == kFramesToProbe && dmabuf_buffers == kFramesToProbe ? 0 : 1;
}
