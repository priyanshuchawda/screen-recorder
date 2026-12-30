#include "stream_output_policy.h"

#include <gst/gst.h>
#include <gtest/gtest.h>

namespace {

class StreamOutputPolicyTest : public ::testing::Test {
protected:
    static void SetUpTestSuite() { gst_init(nullptr, nullptr); }

    static bool parses_and_runs(const std::string& branch) {
        const auto description = "fakesrc num-buffers=8 " + branch + " fakesink name=mux sync=false";
        GError* error = nullptr;
        GstElement* pipeline = gst_parse_launch(description.c_str(), &error);
        if (!pipeline || error) {
            if (pipeline) gst_object_unref(pipeline);
            g_clear_error(&error);
            return false;
        }
        const auto state_result = gst_element_set_state(pipeline, GST_STATE_PLAYING);
        GstState current = GST_STATE_NULL;
        GstState pending = GST_STATE_VOID_PENDING;
        const auto wait_result = gst_element_get_state(pipeline, &current, &pending, 2 * GST_SECOND);
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(pipeline);
        return state_result != GST_STATE_CHANGE_FAILURE && wait_result != GST_STATE_CHANGE_FAILURE;
    }
};

TEST_F(StreamOutputPolicyTest, VideoLocalAndCloudBranchesParseAndRun) {
    EXPECT_TRUE(parses_and_runs(sr::fedora::video_output_fragment(false)));
    EXPECT_TRUE(parses_and_runs(sr::fedora::video_output_fragment(true)));
}

TEST_F(StreamOutputPolicyTest, AudioLocalAndCloudBranchesParseAndRun) {
    EXPECT_TRUE(parses_and_runs(sr::fedora::audio_output_fragment(false)));
    EXPECT_TRUE(parses_and_runs(sr::fedora::audio_output_fragment(true)));
}

TEST(StreamOutputPolicy, CloudAppsinksUseExplicitBoundedLeakyQueues) {
    const auto video = sr::fedora::video_output_fragment(true);
    const auto audio = sr::fedora::audio_output_fragment(true);
    for (const auto* fragment : {&video, &audio}) {
        EXPECT_NE(fragment->find("leaky-type=downstream"), std::string::npos);
        EXPECT_NE(fragment->find("max-bytes="), std::string::npos);
        EXPECT_NE(fragment->find("max-time="), std::string::npos);
        EXPECT_EQ(fragment->find("drop=true"), std::string::npos);
        EXPECT_EQ(fragment->find("emit-signals=true"), std::string::npos);
    }
    EXPECT_NE(video.find("max-size-time=0"), std::string::npos);
    EXPECT_NE(video.find("max-time=0"), std::string::npos);
    EXPECT_NE(audio.find("max-size-time=0"), std::string::npos);
    EXPECT_NE(audio.find("max-time=1000000000"), std::string::npos);
}

TEST(StreamOutputPolicy, StreamsHevcAndH264WhenCloudOutputIsRequested) {
    EXPECT_TRUE(sr::fedora::stream_output_enabled(true, true));
    EXPECT_TRUE(sr::fedora::stream_output_enabled(true, false));
    EXPECT_FALSE(sr::fedora::stream_output_enabled(false, false));
}

}  // namespace
