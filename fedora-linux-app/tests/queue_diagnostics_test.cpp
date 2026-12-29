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
