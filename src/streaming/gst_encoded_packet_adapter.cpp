#include "streaming/gst_encoded_packet_adapter.h"

#include <cstring>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace sr::fedora {
namespace {

void set_error(std::string* error, const char* message) {
    if (error) *error = message;
}

std::shared_ptr<const std::vector<std::byte>> copy_buffer(GstBuffer* buffer) {
    if (!buffer) return {};
    GstMapInfo map{};
    if (!gst_buffer_map(buffer, &map, GST_MAP_READ)) return {};
    auto bytes = std::make_shared<std::vector<std::byte>>(map.size);
    if (map.size != 0) std::memcpy(bytes->data(), map.data, map.size);
    gst_buffer_unmap(buffer, &map);
    return bytes;
}

std::shared_ptr<const std::vector<std::byte>> codec_data_from_caps(
    const GstStructure* structure) {
    const GValue* value = gst_structure_get_value(structure, "codec_data");
    if (!value || !GST_VALUE_HOLDS_BUFFER(value)) return {};
    return copy_buffer(gst_value_get_buffer(value));
}

bool ns_to_100ns(GstClockTime value, int64_t& out) {
    if (!GST_CLOCK_TIME_IS_VALID(value)) return false;
    const auto scaled = gst_util_uint64_scale_round(value, 1, 100);
    if (scaled > static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()))
        return false;
    out = static_cast<int64_t>(scaled);
    return true;
}

} // namespace

std::optional<EncodedTrackFormat> encoded_track_format_from_caps(
    GstCaps* caps, EncodedTrackKind kind, std::string* error) {
    if (!caps || gst_caps_is_empty(caps) || !gst_caps_is_fixed(caps) ||
        gst_caps_get_size(caps) != 1) {
        set_error(error, "expected one fixed encoded caps structure");
        return std::nullopt;
    }

    const GstStructure* structure = gst_caps_get_structure(caps, 0);
    EncodedTrackFormat format;
    format.kind = kind;
    format.codec_data = codec_data_from_caps(structure);

    if (kind == EncodedTrackKind::Video) {
        const char* stream_format = gst_structure_get_string(structure, "stream-format");
        int numerator = 0;
        int denominator = 0;
        int width = 0;
        int height = 0;
        const bool is_h264 = gst_structure_has_name(structure, "video/x-h264") &&
            g_strcmp0(stream_format, "avc") == 0;
        const bool is_h265 = gst_structure_has_name(structure, "video/x-h265") &&
            g_strcmp0(stream_format, "hvc1") == 0;
        if ((!is_h264 && !is_h265) ||
            !gst_structure_get_int(structure, "width", &width) || width <= 0 ||
            !gst_structure_get_int(structure, "height", &height) || height <= 0 ||
            !gst_structure_get_fraction(structure, "framerate", &numerator, &denominator) ||
            numerator <= 0 || denominator <= 0 || !format.codec_data) {
            set_error(error, "H.264/H.265 caps need AVC/HVC1 framing, dimensions, framerate, and codec_data");
            return std::nullopt;
        }
        format.codec = is_h265 ? EncodedCodec::H265 : EncodedCodec::H264;
        format.framing = is_h265 ? EncodedFraming::H265Hvc1 : EncodedFraming::H264Avcc;
        format.width = static_cast<uint32_t>(width);
        format.height = static_cast<uint32_t>(height);
        format.frame_rate_num = static_cast<uint32_t>(numerator);
        format.frame_rate_den = static_cast<uint32_t>(denominator);
    } else {
        const char* stream_format = gst_structure_get_string(structure, "stream-format");
        int sample_rate = 0;
        int channels = 0;
        if (!gst_structure_has_name(structure, "audio/mpeg") ||
            !gst_structure_get_int(structure, "mpegversion", &sample_rate) || sample_rate != 4 ||
            g_strcmp0(stream_format, "raw") != 0 ||
            !gst_structure_get_int(structure, "rate", &sample_rate) || sample_rate <= 0 ||
            !gst_structure_get_int(structure, "channels", &channels) || channels <= 0 ||
            !format.codec_data || channels > static_cast<int>((std::numeric_limits<uint16_t>::max)())) {
            set_error(error, "AAC caps must be MPEG-4 raw with rate, channels, and codec_data");
            return std::nullopt;
        }
        format.codec = EncodedCodec::AacLc;
        format.framing = EncodedFraming::AacRaw;
        format.sample_rate = static_cast<uint32_t>(sample_rate);
        format.channels = static_cast<uint16_t>(channels);
    }

    if (!format.is_valid()) {
        set_error(error, "encoded caps do not satisfy the packet track contract");
        return std::nullopt;
    }
    if (error) error->clear();
    return format;
}

std::optional<EncodedPacket> encoded_packet_from_sample(
    GstSample* sample, EncodedTrackKind kind, uint64_t sequence,
    std::string* error) {
    if (!sample) {
        set_error(error, "sample is null");
        return std::nullopt;
    }
    const auto format = encoded_track_format_from_caps(gst_sample_get_caps(sample), kind, error);
    if (!format) return std::nullopt;
    return encoded_packet_from_sample(sample, *format, sequence, error);
}

std::optional<EncodedPacket> encoded_packet_from_sample(
    GstSample* sample, const EncodedTrackFormat& format, uint64_t sequence,
    std::string* error) {
    if (!sample || !format.is_valid()) {
        set_error(error, "sample and valid cached track format are required");
        return std::nullopt;
    }

    GstBuffer* buffer = gst_sample_get_buffer(sample);
    if (!buffer) {
        set_error(error, "sample has no encoded buffer");
        return std::nullopt;
    }
    const GstSegment* segment = gst_sample_get_segment(sample);
    if (!segment || segment->format != GST_FORMAT_TIME) {
        set_error(error, "encoded sample needs a TIME segment");
        return std::nullopt;
    }
    const GstClockTime running_pts = gst_segment_to_running_time(
        segment, GST_FORMAT_TIME, GST_BUFFER_PTS(buffer));
    const GstClockTime running_dts = gst_segment_to_running_time(
        segment, GST_FORMAT_TIME, GST_BUFFER_DTS(buffer));
    EncodedPacket packet;
    packet.kind = format.kind;
    packet.codec = format.codec;
    packet.sequence = sequence;
    if (!ns_to_100ns(running_pts, packet.pts_100ns) ||
        !ns_to_100ns(running_dts, packet.dts_100ns) ||
        !ns_to_100ns(GST_BUFFER_DURATION(buffer), packet.duration_100ns)) {
        set_error(error, "encoded sample needs valid running PTS, running DTS, and duration");
        return std::nullopt;
    }
    packet.keyframe = format.kind == EncodedTrackKind::Video &&
        !GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT);
    packet.payload = copy_buffer(buffer);
    if (!packet.is_valid() || !format.accepts(packet)) {
        set_error(error, "encoded buffer does not satisfy the packet contract");
        return std::nullopt;
    }
    if (error) error->clear();
    return packet;
}

} // namespace sr::fedora
