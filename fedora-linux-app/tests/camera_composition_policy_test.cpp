#include "camera_composition_policy.h"

#include <gtest/gtest.h>

TEST(CameraCompositionPolicy, RequiresExplicitRequestCameraAndVaEncoder) {
    using sr::fedora::EncoderKind;
    EXPECT_FALSE(sr::fedora::should_use_experimental_va_camera_compositor(
        false, true, EncoderKind::VaLowPower));
    EXPECT_FALSE(sr::fedora::should_use_experimental_va_camera_compositor(
        true, false, EncoderKind::VaLowPower));
    EXPECT_TRUE(sr::fedora::should_use_experimental_va_camera_compositor(
        true, true, EncoderKind::VaLowPower));
    EXPECT_TRUE(sr::fedora::should_use_experimental_va_camera_compositor(
        true, true, EncoderKind::VaApi));
}

TEST(CameraCompositionPolicy, ExcludesQuickSyncAndSoftwareEncoders) {
    using sr::fedora::EncoderKind;
    EXPECT_FALSE(sr::fedora::should_use_experimental_va_camera_compositor(
        true, true, EncoderKind::QuickSync));
    EXPECT_FALSE(sr::fedora::should_use_experimental_va_camera_compositor(
        true, true, EncoderKind::OpenH264));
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
