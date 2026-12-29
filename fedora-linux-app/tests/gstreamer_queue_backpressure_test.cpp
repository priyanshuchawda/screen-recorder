#include "pipeline_queue_trace.h"

#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace {

struct QueueTestState {
    std::atomic_uint64_t delivered_buffers{};
    std::atomic_uint64_t last_delivered_offset{GST_BUFFER_OFFSET_NONE};
    std::atomic_uint max_level_buffers{};
};

void record_level_change(GObject* object, GParamSpec*, gpointer data) {
    auto* state = static_cast<QueueTestState*>(data);
    guint level = 0;
    g_object_get(object, "current-level-buffers", &level, nullptr);
    auto previous = state->max_level_buffers.load(std::memory_order_relaxed);
    while (previous < level && !state->max_level_buffers.compare_exchange_weak(
                                   previous, level, std::memory_order_relaxed)) {}
}

void record_handoff(GstElement*, GstBuffer* buffer, GstPad*, gpointer data) {
    auto* state = static_cast<QueueTestState*>(data);
    state->delivered_buffers.fetch_add(1, std::memory_order_relaxed);
    state->last_delivered_offset.store(GST_BUFFER_OFFSET(buffer), std::memory_order_relaxed);
}

struct GstObjectUnref {
    void operator()(GstElement* object) const {
        if (object) gst_object_unref(object);
    }
};

}  // namespace

TEST(GStreamerQueueBackpressure, LeakyQueueStaysBoundedAndKeepsNewestBuffers) {
    gst_init(nullptr, nullptr);

    GError* error = nullptr;
    GstElement* parsed = gst_parse_launch(
        "appsrc name=source format=time block=false max-bytes=0 ! "
        "queue name=bounded max-size-buffers=2 max-size-bytes=0 max-size-time=0 "
        "leaky=downstream notify-levels=true ! "
        "identity sleep-time=50000 ! "
        "fakesink name=sink sync=false signal-handoffs=true",
        &error);
    if (error) {
        const std::string detail{error->message};
        g_clear_error(&error);
        if (parsed) gst_object_unref(parsed);
        FAIL() << detail;
    }
    ASSERT_NE(parsed, nullptr);
    std::unique_ptr<GstElement, GstObjectUnref> pipeline(parsed);

    GstElement* source = gst_bin_get_by_name(GST_BIN(pipeline.get()), "source");
    GstElement* queue = gst_bin_get_by_name(GST_BIN(pipeline.get()), "bounded");
    GstElement* sink = gst_bin_get_by_name(GST_BIN(pipeline.get()), "sink");
    ASSERT_NE(source, nullptr);
    ASSERT_NE(queue, nullptr);
    ASSERT_NE(sink, nullptr);
    std::unique_ptr<GstElement, GstObjectUnref> source_ref(source);
    std::unique_ptr<GstElement, GstObjectUnref> queue_ref(queue);
    std::unique_ptr<GstElement, GstObjectUnref> sink_ref(sink);

    QueueTestState state;
    sr::fedora::attach_pipeline_queue_trace(queue, "backpressure-test");
    g_signal_connect(queue, "notify::current-level-buffers",
                     G_CALLBACK(record_level_change), &state);
    g_signal_connect(sink, "handoff", G_CALLBACK(record_handoff), &state);

    ASSERT_NE(gst_element_set_state(pipeline.get(), GST_STATE_PLAYING),
              GST_STATE_CHANGE_FAILURE);
    constexpr std::uint64_t input_buffers = 40;
    for (std::uint64_t index = 0; index < input_buffers; ++index) {
        GstBuffer* buffer = gst_buffer_new_allocate(nullptr, 64, nullptr);
        ASSERT_NE(buffer, nullptr);
        GST_BUFFER_PTS(buffer) = index * GST_MSECOND;
        GST_BUFFER_DURATION(buffer) = GST_MSECOND;
        GST_BUFFER_OFFSET(buffer) = index;
        GST_BUFFER_OFFSET_END(buffer) = index + 1;
        ASSERT_EQ(gst_app_src_push_buffer(GST_APP_SRC(source), buffer), GST_FLOW_OK);
    }
    ASSERT_EQ(gst_app_src_end_of_stream(GST_APP_SRC(source)), GST_FLOW_OK);

    GstBus* bus = gst_element_get_bus(pipeline.get());
    GstMessage* message = gst_bus_timed_pop_filtered(
        bus, 10 * GST_SECOND, static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    gst_object_unref(bus);
    ASSERT_NE(message, nullptr) << "synthetic queue pipeline did not finish";
    const auto message_type = GST_MESSAGE_TYPE(message);
    if (message_type == GST_MESSAGE_ERROR) {
        GError* pipeline_error = nullptr;
        gchar* debug = nullptr;
        gst_message_parse_error(message, &pipeline_error, &debug);
        const std::string detail = pipeline_error ? pipeline_error->message : "unknown GStreamer error";
        g_clear_error(&pipeline_error);
        g_free(debug);
        gst_message_unref(message);
        FAIL() << detail;
    }
    gst_message_unref(message);
    const auto queue_snapshot = sr::fedora::pipeline_queue_snapshot(queue, true);
    gst_element_set_state(pipeline.get(), GST_STATE_NULL);

    ASSERT_TRUE(queue_snapshot.overrun_events.has_value());
    EXPECT_GT(*queue_snapshot.overrun_events, 0U);
    EXPECT_EQ(queue_snapshot.limits.max_buffers, 2U);
    EXPECT_EQ(queue_snapshot.limits.max_bytes, 0U);
    EXPECT_EQ(queue_snapshot.limits.max_time_ns, 0U);
    EXPECT_LE(queue_snapshot.current_buffers, 2U);
    EXPECT_GT(state.max_level_buffers.load(std::memory_order_relaxed), 0U);
    EXPECT_LE(state.max_level_buffers.load(std::memory_order_relaxed), 2U);
    EXPECT_GT(state.delivered_buffers.load(std::memory_order_relaxed), 0U);
    EXPECT_LT(state.delivered_buffers.load(std::memory_order_relaxed), input_buffers);
    EXPECT_EQ(state.last_delivered_offset.load(std::memory_order_relaxed), input_buffers - 1);
}
