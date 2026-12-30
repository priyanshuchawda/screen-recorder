#include "audio_pipeline_builder.h"
#include "audio_continuity.h"

#include <gtest/gtest.h>
#include <gst/gst.h>

#include <limits>
#include <utility>

TEST(AudioPipelineBuilder, GStreamerParsesBothVoiceSourceCombinations) {
    gst_init(nullptr, nullptr);
    for (const auto [system_audio, microphone] : {std::pair{true, false}, std::pair{false, true}, std::pair{true, true}}) {
        const auto graph = sr::fedora::build_voice_archive_audio_graph(system_audio, microphone);
        const auto description = "matroskamux name=mux ! filesink location=/tmp/voice-parse-only.mka " + graph;
        GError* error = nullptr;
        GstElement* pipeline = gst_parse_launch(description.c_str(), &error);
        EXPECT_NE(pipeline, nullptr) << (error ? error->message : "no parser detail");
        EXPECT_EQ(error, nullptr);
        if (pipeline) {
            gst_element_set_state(pipeline, GST_STATE_NULL);
            gst_object_unref(pipeline);
        }
        g_clear_error(&error);
    }
}

TEST(AudioPipelineBuilder, RejectsAnEmptyVoiceArchive) {
    EXPECT_TRUE(sr::fedora::build_voice_archive_audio_graph(false, false).empty());
}

TEST(AudioPipelineBuilder, ProtectedVoiceGraphUsesBoundedNonLeakyInputQueues) {
    const auto graph = sr::fedora::build_voice_archive_audio_graph(true, true, true, true);
    EXPECT_NE(graph.find("system_audio_input_queue max-size-buffers=12 max-size-time=2000000000 "),
              std::string::npos);
    EXPECT_NE(graph.find("microphone_input_queue max-size-buffers=12 max-size-time=2000000000 "),
              std::string::npos);
    EXPECT_EQ(graph.find("system_audio_input_queue max-size-buffers=12 max-size-time=2000000000 leaky"),
              std::string::npos);
    EXPECT_EQ(graph.find("microphone_input_queue max-size-buffers=12 max-size-time=2000000000 leaky"),
              std::string::npos);
}

TEST(AudioPipelineBuilder, BuildsOpusVoiceArchiveWithoutVideoOrPortalElements) {
    const auto graph = sr::fedora::build_voice_archive_audio_graph(false, true);
    EXPECT_NE(graph.find("rate=48000,channels=1"), std::string::npos);
    EXPECT_NE(graph.find("opusenc name=voice_encoder bitrate=64000 audio-type=voice"), std::string::npos);
    EXPECT_NE(graph.find("microphone_input_queue"), std::string::npos);
    EXPECT_NE(graph.find("original_microphone_queue"), std::string::npos);
    EXPECT_NE(graph.find("mux.audio_1"), std::string::npos);
    EXPECT_NE(graph.find("opusenc name=original_microphone_encoder bitrate=64000"), std::string::npos);
    EXPECT_NE(graph.find("format=S16LE,rate=48000,layout=interleaved"), std::string::npos);
    EXPECT_NE(graph.find("webrtcdsp name=microphone_dsp echo-cancel=false"), std::string::npos);
    EXPECT_NE(graph.find("noise-suppression-level=low gain-control=true"), std::string::npos);
    EXPECT_NE(graph.find("limiter=true target-level-dbfs=6"), std::string::npos);
    EXPECT_EQ(graph.find("pipewiresrc"), std::string::npos);
    EXPECT_EQ(graph.find("vah264"), std::string::npos);
}

TEST(AudioPipelineBuilder, BuildsSeparateSegmentedMicrophoneBackupPipeline) {
    gst_init(nullptr, nullptr);
    const auto graph = sr::fedora::build_voice_archive_audio_graph(false, true, true);
    const auto description =
        "splitmuxsink name=mux location=/tmp/microphone-backup-parse-test.mka "
        "max-size-time=900000000000 async-finalize=true muxer-factory=matroskamux " + graph;
    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(description.c_str(), &error);
    ASSERT_NE(pipeline, nullptr) << (error ? error->message : "no parser detail");
    ASSERT_EQ(error, nullptr) << (error ? error->message : "");
    EXPECT_NE(graph.find("pulsesrc do-timestamp=true"), std::string::npos);
    EXPECT_NE(graph.find("opusenc name=voice_encoder bitrate=64000"), std::string::npos);
    EXPECT_NE(graph.find("opusenc name=original_microphone_encoder bitrate=64000"), std::string::npos);
    EXPECT_NE(graph.find("mux.audio_0"), std::string::npos);
    EXPECT_NE(graph.find("mux.audio_1"), std::string::npos);
    EXPECT_EQ(graph.find("pipewiresrc"), std::string::npos);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
    g_clear_error(&error);
}

