#include "pipewire_capture_policy.h"

#include <gtest/gtest.h>

TEST(PipeWireCapturePolicy, AddsDmaBufCapsOnlyWhenExplicitlyRequested) {
    EXPECT_TRUE(sr::fedora::pipewire_dmabuf_caps_fragment(false).empty());
    EXPECT_EQ(sr::fedora::pipewire_dmabuf_caps_fragment(true),
              "capsfilter name=pipewire_dmabuf_caps caps=\"video/x-raw(memory:DMABuf),format=DMA_DRM\" ! ");
}

TEST(PipeWireCapturePolicy, RetriesBaselineCapsForPreEncodeCaptureOrVppErrors) {
    EXPECT_TRUE(sr::fedora::should_retry_without_pipewire_dmabuf(true, 0, "screen_capture_source"));
    EXPECT_TRUE(sr::fedora::should_retry_without_pipewire_dmabuf(true, 0, "pipewire_dmabuf_caps"));
    EXPECT_TRUE(sr::fedora::should_retry_without_pipewire_dmabuf(true, 0, "video_vpp"));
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
