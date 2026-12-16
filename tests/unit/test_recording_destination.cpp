#include "controller/recording_destination.h"

#include <gtest/gtest.h>

namespace sr {
namespace {

TEST(RecordingDestinationPolicy, LocalSelectionNeverStartsCloudEvenWithStaleUrl) {
    EXPECT_FALSE(should_start_cloud_output(RecordingDestination::Local, true));
}

TEST(RecordingDestinationPolicy, LocalSelectionWithoutUrlStaysLocal) {
    EXPECT_FALSE(should_start_cloud_output(RecordingDestination::Local, false));
}

TEST(RecordingDestinationPolicy, YouTubeRequiresExplicitSelectionAndConfiguration) {
    EXPECT_TRUE(should_start_cloud_output(RecordingDestination::YouTube, true));
    EXPECT_FALSE(should_start_cloud_output(RecordingDestination::YouTube, false));
}

TEST(RecordingDestinationPolicy, BothStartsIndependentLocalAndCloudOutputs) {
    EXPECT_TRUE(should_start_local_output(RecordingDestination::Both));
    EXPECT_TRUE(should_start_cloud_output(RecordingDestination::Both, true));
    EXPECT_FALSE(should_start_cloud_output(RecordingDestination::Both, false));
}

TEST(RecordingDestinationPolicy, YouTubeOnlyDoesNotStartLocalOutput) {
    EXPECT_FALSE(should_start_local_output(RecordingDestination::YouTube));
    EXPECT_TRUE(should_start_local_output(RecordingDestination::Local));
}

} // namespace
} // namespace sr
