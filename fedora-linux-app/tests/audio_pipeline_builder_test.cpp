#include "audio_pipeline_builder.h"

#include <gtest/gtest.h>
#include <gst/gst.h>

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

TEST(AudioPipelineBuilder, BuildsOpusVoiceArchiveWithoutVideoOrPortalElements) {
    const auto graph = sr::fedora::build_voice_archive_audio_graph(false, true);
    EXPECT_NE(graph.find("rate=48000,channels=1"), std::string::npos);
    EXPECT_NE(graph.find("opusenc name=voice_encoder bitrate=64000 audio-type=voice"), std::string::npos);
    EXPECT_NE(graph.find("microphone_input_queue"), std::string::npos);
    EXPECT_NE(graph.find("format=S16LE,rate=48000,layout=interleaved"), std::string::npos);
    EXPECT_NE(graph.find("webrtcdsp name=microphone_dsp echo-cancel=false"), std::string::npos);
    EXPECT_NE(graph.find("noise-suppression-level=low gain-control=true"), std::string::npos);
    EXPECT_NE(graph.find("limiter=true target-level-dbfs=6"), std::string::npos);
    EXPECT_EQ(graph.find("pipewiresrc"), std::string::npos);
    EXPECT_EQ(graph.find("vah264"), std::string::npos);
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
    EXPECT_EQ(system.find("microphone_dsp"), std::string::npos);
}
