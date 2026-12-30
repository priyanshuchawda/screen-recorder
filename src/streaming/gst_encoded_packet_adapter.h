#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include <gst/gst.h>

#include "streaming/encoded_packet.h"

namespace sr::fedora {

// Converts GStreamer parser output to the platform-neutral packet contract
// used by the Windows FFmpeg sink. Call this only on an encoded branch; it
// copies compressed payload bytes and never maps raw video frames.
std::optional<EncodedTrackFormat> encoded_track_format_from_caps(
    GstCaps* caps, EncodedTrackKind kind, std::string* error = nullptr);

std::optional<EncodedPacket> encoded_packet_from_sample(
    GstSample* sample, EncodedTrackKind kind, uint64_t sequence,
    std::string* error = nullptr);

std::optional<EncodedPacket> encoded_packet_from_sample(
    GstSample* sample, const EncodedTrackFormat& format, uint64_t sequence,
    std::string* error = nullptr);

} // namespace sr::fedora
