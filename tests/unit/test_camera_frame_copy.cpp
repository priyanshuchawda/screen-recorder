#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <vector>

#include "app/camera_frame_copy.h"

namespace sr {

TEST(CameraFrameCopyTest, CopiesRowsWithPositivePaddedStride) {
    const std::array<uint8_t, 24> source{
        1, 2, 3, 4, 5, 6, 7, 8, 90, 91, 92, 93,
        11, 12, 13, 14, 15, 16, 17, 18, 80, 81, 82, 83};
    std::vector<uint8_t> output;

    ASSERT_TRUE(copy_camera_rgba_rows(source.data(), source.size(), 12, 2, 2, output));
    const std::vector<uint8_t> expected{
        1, 2, 3, 4, 5, 6, 7, 8,
        11, 12, 13, 14, 15, 16, 17, 18};
    EXPECT_EQ(output, expected);
}

TEST(CameraFrameCopyTest, CopiesBottomUpRowsInDisplayOrder) {
    const std::array<uint8_t, 16> source{
        11, 12, 13, 14, 15, 16, 17, 18,
        1, 2, 3, 4, 5, 6, 7, 8};
    std::vector<uint8_t> output;

    ASSERT_TRUE(copy_camera_rgba_rows(source.data(), source.size(), -8, 2, 2, output));
    const std::vector<uint8_t> expected{
        1, 2, 3, 4, 5, 6, 7, 8,
        11, 12, 13, 14, 15, 16, 17, 18};
    EXPECT_EQ(output, expected);
}

TEST(CameraFrameCopyTest, RejectsTruncatedBufferWithoutPublishingPartialPixels) {
    const std::array<uint8_t, 15> source{
        1, 2, 3, 4, 5, 6, 7, 8, 90, 91, 92, 93,
        11, 12, 13};
    const std::vector<uint8_t> previous_frame(16, 0xEE);
    std::vector<uint8_t> output = previous_frame;

    EXPECT_FALSE(copy_camera_rgba_rows(source.data(), source.size(), 12, 2, 2, output));
    EXPECT_EQ(output, previous_frame);
}

TEST(CameraFrameCopyTest, RejectsStrideSmallerThanPixelRow) {
    const std::array<uint8_t, 16> source{};
    std::vector<uint8_t> output;

    EXPECT_FALSE(copy_camera_rgba_rows(source.data(), source.size(), 4, 2, 2, output));
    EXPECT_TRUE(output.empty());
}

} // namespace sr
