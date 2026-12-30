#include "pipeline_queue_trace.h"
#include "encoded_queue_policy.h"

#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <gtest/gtest.h>
#include <glib/gstdio.h>

#include <atomic>
#include <cstdint>
#include <format>
#include <memory>
#include <string>
#include <unistd.h>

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

void count_buffer_handoff(GstElement*, GstBuffer*, GstPad*, gpointer data) {
    static_cast<std::atomic_uint64_t*>(data)->fetch_add(1, std::memory_order_relaxed);
}

GstPadProbeReturn count_buffer_probe(GstPad*, GstPadProbeInfo* info, gpointer data) {
    if ((GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER) != 0) {
        static_cast<std::atomic_uint64_t*>(data)->fetch_add(1, std::memory_order_relaxed);
    }
    return GST_PAD_PROBE_OK;
}

struct GstObjectUnref {
    void operator()(GstElement* object) const {
        if (object) gst_object_unref(object);
    }
};

}  // namespace

TEST(GStreamerCadence, VideorateRepeatsTheLatestFrameToFillStaticGaps) {
    gst_init(nullptr, nullptr);

    GError* error = nullptr;
    GstElement* parsed = gst_parse_launch(
        "videotestsrc num-buffers=2 ! "
        "video/x-raw,format=I420,width=64,height=64,framerate=1/1 ! "
        "videorate name=rate ! video/x-raw,framerate=30/1 ! "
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
    GstElement* rate = gst_bin_get_by_name(GST_BIN(pipeline.get()), "rate");
    GstElement* sink = gst_bin_get_by_name(GST_BIN(pipeline.get()), "sink");
    ASSERT_NE(rate, nullptr);
    ASSERT_NE(sink, nullptr);
    std::unique_ptr<GstElement, GstObjectUnref> rate_ref(rate);
    std::unique_ptr<GstElement, GstObjectUnref> sink_ref(sink);

    gboolean drop_only = TRUE;
    g_object_get(rate, "drop-only", &drop_only, nullptr);
    EXPECT_FALSE(drop_only);
    std::atomic_uint64_t delivered_buffers{};
    g_signal_connect(sink, "handoff", G_CALLBACK(count_buffer_handoff),
                     &delivered_buffers);

    ASSERT_NE(gst_element_set_state(pipeline.get(), GST_STATE_PLAYING),
              GST_STATE_CHANGE_FAILURE);
    GstBus* bus = gst_element_get_bus(pipeline.get());
    GstMessage* message = gst_bus_timed_pop_filtered(
        bus, 5 * GST_SECOND,
        static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    gst_object_unref(bus);
    ASSERT_NE(message, nullptr) << "static cadence fixture did not finish";
    const bool reached_eos = GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS;
    gst_message_unref(message);

    guint64 duplicates = 0;
    guint64 output_frames = 0;
    g_object_get(rate, "duplicate", &duplicates, "out", &output_frames, nullptr);
    gst_element_set_state(pipeline.get(), GST_STATE_NULL);

    EXPECT_TRUE(reached_eos);
    EXPECT_GT(duplicates, 0U);
    EXPECT_GE(output_frames, 30U);
    EXPECT_EQ(delivered_buffers.load(std::memory_order_relaxed), output_frames);
}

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

TEST(GStreamerQueueBackpressure, CounterOnlyTraceRecordsAudioQueueOverrunsWithoutLogging) {
    gst_init(nullptr, nullptr);

    GError* error = nullptr;
    GstElement* parsed = gst_parse_launch(
        "appsrc name=source format=time block=false max-bytes=0 ! "
        "queue name=audio max-size-buffers=1 max-size-bytes=0 max-size-time=0 "
        "leaky=downstream ! identity sleep-time=30000 ! fakesink sync=false",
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
    GstElement* queue = gst_bin_get_by_name(GST_BIN(pipeline.get()), "audio");
    ASSERT_NE(source, nullptr);
    ASSERT_NE(queue, nullptr);
    std::unique_ptr<GstElement, GstObjectUnref> source_ref(source);
    std::unique_ptr<GstElement, GstObjectUnref> queue_ref(queue);
    sr::fedora::attach_pipeline_queue_trace(queue, "audio-continuity", false);

    ASSERT_NE(gst_element_set_state(pipeline.get(), GST_STATE_PLAYING),
              GST_STATE_CHANGE_FAILURE);
    for (std::uint64_t index = 0; index < 20; ++index) {
        GstBuffer* buffer = gst_buffer_new_allocate(nullptr, 128, nullptr);
        ASSERT_NE(buffer, nullptr);
        GST_BUFFER_PTS(buffer) = index * GST_MSECOND;
        GST_BUFFER_DURATION(buffer) = GST_MSECOND;
        ASSERT_EQ(gst_app_src_push_buffer(GST_APP_SRC(source), buffer), GST_FLOW_OK);
    }
    ASSERT_EQ(gst_app_src_end_of_stream(GST_APP_SRC(source)), GST_FLOW_OK);
    GstBus* bus = gst_element_get_bus(pipeline.get());
    GstMessage* message = gst_bus_timed_pop_filtered(
        bus, 5 * GST_SECOND, static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    gst_object_unref(bus);
    ASSERT_NE(message, nullptr) << "synthetic audio queue did not finish";
    const bool reached_eos = GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS;
    gst_message_unref(message);
    gst_element_set_state(pipeline.get(), GST_STATE_NULL);

    EXPECT_TRUE(reached_eos);
    const auto snapshot = sr::fedora::pipeline_queue_snapshot(queue, true);
    ASSERT_TRUE(snapshot.overrun_events.has_value());
    EXPECT_GT(*snapshot.overrun_events, 0U);
}

TEST(GStreamerQueueBackpressure, SlowMp4MuxInputPreservesEveryEncodedAccessUnit) {
    gst_init(nullptr, nullptr);
    const auto has_factory = [](const char* name) {
        GstElementFactory* factory = gst_element_factory_find(name);
        if (!factory) return false;
        gst_object_unref(factory);
        return true;
    };
    if (!has_factory("openh264enc") || !has_factory("openh264dec") ||
        !has_factory("mp4mux")) {
        GTEST_SKIP() << "OpenH264 and MP4 GStreamer plugins are required";
    }

    char path_template[] = "/tmp/fedora-recorder-slow-writer-XXXXXX";
    const int output_fd = g_mkstemp(path_template);
    ASSERT_GE(output_fd, 0);
    close(output_fd);
    const std::string output_path{path_template};
    const auto description = std::format(
        "videotestsrc is-live=true num-buffers=60 pattern=ball ! "
        "video/x-raw,format=I420,width=320,height=240,framerate=30/1 ! "
        "queue name=raw_video_queue max-size-buffers=3 max-size-bytes=0 "
        "max-size-time=0 leaky=downstream ! "
        "openh264enc bitrate=500000 gop-size=60 ! h264parse config-interval=-1 ! "
        "{} ! "
        "identity name=slow_writer sleep-time=50000 ! "
        "mp4mux faststart=true ! filesink location=\"{}\" sync=false",
        sr::fedora::kEncodedVideoQueueFragment, output_path);

    GError* error = nullptr;
    GstElement* parsed = gst_parse_launch(description.c_str(), &error);
    if (error) {
        const std::string detail{error->message};
        g_clear_error(&error);
        if (parsed) gst_object_unref(parsed);
        g_remove(output_path.c_str());
        FAIL() << detail;
    }
    ASSERT_NE(parsed, nullptr);
    std::unique_ptr<GstElement, GstObjectUnref> pipeline(parsed);
    GstElement* writer_queue = gst_bin_get_by_name(GST_BIN(pipeline.get()),
                                                    "encoded_video_queue");
    GstElement* raw_queue = gst_bin_get_by_name(GST_BIN(pipeline.get()), "raw_video_queue");
    ASSERT_NE(writer_queue, nullptr);
    ASSERT_NE(raw_queue, nullptr);
    std::unique_ptr<GstElement, GstObjectUnref> writer_queue_ref(writer_queue);
    std::unique_ptr<GstElement, GstObjectUnref> raw_queue_ref(raw_queue);

    std::atomic_uint64_t encoded_input_buffers{};
    std::atomic_uint64_t encoded_output_buffers{};
    GstPad* queue_sink_pad = gst_element_get_static_pad(writer_queue, "sink");
    GstPad* queue_src_pad = gst_element_get_static_pad(writer_queue, "src");
    ASSERT_NE(queue_sink_pad, nullptr);
    ASSERT_NE(queue_src_pad, nullptr);
    gst_pad_add_probe(queue_sink_pad, GST_PAD_PROBE_TYPE_BUFFER,
                      count_buffer_probe, &encoded_input_buffers, nullptr);
    gst_pad_add_probe(queue_src_pad, GST_PAD_PROBE_TYPE_BUFFER,
                      count_buffer_probe, &encoded_output_buffers, nullptr);
    gst_object_unref(queue_sink_pad);
    gst_object_unref(queue_src_pad);
    sr::fedora::attach_pipeline_queue_trace(writer_queue, "slow-mp4-writer");
    sr::fedora::attach_pipeline_queue_trace(raw_queue, "slow-mp4-raw-capture");

    ASSERT_NE(gst_element_set_state(pipeline.get(), GST_STATE_PLAYING),
              GST_STATE_CHANGE_FAILURE);
    GstBus* bus = gst_element_get_bus(pipeline.get());
    GstMessage* message = gst_bus_timed_pop_filtered(
        bus, 15 * GST_SECOND,
        static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    gst_object_unref(bus);
    ASSERT_NE(message, nullptr) << "slow-writer MP4 pipeline did not finish";
    if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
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
    const auto queue_snapshot = sr::fedora::pipeline_queue_snapshot(writer_queue, true);
    const auto raw_queue_snapshot = sr::fedora::pipeline_queue_snapshot(raw_queue, true);
    const auto encoded_input_count = encoded_input_buffers.load(std::memory_order_relaxed);
    const auto encoded_output_count = encoded_output_buffers.load(std::memory_order_relaxed);
    gst_element_set_state(pipeline.get(), GST_STATE_NULL);
    pipeline.reset();

    ASSERT_TRUE(queue_snapshot.overrun_events.has_value());
    ASSERT_TRUE(raw_queue_snapshot.overrun_events.has_value());
    EXPECT_GT(*queue_snapshot.overrun_events, 0U);
    EXPECT_GT(*raw_queue_snapshot.overrun_events, 0U);
    EXPECT_EQ(queue_snapshot.limits.max_buffers, 3U);
    EXPECT_EQ(queue_snapshot.limits.max_bytes, 0U);
    EXPECT_EQ(queue_snapshot.limits.max_time_ns, 0U);
    EXPECT_EQ(raw_queue_snapshot.limits.max_buffers, 3U);
    EXPECT_EQ(raw_queue_snapshot.limits.max_bytes, 0U);
    EXPECT_EQ(raw_queue_snapshot.limits.max_time_ns, 0U);
    EXPECT_LE(queue_snapshot.current_buffers, queue_snapshot.limits.max_buffers);
    EXPECT_LE(raw_queue_snapshot.current_buffers, raw_queue_snapshot.limits.max_buffers);
    EXPECT_GT(encoded_input_count, 0U);
    EXPECT_LT(encoded_input_count, 60U)
        << "raw-frame queue should shed stale frames while the writer is slow";
    EXPECT_EQ(encoded_output_count, encoded_input_count)
        << "the blocking encoded queue must not discard H.264 access units";

    const auto decode_description = std::format(
        "filesrc location=\"{}\" ! qtdemux name=demux "
        "demux.video_0 ! h264parse ! openh264dec ! "
        "fakesink name=decoded sync=false signal-handoffs=true", output_path);
    parsed = gst_parse_launch(decode_description.c_str(), &error);
    if (error) {
        const std::string detail{error->message};
        g_clear_error(&error);
        if (parsed) gst_object_unref(parsed);
        g_remove(output_path.c_str());
        FAIL() << detail;
    }
    ASSERT_NE(parsed, nullptr);
    std::unique_ptr<GstElement, GstObjectUnref> decoder(parsed);
    GstElement* decoded_sink = gst_bin_get_by_name(GST_BIN(decoder.get()), "decoded");
    ASSERT_NE(decoded_sink, nullptr);
    std::unique_ptr<GstElement, GstObjectUnref> decoded_sink_ref(decoded_sink);
    std::atomic_uint64_t decoded_frames{};
    g_signal_connect(decoded_sink, "handoff", G_CALLBACK(count_buffer_handoff),
                     &decoded_frames);
    ASSERT_NE(gst_element_set_state(decoder.get(), GST_STATE_PLAYING),
              GST_STATE_CHANGE_FAILURE);
    bus = gst_element_get_bus(decoder.get());
    message = gst_bus_timed_pop_filtered(
        bus, 10 * GST_SECOND,
        static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    gst_object_unref(bus);
    ASSERT_NE(message, nullptr) << "slow-writer MP4 output did not decode";
    const bool decode_succeeded = GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS;
    gst_message_unref(message);
    gst_element_set_state(decoder.get(), GST_STATE_NULL);
    EXPECT_TRUE(decode_succeeded);
    EXPECT_EQ(decoded_frames.load(std::memory_order_relaxed), encoded_output_count);
    EXPECT_LT(decoded_frames.load(std::memory_order_relaxed), 60U)
        << "the raw-frame queue should drop stale input under the forced writer delay";
    g_remove(output_path.c_str());
}
