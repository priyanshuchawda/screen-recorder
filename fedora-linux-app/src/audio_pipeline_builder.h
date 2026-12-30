#pragma once

#include <format>
#include <string>

namespace sr::fedora {

inline std::string build_voice_archive_audio_graph(bool system_audio, bool microphone) {
    if (!system_audio && !microphone) return {};

    const int channels = system_audio ? 2 : 1;
    std::string graph = std::format(
        "audiomixer name=audio_mix ! audioconvert ! audioresample "
        "! audio/x-raw,format=F32LE,rate=48000,channels={} "
        "! audiodynamic mode=compressor threshold=0.8 ratio=2 characteristics=soft-knee "
        "! audioconvert ! audio/x-raw,format=S16LE,rate=48000,channels={} "
        "! volume name=audio_volume "
        "! opusenc name=voice_encoder bitrate=64000 audio-type=voice frame-size=20 "
        "bitrate-type=constrained-vbr complexity=5 ! opusparse "
        "! identity name=audio_counter signal-handoffs=true "
        "! queue name=voice_packet_queue max-size-buffers=128 max-size-bytes=0 max-size-time=0 "
        "! mux.audio_0 ", channels, channels);

    if (system_audio) {
        graph +=
            "pulsesrc device=@DEFAULT_MONITOR@ do-timestamp=true "
            "! queue name=system_audio_input_queue max-size-buffers=12 max-size-time=2000000000 leaky=downstream "
            "! audioconvert ! audioresample ! audio_mix. ";
    }
    if (microphone) {
        graph +=
            "pulsesrc do-timestamp=true "
            "! queue name=microphone_input_queue max-size-buffers=12 max-size-time=2000000000 leaky=downstream "
            "! audioconvert ! audioresample ! audio/x-raw,format=S16LE,rate=48000,layout=interleaved "
            "! webrtcdsp name=microphone_dsp echo-cancel=false noise-suppression=true "
            "noise-suppression-level=low gain-control=true gain-control-mode=adaptive-digital "
            "limiter=true target-level-dbfs=6 compression-gain-db=6 "
            "! audio_mix. ";
    }
    return graph;
}

}  // namespace sr::fedora
