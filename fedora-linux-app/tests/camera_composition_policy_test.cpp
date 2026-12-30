#include "camera_composition_policy.h"

#include <gtest/gtest.h>

TEST(CameraCompositionPolicy, EnablesGpuCompositionByDefaultAndCanBeDisabled) {
    EXPECT_TRUE(sr::fedora::va_camera_compositor_enabled_by_default(""));
    EXPECT_TRUE(sr::fedora::va_camera_compositor_enabled_by_default("0"));
    EXPECT_FALSE(sr::fedora::va_camera_compositor_enabled_by_default("1"));
}

TEST(CameraCompositionPolicy, RequiresCameraAndVaEncoder) {
    using sr::fedora::EncoderKind;
    EXPECT_FALSE(sr::fedora::should_use_va_camera_compositor(
        true, false, EncoderKind::VaLowPower));
    EXPECT_TRUE(sr::fedora::should_use_va_camera_compositor(
        true, true, EncoderKind::VaLowPower));
    EXPECT_TRUE(sr::fedora::should_use_va_camera_compositor(
        true, true, EncoderKind::VaApi));
    EXPECT_TRUE(sr::fedora::should_use_va_camera_compositor(
        true, true, EncoderKind::VaH265LowPower));
}

TEST(CameraCompositionPolicy, ExcludesQuickSyncAndSoftwareEncoders) {
    using sr::fedora::EncoderKind;
    EXPECT_FALSE(sr::fedora::should_use_va_camera_compositor(
        true, true, EncoderKind::QuickSync));
    EXPECT_FALSE(sr::fedora::should_use_va_camera_compositor(
        true, true, EncoderKind::OpenH264));
}

TEST(CameraCompositionPolicy, MirrorsCameraWhenRequestedOnSoftwarePreviewBranches) {
    EXPECT_EQ(sr::fedora::camera_software_flip_fragment(true),
              "! videoflip method=horizontal-flip ");
    EXPECT_TRUE(sr::fedora::camera_software_flip_fragment(false).empty());
}

TEST(CameraCompositionPolicy, RetriesSoftwareCompositionOnlyForPreEncodeVaFailures) {
    EXPECT_TRUE(sr::fedora::should_retry_software_camera_compositor(
        true, 0, "screen_vpp"));
    EXPECT_TRUE(sr::fedora::should_retry_software_camera_compositor(
        true, 0, "camera_compositor"));
    EXPECT_FALSE(sr::fedora::should_retry_software_camera_compositor(
        false, 0, "camera_compositor"));
    EXPECT_FALSE(sr::fedora::should_retry_software_camera_compositor(
        true, 1, "camera_compositor"));
    EXPECT_FALSE(sr::fedora::should_retry_software_camera_compositor(
        true, 0, "video_encoder"));
    EXPECT_FALSE(sr::fedora::should_retry_software_camera_compositor(
        true, 0, "v4l2src0"));
}
