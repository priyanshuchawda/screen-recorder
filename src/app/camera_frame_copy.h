#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace sr {

// Copies a packed RGBA image from a possibly padded 1D Media Foundation buffer.
// A negative stride indicates that rows in the source are bottom-up. Validate
// every source row before touching the destination so a truncated sample can
// never publish a partially copied frame.
inline bool copy_camera_rgba_rows(const uint8_t* source,
                                 size_t source_size,
                                 int64_t stride,
                                 uint32_t width,
                                 uint32_t height,
                                 std::vector<uint8_t>& destination) {
    constexpr size_t kBytesPerPixel = 4;
    if (!source || width == 0 || height == 0 || stride == 0 ||
        stride == std::numeric_limits<int64_t>::min()) {
        return false;
    }

    const size_t max_size = std::numeric_limits<size_t>::max();
    if (static_cast<size_t>(width) > max_size / kBytesPerPixel) return false;
    const size_t row_bytes = static_cast<size_t>(width) * kBytesPerPixel;
    if (static_cast<size_t>(height) > max_size / row_bytes) return false;
    const size_t image_size = row_bytes * static_cast<size_t>(height);

    const bool bottom_up = stride < 0;
    const size_t source_stride = static_cast<size_t>(bottom_up ? -stride : stride);
    if (source_stride < row_bytes) return false;

    for (uint32_t row = 0; row < height; ++row) {
        const size_t source_row = bottom_up
            ? static_cast<size_t>(height - 1 - row)
            : static_cast<size_t>(row);
        if (source_row > max_size / source_stride) return false;
        const size_t offset = source_row * source_stride;
        if (offset > source_size || row_bytes > source_size - offset) return false;
    }

    destination.resize(image_size);
    for (uint32_t row = 0; row < height; ++row) {
        const size_t source_row = bottom_up
            ? static_cast<size_t>(height - 1 - row)
            : static_cast<size_t>(row);
        const size_t source_offset = source_row * source_stride;
        const size_t destination_offset = static_cast<size_t>(row) * row_bytes;
        std::memcpy(destination.data() + destination_offset, source + source_offset, row_bytes);
    }
    return true;
}

} // namespace sr
