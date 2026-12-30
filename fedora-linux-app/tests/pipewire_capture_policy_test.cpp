#include "pipewire_capture_policy.h"

#include <gst/gst.h>
#include <gtest/gtest.h>

#include <string>

TEST(PipeWireCapturePolicy, EnablesModifierAwareCaptureByDefaultAndCanBeDisabled) {
    EXPECT_TRUE(sr::fedora::pipewire_dmabuf_enabled_by_default(""));
    EXPECT_TRUE(sr::fedora::pipewire_dmabuf_enabled_by_default("0"));
    EXPECT_FALSE(sr::fedora::pipewire_dmabuf_enabled_by_default("1"));
}

TEST(PipeWireCapturePolicy, AddsDmaBufCapsOnlyWhenExplicitlyRequested) {
    EXPECT_TRUE(sr::fedora::pipewire_dmabuf_caps_fragment(false).empty());
    EXPECT_EQ(sr::fedora::pipewire_dmabuf_caps_fragment(true),
              "capsfilter name=pipewire_dmabuf_caps caps=\"video/x-raw(memory:DMABuf),format=DMA_DRM,drm-format=AR24:0x0100000000000002\" ! ");
}

TEST(PipeWireCapturePolicy, GStreamerParsesTheModifierAwareCapsFilter) {
    gst_init(nullptr, nullptr);
    const auto description = std::string{"fakesrc ! "} +
        std::string{sr::fedora::pipewire_dmabuf_caps_fragment(true)} + "fakesink";
    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(description.c_str(), &error);
    if (error) {
        const std::string detail{error->message};
        g_clear_error(&error);
        if (pipeline) gst_object_unref(pipeline);
        FAIL() << detail;
    }
    ASSERT_NE(pipeline, nullptr);
    gst_object_unref(pipeline);
}

TEST(PipeWireCapturePolicy, RetriesBaselineCapsForPreEncodeCaptureOrVppErrors) {
    EXPECT_TRUE(sr::fedora::should_retry_without_pipewire_dmabuf(true, 0, "screen_capture_source"));
    EXPECT_TRUE(sr::fedora::should_retry_without_pipewire_dmabuf(true, 0, "pipewire_dmabuf_caps"));
    EXPECT_TRUE(sr::fedora::should_retry_without_pipewire_dmabuf(true, 0, "video_vpp"));
    EXPECT_TRUE(sr::fedora::should_retry_without_pipewire_dmabuf(true, 0, "screen_vpp"));
    EXPECT_FALSE(sr::fedora::should_retry_without_pipewire_dmabuf(false, 0, "video_vpp"));
    EXPECT_FALSE(sr::fedora::should_retry_without_pipewire_dmabuf(true, 1, "video_vpp"));
    EXPECT_FALSE(sr::fedora::should_retry_without_pipewire_dmabuf(true, 0, "video_encoder"));
    EXPECT_FALSE(sr::fedora::should_retry_without_pipewire_dmabuf(true, 0, "filesink0"));
}

TEST(PipeWireCapturePolicy, ReportsProbeStateWithoutClaimingNegotiation) {
    EXPECT_EQ(sr::fedora::pipewire_dmabuf_probe_status(true, false, true), "attempted");
    EXPECT_EQ(sr::fedora::pipewire_dmabuf_probe_status(false, true, false), "baseline-retry");
    EXPECT_EQ(sr::fedora::pipewire_dmabuf_probe_status(false, false, true), "not-applicable");
    EXPECT_EQ(sr::fedora::pipewire_dmabuf_probe_status(false, false, false), "off");
}
