#pragma once

#include <format>
#include <string>
#include <string_view>

#include "encoded_queue_policy.h"

namespace sr::fedora {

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
        "rtmp_video_fanout. ! queue name=rtmp_video_queue max-size-buffers=8 max-size-bytes=0 max-size-time=0 leaky=downstream "
        "! appsink name=rtmp_video_sink emit-signals=true sync=false async=false max-buffers=8 drop=true ",
        kEncodedVideoQueueFragment, mux_pad);
}

inline std::string audio_output_fragment(bool stream_enabled,
                                         std::string_view mux_pad = "mux.") {
    if (!stream_enabled) return std::format("! queue name=aac_packet_queue ! {} ", mux_pad);
    return "! tee name=rtmp_audio_fanout "
           "rtmp_audio_fanout. ! queue name=aac_packet_queue ! " + std::string{mux_pad} + " "
           "rtmp_audio_fanout. ! queue name=rtmp_audio_queue max-size-buffers=24 max-size-bytes=0 max-size-time=0 leaky=downstream "
           "! appsink name=rtmp_audio_sink emit-signals=true sync=false async=false max-buffers=24 drop=true ";
}

}  // namespace sr::fedora
