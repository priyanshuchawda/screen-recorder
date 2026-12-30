#pragma once

#include <cstdint>
#include <format>
#include <string>
#include <string_view>

namespace sr::fedora {

struct TelemetrySnapshot {
    std::uint64_t captured_frames{};
    std::uint64_t encoded_frames{};
    std::uint64_t audio_buffers{};
    std::uint64_t qos_drops{};
};

inline constexpr bool should_count_recording_qos(std::string_view source_name) {
    // The independent live preview is a best-effort UI branch. Its sink can
    // post QoS messages without the encoded recording branch dropping frames.
    return source_name != "camera_preview_sink" &&
           source_name != "recording_camera_preview_sink" &&
           source_name != "camera_preview_convert" &&
           source_name != "recording_camera_preview_convert";
}

inline std::string format_telemetry(const TelemetrySnapshot& snapshot) {
    return std::format("Captured: {}  Encoded: {}  Audio: {}  QoS drops: {}",
                       snapshot.captured_frames, snapshot.encoded_frames,
                       snapshot.audio_buffers, snapshot.qos_drops);
}

}  // namespace sr::fedora
