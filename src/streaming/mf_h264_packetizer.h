#pragma once

#include <mfapi.h>
#include <mfidl.h>
#include <wrl/client.h>

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "streaming/encoded_packet.h"

namespace sr {

bool make_h264_avcc_format(std::span<const std::byte> sequence_header_annex_b,
                           uint32_t width, uint32_t height,
                           uint32_t fps_num, uint32_t fps_den,
                           EncodedTrackFormat& format,
                           std::string* error = nullptr);

bool packetize_mf_h264_sample(IMFSample* sample,
                              const EncodedTrackFormat& format,
                              int64_t fallback_pts_100ns,
                              int64_t fallback_duration_100ns,
                              uint64_t sequence,
                              EncodedPacket& packet,
                              std::string* error = nullptr);

} // namespace sr
