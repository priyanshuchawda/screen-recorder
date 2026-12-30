#pragma once

#include <format>
#include <string>

#include "encoded_queue_policy.h"

namespace sr::fedora {

inline std::string video_output_fragment(bool stream_enabled) {
    if (!stream_enabled) {
        return std::format("! {} ! mux. ", kEncodedVideoQueueFragment);
    }
    return std::format(
        "! tee name=rtmp_video_fanout "
        "rtmp_video_fanout. ! {} ! mux. "
        "rtmp_video_fanout. ! queue name=rtmp_video_queue max-size-buffers=8 max-size-bytes=0 max-size-time=0 leaky=downstream "
        "! appsink name=rtmp_video_sink emit-signals=true sync=false async=false max-buffers=8 drop=true ",
        kEncodedVideoQueueFragment);
}

inline std::string audio_output_fragment(bool stream_enabled) {
    if (!stream_enabled) return "! queue name=aac_packet_queue ! mux. ";
    return "! tee name=rtmp_audio_fanout "
           "rtmp_audio_fanout. ! queue name=aac_packet_queue ! mux. "
           "rtmp_audio_fanout. ! queue name=rtmp_audio_queue max-size-buffers=24 max-size-bytes=0 max-size-time=0 leaky=downstream "
           "! appsink name=rtmp_audio_sink emit-signals=true sync=false async=false max-buffers=24 drop=true ";
}

}  // namespace sr::fedora
