#include "queue_diagnostics.h"

#include <gtest/gtest.h>

TEST(QueueDiagnostics, FormatsAllThreeConfiguredLimits) {
    const sr::fedora::QueueLimits limits{
        "raw_video_queue", 3, 10'485'760, 2'000'000'000};

    EXPECT_EQ(sr::fedora::format_queue_limits(limits),
              "queue=raw_video_queue max_buffers=3 max_bytes=10485760 "
              "max_time_ns=2000000000");
}

TEST(QueueDiagnostics, PreservesZeroAsAnExplicitlyDisabledLimit) {
    const sr::fedora::QueueLimits limits{"unbounded_bytes_queue", 2, 0, 0};

    EXPECT_EQ(sr::fedora::format_queue_limits(limits),
              "queue=unbounded_bytes_queue max_buffers=2 max_bytes=0 "
              "max_time_ns=0");
}

TEST(QueueDiagnostics, FormatsFinalLevelsAndTracedOverruns) {
    const sr::fedora::QueueSnapshot snapshot{
        {"camera_record_gpu_queue", 1, 0, 0}, 1, 1'382'400, 33'333'333, 7};

    EXPECT_EQ(sr::fedora::format_queue_snapshot(snapshot),
              "queue=camera_record_gpu_queue max_buffers=1 max_bytes=0 max_time_ns=0 "
              "current_buffers=1 current_bytes=1382400 current_time_ns=33333333 "
              "overrun_events=7");
}

TEST(QueueDiagnostics, MarksOverrunCountsUnavailableWhenTracingIsDisabled) {
    const sr::fedora::QueueSnapshot snapshot{
        {"raw_video_queue", 3, 10'485'760, 2'000'000'000}, 0, 0, 0, std::nullopt};

    EXPECT_EQ(sr::fedora::format_queue_snapshot(snapshot),
              "queue=raw_video_queue max_buffers=3 max_bytes=10485760 "
              "max_time_ns=2000000000 current_buffers=0 current_bytes=0 "
              "current_time_ns=0 overrun_events=not-traced");
}
