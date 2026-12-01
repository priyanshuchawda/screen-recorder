#include <gtest/gtest.h>

#include "capture/wgc_dirty_region_policy.h"

namespace sr::test {

TEST(WgcDirtyRegionPolicy, DistinguishesUnsupportedUnavailableAndApiFailure) {
    EXPECT_EQ(classify_wgc_dirty_regions(true, false, false, false, false, 0),
              WgcDirtyRegionMetadataState::Unsupported);
    EXPECT_EQ(classify_wgc_dirty_regions(true, true, false, false, false, 0),
              WgcDirtyRegionMetadataState::ApiFailure);
}

TEST(WgcDirtyRegionPolicy, DistinguishesModeMismatchAndInvalidRectangles) {
    EXPECT_EQ(classify_wgc_dirty_regions(true, true, true, false, true, 0),
              WgcDirtyRegionMetadataState::ModeMismatch);
    EXPECT_EQ(classify_wgc_dirty_regions(true, true, true, true, false, 1),
              WgcDirtyRegionMetadataState::InvalidRegions);
}

TEST(WgcDirtyRegionPolicy, EmptyAndNonemptyMetadataAreDistinct) {
    EXPECT_EQ(classify_wgc_dirty_regions(true, true, true, true, true, 0),
              WgcDirtyRegionMetadataState::Empty);
    EXPECT_EQ(classify_wgc_dirty_regions(true, true, true, true, true, 2),
              WgcDirtyRegionMetadataState::NonEmpty);
}

TEST(WgcDirtyRegionPolicy, OnlySkipsKnownEmptyFramesAfterCompleteOpeningImage) {
    EXPECT_TRUE(should_skip_wgc_empty_dirty_region_frame(
        true, WgcDirtyRegionMetadataState::Empty, true, false, false, false, false));
    EXPECT_FALSE(should_skip_wgc_empty_dirty_region_frame(
        true, WgcDirtyRegionMetadataState::Empty, false, false, false, false, false));
}

TEST(WgcDirtyRegionPolicy, ResizeOrCaptureRecreationForcesAFullConversion) {
    EXPECT_FALSE(should_skip_wgc_empty_dirty_region_frame(
        true, WgcDirtyRegionMetadataState::Empty, true, true, false, false, false));
    EXPECT_FALSE(should_skip_wgc_empty_dirty_region_frame(
        true, WgcDirtyRegionMetadataState::NonEmpty, true, false, false, false, false));
}

TEST(WgcDirtyRegionPolicy, UnavailableAndInvalidMetadataAlwaysFallBackToConversion) {
    EXPECT_FALSE(should_skip_wgc_empty_dirty_region_frame(
        true, WgcDirtyRegionMetadataState::Unsupported, true, false, false, false, false));
    EXPECT_FALSE(should_skip_wgc_empty_dirty_region_frame(
        true, WgcDirtyRegionMetadataState::Unavailable, true, false, false, false, false));
    EXPECT_FALSE(should_skip_wgc_empty_dirty_region_frame(
        true, WgcDirtyRegionMetadataState::ApiFailure, true, false, false, false, false));
    EXPECT_FALSE(should_skip_wgc_empty_dirty_region_frame(
        true, WgcDirtyRegionMetadataState::InvalidRegions, true, false, false, false, false));
    EXPECT_FALSE(should_skip_wgc_empty_dirty_region_frame(
        true, WgcDirtyRegionMetadataState::ModeMismatch, true, false, false, false, false));
}

TEST(WgcDirtyRegionPolicy, AccumulatedCaptureChangesForceConversion) {
    EXPECT_FALSE(should_skip_wgc_empty_dirty_region_frame(
        true, WgcDirtyRegionMetadataState::Empty, true, false, true, false, false));
}

TEST(WgcDirtyRegionPolicy, CursorMovementForcesConversion) {
    EXPECT_FALSE(should_skip_wgc_empty_dirty_region_frame(
        true, WgcDirtyRegionMetadataState::Empty, true, false, false, true, false));
}

TEST(WgcDirtyRegionPolicy, HeartbeatDeadlineForcesFreshConversion) {
    EXPECT_FALSE(should_skip_wgc_empty_dirty_region_frame(
        true, WgcDirtyRegionMetadataState::Empty, true, false, false, false, true));
}

} // namespace sr::test
