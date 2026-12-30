#include "telemetry.h"

#include <gtest/gtest.h>

TEST(Telemetry, ExcludesBestEffortCameraPreviewQosFromRecordingDrops) {
    EXPECT_FALSE(sr::fedora::should_count_recording_qos("camera_preview_sink"));
    EXPECT_FALSE(sr::fedora::should_count_recording_qos("recording_camera_preview_sink"));
    EXPECT_FALSE(sr::fedora::should_count_recording_qos("camera_preview_convert"));
    EXPECT_FALSE(sr::fedora::should_count_recording_qos("recording_camera_preview_convert"));
    EXPECT_TRUE(sr::fedora::should_count_recording_qos("video_encoder"));
    EXPECT_TRUE(sr::fedora::should_count_recording_qos("camera_compositor"));
}

TEST(Telemetry, FormatsAllCountersForTheUiAndDiagnostics) {
    const sr::fedora::TelemetrySnapshot snapshot{57, 42, 18, 3};
    EXPECT_EQ(sr::fedora::format_telemetry(snapshot), "Captured: 57  Encoded: 42  Audio: 18  QoS drops: 3");
}
