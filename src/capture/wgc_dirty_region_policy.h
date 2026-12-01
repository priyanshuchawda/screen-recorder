#pragma once

#include <cstddef>

namespace sr {

enum class WgcDirtyRegionMetadataState {
    NotRequested,
    Unsupported,
    Unavailable,
    ApiFailure,
    ModeMismatch,
    InvalidRegions,
    Empty,
    NonEmpty,
};

inline WgcDirtyRegionMetadataState classify_wgc_dirty_regions(
    bool requested, bool properties_supported, bool read_succeeded,
    bool report_only_mode, bool regions_valid, size_t region_count) noexcept {
    if (!requested) return WgcDirtyRegionMetadataState::NotRequested;
    if (!properties_supported) return WgcDirtyRegionMetadataState::Unsupported;
    if (!read_succeeded) return WgcDirtyRegionMetadataState::ApiFailure;
    if (!report_only_mode) return WgcDirtyRegionMetadataState::ModeMismatch;
    if (!regions_valid) return WgcDirtyRegionMetadataState::InvalidRegions;
    return region_count == 0 ? WgcDirtyRegionMetadataState::Empty
                             : WgcDirtyRegionMetadataState::NonEmpty;
}

inline bool should_skip_wgc_empty_dirty_region_frame(
    bool skip_enabled, WgcDirtyRegionMetadataState state,
    bool complete_opening_image_available, bool resized_or_recreated,
    bool accumulated_change_pending, bool cursor_state_changed,
    bool heartbeat_due) noexcept {
    return skip_enabled && state == WgcDirtyRegionMetadataState::Empty &&
           complete_opening_image_available && !resized_or_recreated &&
           !accumulated_change_pending && !cursor_state_changed && !heartbeat_due;
}

} // namespace sr
