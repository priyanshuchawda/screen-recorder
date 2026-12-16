#pragma once

namespace sr {

// The selected destination is session input. Credentials may configure that
// destination, but can never select it implicitly.
enum class RecordingDestination {
    Local,
    YouTube,
    Both,
};

constexpr bool should_start_local_output(RecordingDestination destination) noexcept {
    return destination == RecordingDestination::Local ||
           destination == RecordingDestination::Both;
}

constexpr bool should_start_cloud_output(RecordingDestination destination,
                                         bool has_cloud_configuration) noexcept {
    return (destination == RecordingDestination::YouTube ||
            destination == RecordingDestination::Both) && has_cloud_configuration;
}

} // namespace sr
