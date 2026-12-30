#pragma once

#include <format>
#include <cstdint>
#include <string>
#include <string_view>

#include "encoded_queue_policy.h"

namespace sr::fedora {

inline constexpr std::uint64_t kCloudVideoQueueMaxBuffers = 8;
inline constexpr std::uint64_t kCloudVideoQueueMaxBytes = 8U * 1024U * 1024U;
inline constexpr std::uint64_t kCloudVideoQueueMaxTimeNs = 0;
// The splitmuxsink integration fixture stalls with a video Appsink time cap;
// buffer and byte limits bound its queue while current-level-time is observed.
inline constexpr std::uint64_t kCloudVideoAppSinkMaxTimeNs = 0;
inline constexpr std::uint64_t kCloudAudioQueueMaxBuffers = 24;
inline constexpr std::uint64_t kCloudAudioQueueMaxBytes = 256U * 1024U;
inline constexpr std::uint64_t kCloudAudioQueueMaxTimeNs = 0;
inline constexpr std::uint64_t kCloudAudioAppSinkMaxTimeNs = 1'000'000'000;

constexpr bool stream_output_enabled(bool requested, bool hevc) {
    (void)hevc;
    return requested;
}

inline std::string video_output_fragment(bool stream_enabled,
                                         std::string_view mux_pad = "mux.") {
    if (!stream_enabled) {
        return std::format("! {} ! {} ", kEncodedVideoQueueFragment, mux_pad);
    }
    return std::format(
        "! tee name=rtmp_video_fanout "
        "rtmp_video_fanout. ! {} ! {} "
        "rtmp_video_fanout. ! queue name=rtmp_video_queue "
        "max-size-buffers={} max-size-bytes={} max-size-time={} leaky=downstream "
        "! appsink name=rtmp_video_sink sync=false async=false "
        "max-buffers={} max-bytes={} max-time={} leaky-type=downstream ",
        kEncodedVideoQueueFragment, mux_pad,
        kCloudVideoQueueMaxBuffers, kCloudVideoQueueMaxBytes, kCloudVideoQueueMaxTimeNs,
        kCloudVideoQueueMaxBuffers, kCloudVideoQueueMaxBytes, kCloudVideoAppSinkMaxTimeNs);
}

inline std::string audio_output_fragment(bool stream_enabled,
                                         std::string_view mux_pad = "mux.") {
    if (!stream_enabled) return std::format("! queue name=aac_packet_queue ! {} ", mux_pad);
    return std::format(
        "! tee name=rtmp_audio_fanout "
        "rtmp_audio_fanout. ! queue name=aac_packet_queue ! {} "
        "rtmp_audio_fanout. ! queue name=rtmp_audio_queue "
        "max-size-buffers={} max-size-bytes={} max-size-time={} leaky=downstream "
        "! appsink name=rtmp_audio_sink sync=false async=false "
        "max-buffers={} max-bytes={} max-time={} leaky-type=downstream ",
        mux_pad,
        kCloudAudioQueueMaxBuffers, kCloudAudioQueueMaxBytes, kCloudAudioQueueMaxTimeNs,
        kCloudAudioQueueMaxBuffers, kCloudAudioQueueMaxBytes, kCloudAudioAppSinkMaxTimeNs);
}

}  // namespace sr::fedora
