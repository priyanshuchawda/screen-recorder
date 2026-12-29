#include "disk_space_policy.h"

#include <gtest/gtest.h>

TEST(DiskSpacePolicy, StopsBelowTheRecordingReserve) {
    EXPECT_EQ(sr::fedora::disk_space_state(
                  true, sr::fedora::kMinimumRecordingFreeSpaceBytes - 1),
              sr::fedora::DiskSpaceState::low);
}

TEST(DiskSpacePolicy, KeepsRecordingAtTheReserveOrAbove) {
    EXPECT_EQ(sr::fedora::disk_space_state(
                  true, sr::fedora::kMinimumRecordingFreeSpaceBytes),
              sr::fedora::DiskSpaceState::sufficient);
    EXPECT_EQ(sr::fedora::disk_space_state(
                  true, sr::fedora::kMinimumRecordingFreeSpaceBytes + 1),
              sr::fedora::DiskSpaceState::sufficient);
}

TEST(DiskSpacePolicy, StopsWhenFreeSpaceCannotBeChecked) {
    EXPECT_EQ(sr::fedora::disk_space_state(false, 0),
              sr::fedora::DiskSpaceState::unavailable);
}
