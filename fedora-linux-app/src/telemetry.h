#pragma once

#include <cstdint>
#include <format>
#include <string>
#include <string_view>

namespace sr::fedora {

struct AppSinkTelemetry {
    std::uint64_t in{};
    std::uint64_t out{};
    std::uint64_t dropped{};
    std::uint64_t current_buffers{};
    std::uint64_t current_bytes{};
    std::uint64_t current_time_ns{};
};

struct TelemetrySnapshot {
    std::uint64_t captured_frames{};
    std::uint64_t encoded_frames{};
    std::uint64_t audio_buffers{};
    std::uint64_t qos_drops{};
    AppSinkTelemetry cloud_video;
    AppSinkTelemetry cloud_audio;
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
    auto result = std::format("Captured: {}  Encoded: {}  Audio: {}  QoS drops: {}",
                              snapshot.captured_frames, snapshot.encoded_frames,
                              snapshot.audio_buffers, snapshot.qos_drops);
    if (snapshot.cloud_video.in || snapshot.cloud_audio.in) {
        result += std::format("  Cloud drop V/A: {}/{} queued: {}/{}",
                              snapshot.cloud_video.dropped,
                              snapshot.cloud_audio.dropped,
                              snapshot.cloud_video.current_buffers,
                              snapshot.cloud_audio.current_buffers);
    }
    return result;
}

}  // namespace sr::fedora
