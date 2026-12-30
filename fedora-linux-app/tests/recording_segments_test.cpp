#include "recording_segments.h"
#include "recording_commit_worker.h"
#include "stream_output_policy.h"

#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <gtest/gtest.h>

#include <format>
#include <fstream>
#include <chrono>
#include <thread>
#include <atomic>
#include <unistd.h>

namespace {

class RecordingSegmentsTest : public ::testing::Test {
protected:
    std::filesystem::path root = std::filesystem::temp_directory_path() /
        ("fedora-screen-recorder-segments-test-" + std::to_string(getpid()) + "-" +
         std::to_string(test_sequence.fetch_add(1, std::memory_order_relaxed)));

    static inline std::atomic_uint64_t test_sequence{};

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
                GstAppSinkCallbacks callbacks{};
                callbacks.new_sample = drain_app_sink;
                gst_app_sink_set_callbacks(GST_APP_SINK(sink), &callbacks,
                                           nullptr, nullptr);
                gst_object_unref(sink);
            }
        }
    }
};

std::vector<sr::fedora::RecordingCommitResult> wait_for_commit_results(
    sr::fedora::RecordingCommitWorker& worker, std::size_t wanted) {
    std::vector<sr::fedora::RecordingCommitResult> collected;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (collected.size() < wanted && std::chrono::steady_clock::now() < deadline) {
        auto results = worker.take_results();
        for (auto& result : results) collected.push_back(std::move(result));
        if (collected.size() < wanted) std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return collected;
}

TEST_F(RecordingSegmentsTest, CommitWorkerFinalizesClosedFragmentAndManifestOffCaller) {
    const auto location = pattern();
    const auto first = concrete_segment(location, "00000");
    std::ofstream(first) << "closed complete fragment";

    sr::fedora::RecordingCommitWorker worker;
    ASSERT_TRUE(worker.enqueue_fragment(42, location, first));
    const auto results = wait_for_commit_results(worker, 1);
    ASSERT_EQ(results.size(), 1U);
    EXPECT_EQ(results.front().kind, sr::fedora::RecordingCommitResult::Kind::Fragment);
    EXPECT_EQ(results.front().session_id, 42U);
    ASSERT_TRUE(results.front().success) << results.front().error;
    EXPECT_FALSE(std::filesystem::exists(first));
    EXPECT_TRUE(std::filesystem::exists(root / "capture-00000.mp4"));
    std::ifstream manifest(sr::fedora::recording_manifest_path(location));
    const std::string contents{std::istreambuf_iterator<char>{manifest},
                               std::istreambuf_iterator<char>{}};
    EXPECT_NE(contents.find("state=recording"), std::string::npos);
}

TEST_F(RecordingSegmentsTest, CommitWorkerOrdersFragmentBeforeSessionFinalization) {
    const auto location = pattern();
    const auto first = concrete_segment(location, "00000");
    const auto second = concrete_segment(location, "00001");
    std::ofstream(first) << "closed fragment";
    std::ofstream(second) << "last partial fragment";
    std::ofstream(sr::fedora::recording_diagnostics_path(location)) << "diagnostics";

    sr::fedora::RecordingCommitWorker worker;
    ASSERT_TRUE(worker.enqueue_fragment(7, location, first));
    ASSERT_TRUE(worker.enqueue_session_finish(7, location, true));
    const auto results = wait_for_commit_results(worker, 2);
    ASSERT_EQ(results.size(), 2U);
    EXPECT_TRUE(results[0].success) << results[0].error;
    ASSERT_TRUE(results[1].success) << results[1].error;
    EXPECT_TRUE(std::filesystem::exists(root / "capture-00000.mp4"));
    EXPECT_TRUE(std::filesystem::exists(root / "capture-00001.mp4"));
    EXPECT_TRUE(std::filesystem::exists(sr::fedora::recording_diagnostics_path(
        sr::fedora::finalized_location_pattern(location))));
    std::ifstream manifest(sr::fedora::recording_manifest_path(location));
    const std::string contents{std::istreambuf_iterator<char>{manifest},
                               std::istreambuf_iterator<char>{}};
    EXPECT_NE(contents.find("state=completed"), std::string::npos);
}

TEST_F(RecordingSegmentsTest, BuildsNamesAndDiagnosticsWithoutLeakingIndexPattern) {
    const auto location = pattern();
    EXPECT_EQ(location.filename(), "capture-%05d.partial.mp4");
    EXPECT_EQ(sr::fedora::recording_display_name(location), "capture.mp4");
    EXPECT_EQ(sr::fedora::recording_partial_display_name(location), "capture.partial.mp4");
    EXPECT_EQ(sr::fedora::recording_diagnostics_path(location), root / "capture.partial.mp4.diagnostics.txt");
    EXPECT_EQ(sr::fedora::recording_manifest_path(location), root / "capture.session.manifest");
    EXPECT_EQ(sr::fedora::finalized_location_pattern(location), root / "capture-%05d.mp4");
    EXPECT_EQ(sr::fedora::finalized_segment_path(concrete_segment(location, "00000")), root / "capture-00000.mp4");
    EXPECT_TRUE(sr::fedora::is_recording_segment_path(location,
        root / "capture-12345.partial.mp4"));
    EXPECT_FALSE(sr::fedora::is_recording_segment_path(location,
        root / "elsewhere" / "capture-12345.partial.mp4"));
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

TEST_F(RecordingSegmentsTest, CommitsClosedFragmentIndividuallyAndAtomicallyUpdatesManifest) {
    const auto location = pattern();
    const auto first = concrete_segment(location, "00000");
    const auto second = concrete_segment(location, "00001");
    std::ofstream(first) << "first complete fragment";
    std::ofstream(second) << "active fragment";
    std::string detail;
    ASSERT_TRUE(sr::fedora::finalize_recording_segment(first, &detail)) << detail;
    EXPECT_FALSE(std::filesystem::exists(first));
    EXPECT_TRUE(std::filesystem::exists(root / "capture-00000.mp4"));
    EXPECT_TRUE(std::filesystem::exists(second));

    const auto final_pattern = sr::fedora::finalized_location_pattern(location);
    std::error_code error;
    const auto committed = sr::fedora::find_recording_segments(final_pattern, error);
    ASSERT_FALSE(error);
    ASSERT_EQ(committed.size(), 1U);
    ASSERT_TRUE(sr::fedora::write_recording_session_manifest(location, "recording", committed, &detail))
        << detail;
    std::ifstream manifest(sr::fedora::recording_manifest_path(location));
    const std::string contents{std::istreambuf_iterator<char>{manifest},
                               std::istreambuf_iterator<char>{}};
    EXPECT_NE(contents.find("state=recording"), std::string::npos);
    EXPECT_NE(contents.find("segment=capture-00000.mp4"), std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(sr::fedora::recording_manifest_path(location).string() + ".tmp"));
}

TEST_F(RecordingSegmentsTest, SegmentDiscoveryRejectsSymlinkAndEmptyFiles) {
    const auto location = pattern();
    const auto link = concrete_segment(location, "00000");
    const auto empty_path = concrete_segment(location, "00001");
    const auto target = root / "outside.mp4";
    std::ofstream(target) << "target";
    std::filesystem::create_symlink(target, link);
    { std::ofstream empty_file{empty_path}; }
    std::string detail;
    EXPECT_FALSE(sr::fedora::finalize_recording_segment(link, &detail));
    EXPECT_FALSE(sr::fedora::finalize_recording_segment(empty_path, &detail));
    std::error_code error;
    const auto found = sr::fedora::find_recording_segments(location, error);
    ASSERT_EQ(found.size(), 1U);
    EXPECT_EQ(found.front(), empty_path);
    EXPECT_FALSE(error);
    EXPECT_TRUE(std::filesystem::exists(target));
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
    std::size_t closed_fragments = 0;
    bool saw_eos = false;
    while (!saw_eos) {
        GstMessage* message = gst_bus_timed_pop_filtered(
            bus, 5 * GST_SECOND,
            static_cast<GstMessageType>(GST_MESSAGE_ELEMENT | GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
        ASSERT_NE(message, nullptr) << "splitmuxsink did not finish the synthetic recording";
        if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ELEMENT) {
            const auto* structure = gst_message_get_structure(message);
            if (structure && gst_structure_has_name(structure, "splitmuxsink-fragment-closed")) {
                const gchar* closed_location = gst_structure_get_string(structure, "location");
                EXPECT_NE(closed_location, nullptr);
                if (closed_location)
                    EXPECT_TRUE(sr::fedora::is_recording_segment_path(
                        location, std::filesystem::path{closed_location}));
                ++closed_fragments;
            }
        } else if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
            GError* pipeline_error = nullptr;
            gchar* debug = nullptr;
            gst_message_parse_error(message, &pipeline_error, &debug);
            ADD_FAILURE() << (pipeline_error ? pipeline_error->message : "GStreamer error");
            g_clear_error(&pipeline_error);
            g_free(debug);
            gst_message_unref(message);
            break;
        } else if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS) {
            saw_eos = true;
        }
        gst_message_unref(message);
    }
    EXPECT_TRUE(saw_eos);
    EXPECT_GE(closed_fragments, 2U);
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
