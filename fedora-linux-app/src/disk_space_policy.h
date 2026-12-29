#pragma once

#include <cstdint>

namespace sr::fedora {

inline constexpr std::uint64_t kMinimumRecordingFreeSpaceBytes =
    500ULL * 1024ULL * 1024ULL;

enum class DiskSpaceState {
    sufficient,
    low,
    unavailable,
};

constexpr DiskSpaceState disk_space_state(bool query_succeeded,
                                          std::uint64_t available_bytes) {
    if (!query_succeeded) return DiskSpaceState::unavailable;
    if (available_bytes < kMinimumRecordingFreeSpaceBytes) return DiskSpaceState::low;
    return DiskSpaceState::sufficient;
}

}  // namespace sr::fedora