TEST(AudioPipelineBuilder, IncludesOnlyRequestedSources) {
    const auto system = sr::fedora::build_voice_archive_audio_graph(true, false);
    EXPECT_NE(system.find("rate=48000,channels=2"), std::string::npos);
    EXPECT_NE(system.find("@DEFAULT_MONITOR@"), std::string::npos);
    EXPECT_EQ(system.find("microphone_input_queue"), std::string::npos);

    const auto mixed = sr::fedora::build_voice_archive_audio_graph(true, true);
    EXPECT_NE(mixed.find("rate=48000,channels=2"), std::string::npos);
    EXPECT_NE(mixed.find("@DEFAULT_MONITOR@"), std::string::npos);
    EXPECT_NE(mixed.find("microphone_input_queue"), std::string::npos);
    EXPECT_NE(mixed.find("webrtcdsp name=microphone_dsp echo-cancel=false"), std::string::npos);
    EXPECT_NE(mixed.find("mux.audio_1"), std::string::npos);
    EXPECT_EQ(system.find("microphone_dsp"), std::string::npos);
}

TEST(AudioPipelineBuilder, CanDisableOriginalMicrophoneTrack) {
    const auto graph = sr::fedora::build_voice_archive_audio_graph(false, true, false);
    EXPECT_NE(graph.find("microphone_input_queue"), std::string::npos);
    EXPECT_EQ(graph.find("original_microphone_queue"), std::string::npos);
    EXPECT_EQ(graph.find("mux.audio_1"), std::string::npos);
}

TEST(AudioContinuityTracker, CountsTimestampGapsAndDiscontinuitiesSeparately) {
    sr::fedora::AudioContinuityTracker tracker;
    tracker.observe(0, 10'000'000, false);
    tracker.observe(10'000'000, 10'000'000, false);
    tracker.observe(25'000'000, 10'000'000, true);
    const auto snapshot = tracker.snapshot();
    EXPECT_EQ(snapshot.buffers_seen, 3U);
    EXPECT_EQ(snapshot.timestamped_buffers, 3U);
    EXPECT_EQ(snapshot.discontinuity_markers, 1U);
    EXPECT_EQ(snapshot.timestamp_gaps, 1U);
    EXPECT_EQ(snapshot.missing_duration_ns, 5'000'000U);
    EXPECT_EQ(snapshot.timestamp_overlaps, 0U);
}

TEST(AudioContinuityTracker, IgnoresUnknownTimestampsAndReportsOverlaps) {
    sr::fedora::AudioContinuityTracker tracker;
    tracker.observe(0, 10'000'000, false);
    tracker.observe((std::numeric_limits<std::uint64_t>::max)(), 10'000'000, false);
    tracker.observe(30'000'000, 10'000'000, false);
    tracker.observe(35'000'000, 10'000'000, false);
    const auto snapshot = tracker.snapshot();
    EXPECT_EQ(snapshot.buffers_seen, 4U);
    EXPECT_EQ(snapshot.timestamped_buffers, 3U);
    EXPECT_EQ(snapshot.timestamp_gaps, 0U);
    EXPECT_EQ(snapshot.timestamp_overlaps, 1U);
}

TEST(AudioContinuityTracker, CountsObservedPcmSamplesAndToleratesTimestampRounding) {
    sr::fedora::AudioContinuityTracker tracker;
    tracker.observe(0, 10'000'000, false, 480, 48'000);
    tracker.observe(10'020'833, 10'000'000, false, 480, 48'000);
    tracker.observe(20'500'000, 10'000'000, false, 480, 48'000);
    const auto snapshot = tracker.snapshot();
    EXPECT_EQ(snapshot.pcm_buffers_seen, 3U);
    EXPECT_EQ(snapshot.pcm_buffers_without_sample_info, 0U);
    EXPECT_EQ(snapshot.pcm_samples_observed, 1'440U);
    EXPECT_EQ(snapshot.pcm_sample_rate, 48'000U);
    EXPECT_EQ(snapshot.timestamp_gaps, 1U);
    EXPECT_EQ(snapshot.estimated_missing_pcm_samples, 23U);
}
