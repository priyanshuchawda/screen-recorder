#include "recording_segments.h"
#include "stream_output_policy.h"

#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <gtest/gtest.h>

#include <format>
#include <fstream>

namespace {

class RecordingSegmentsTest : public ::testing::Test {
protected:
    std::filesystem::path root = std::filesystem::temp_directory_path() /
        "fedora-screen-recorder-segments-test";

    static void SetUpTestSuite() { gst_init(nullptr, nullptr); }
    void SetUp() override { std::filesystem::remove_all(root); std::filesystem::create_directories(root); }
    void TearDown() override { std::filesystem::remove_all(root); }

    std::filesystem::path pattern(std::string_view suffix = ".partial.mp4") const {
        return sr::fedora::segmented_location_pattern(root / ("capture" + std::string{suffix}));
    }

    static std::filesystem::path concrete_segment(std::filesystem::path value, std::string index) {
        const auto marker = value.string().find("%05d");
        auto text = value.string();
        text.replace(marker, 4, index);
        return text;
    }

    static GstFlowReturn drain_app_sink(GstAppSink* sink, gpointer) {
        if (GstSample* sample = gst_app_sink_pull_sample(sink)) gst_sample_unref(sample);
        return GST_FLOW_OK;
    }

    static void attach_cloud_sinks(GstElement* pipeline) {
        for (const char* sink_name : {"rtmp_video_sink", "rtmp_audio_sink"}) {
            if (GstElement* sink = gst_bin_get_by_name(GST_BIN(pipeline), sink_name)) {
                g_signal_connect(sink, "new-sample", G_CALLBACK(drain_app_sink), nullptr);
                gst_object_unref(sink);
            }
        }
    }
};

TEST_F(RecordingSegmentsTest, BuildsNamesAndDiagnosticsWithoutLeakingIndexPattern) {
    const auto location = pattern();
    EXPECT_EQ(location.filename(), "capture-%05d.partial.mp4");
    EXPECT_EQ(sr::fedora::recording_display_name(location), "capture.mp4");
    EXPECT_EQ(sr::fedora::recording_partial_display_name(location), "capture.partial.mp4");
    EXPECT_EQ(sr::fedora::recording_diagnostics_path(location), root / "capture.partial.mp4.diagnostics.txt");
    EXPECT_EQ(sr::fedora::finalized_segment_path(concrete_segment(location, "00000")), root / "capture-00000.mp4");
}

TEST_F(RecordingSegmentsTest, FindsAndFinalizesOnlyMatchingPartialSegments) {
    const auto location = pattern();
    const auto first = concrete_segment(location, "00000");
    const auto second = concrete_segment(location, "00001");
    std::ofstream(first) << "first";
    std::ofstream(second) << "second";
    std::ofstream(root / "other-00002.partial.mp4") << "other";
    std::error_code error;
    const auto found = sr::fedora::find_recording_segments(location, error);
    ASSERT_FALSE(error);
    ASSERT_EQ(found.size(), 2U);
    EXPECT_EQ(found[0], first);
    EXPECT_EQ(found[1], second);

    std::string detail;
    ASSERT_TRUE(sr::fedora::finalize_recording_segments(location, &detail)) << detail;
    EXPECT_FALSE(std::filesystem::exists(first));
    EXPECT_FALSE(std::filesystem::exists(second));
    EXPECT_TRUE(std::filesystem::exists(root / "capture-00000.mp4"));
    EXPECT_TRUE(std::filesystem::exists(root / "capture-00001.mp4"));
    EXPECT_TRUE(std::filesystem::exists(root / "other-00002.partial.mp4"));
}

TEST_F(RecordingSegmentsTest, RefusesToOverwriteFinalSegmentAndKeepsPartialInputs) {
    const auto location = pattern();
    const auto first = concrete_segment(location, "00000");
    const auto second = concrete_segment(location, "00001");
    std::ofstream(first) << "first";
    std::ofstream(second) << "second";
    std::ofstream(root / "capture-00001.mp4") << "existing";
    EXPECT_FALSE(sr::fedora::finalize_recording_segments(location));
    EXPECT_TRUE(std::filesystem::exists(first));
    EXPECT_TRUE(std::filesystem::exists(second));
}

TEST_F(RecordingSegmentsTest, SplitMuxSinkCreatesIndependentlyFinalizedMp4Segments) {
    const auto has_factory = [](const char* name) {
        GstElementFactory* factory = gst_element_factory_find(name);
        if (!factory) return false;
        gst_object_unref(factory);
        return true;
    };
    if (!has_factory("x264enc") || !has_factory("splitmuxsink")) {
        GTEST_SKIP() << "x264enc or splitmuxsink is unavailable";
    }
    const auto location = pattern();
    const auto description = std::format(
        "splitmuxsink name=mux location=\"{}\" max-size-time=1000000000 "
        "send-keyframe-requests=true async-finalize=true muxer-factory=mp4mux "
        "muxer-properties=properties,faststart=true "
        "videotestsrc num-buffers=45 ! video/x-raw,format=I420,width=320,height=240,framerate=30/1 "
        "! x264enc key-int-max=10 ! h264parse {}",
        location.string(), sr::fedora::video_output_fragment(true, "mux.video"));
    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(description.c_str(), &error);
    ASSERT_NE(pipeline, nullptr) << (error ? error->message : "pipeline parse failed");
    ASSERT_EQ(error, nullptr) << error->message;
    attach_cloud_sinks(pipeline);
    ASSERT_NE(gst_element_set_state(pipeline, GST_STATE_PLAYING), GST_STATE_CHANGE_FAILURE);
    GstBus* bus = gst_element_get_bus(pipeline);
    GstMessage* message = gst_bus_timed_pop_filtered(
        bus, 5 * GST_SECOND, static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    ASSERT_NE(message, nullptr) << "splitmuxsink did not finish the synthetic recording";
    EXPECT_EQ(GST_MESSAGE_TYPE(message), GST_MESSAGE_EOS);
    if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
        GError* pipeline_error = nullptr;
        gchar* debug = nullptr;
        gst_message_parse_error(message, &pipeline_error, &debug);
        ADD_FAILURE() << (pipeline_error ? pipeline_error->message : "GStreamer error");
        g_clear_error(&pipeline_error);
        g_free(debug);
    }
    gst_message_unref(message);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(bus);
    gst_object_unref(pipeline);

    std::error_code file_error;
    const auto segments = sr::fedora::find_recording_segments(location, file_error);
    ASSERT_FALSE(file_error);
    ASSERT_GE(segments.size(), 2U);
    for (const auto& segment : segments) EXPECT_GT(std::filesystem::file_size(segment), 0U);
}

TEST_F(RecordingSegmentsTest, SplitMuxSinkSegmentsVoiceArchiveAsMatroska) {
    const auto location = pattern(".partial.mka");
    const auto description = std::format(
        "splitmuxsink name=mux location=\"{}\" max-size-time=500000000 "
        "async-finalize=true muxer-factory=matroskamux "
        "audiotestsrc num-buffers=60 samplesperbuffer=1024 wave=silence "
        "! audio/x-raw,rate=48000,channels=2 ! avenc_aac bitrate=64000 ! aacparse {}",
        location.string(), sr::fedora::audio_output_fragment(true, "mux.audio_0"));
    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(description.c_str(), &error);
    ASSERT_NE(pipeline, nullptr) << (error ? error->message : "pipeline parse failed");
    ASSERT_EQ(error, nullptr) << error->message;
    attach_cloud_sinks(pipeline);
    ASSERT_NE(gst_element_set_state(pipeline, GST_STATE_PLAYING), GST_STATE_CHANGE_FAILURE);
    GstBus* bus = gst_element_get_bus(pipeline);
    GstMessage* message = gst_bus_timed_pop_filtered(
        bus, 5 * GST_SECOND, static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    ASSERT_NE(message, nullptr) << "splitmuxsink did not finish the synthetic voice archive";
    EXPECT_EQ(GST_MESSAGE_TYPE(message), GST_MESSAGE_EOS);
    gst_message_unref(message);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(bus);
    gst_object_unref(pipeline);

    std::error_code file_error;
    const auto segments = sr::fedora::find_recording_segments(location, file_error);
    ASSERT_FALSE(file_error);
    ASSERT_GE(segments.size(), 2U);
    for (const auto& segment : segments) EXPECT_GT(std::filesystem::file_size(segment), 0U);
}

}  // namespace
