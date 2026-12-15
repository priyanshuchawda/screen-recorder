#include "streaming/mf_h264_packetizer.h"

#include <mferror.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>

namespace sr {
namespace {

using ComPtr = Microsoft::WRL::ComPtr<IMFMediaBuffer>;

struct NalSpan {
    const std::byte* data = nullptr;
    size_t size = 0;
};

bool fail(const char* message, std::string* error) {
    if (error) *error = message;
    return false;
}

size_t start_code_size(std::span<const std::byte> bytes, size_t at) {
    if (at + 3 <= bytes.size() && bytes[at] == std::byte{0} &&
        bytes[at + 1] == std::byte{0} && bytes[at + 2] == std::byte{1}) return 3;
    if (at + 4 <= bytes.size() && bytes[at] == std::byte{0} &&
        bytes[at + 1] == std::byte{0} && bytes[at + 2] == std::byte{0} &&
        bytes[at + 3] == std::byte{1}) return 4;
    return 0;
}

bool valid_nal_header(const std::byte* data, size_t size) {
    if (!data || size == 0) return false;
    const uint8_t header = std::to_integer<uint8_t>(data[0]);
    const uint8_t type = header & 0x1f;
    return (header & 0x80) == 0 && type != 0 && type < 24;
}

bool split_annex_b(std::span<const std::byte> bytes, std::vector<NalSpan>& nals) {
    size_t marker = 0;
    size_t marker_size = 0;
    for (size_t i = 0; i < bytes.size(); ++i) {
        if ((marker_size = start_code_size(bytes, i)) != 0) {
            marker = i;
            break;
        }
    }
    if (marker_size != 0) {
        for (size_t i = 0; i < marker; ++i) {
            if (bytes[i] != std::byte{0}) return false;
        }
        size_t nal_start = marker + marker_size;
        while (nal_start < bytes.size()) {
            size_t next = nal_start;
            size_t next_size = 0;
            for (; next < bytes.size(); ++next) {
                if ((next_size = start_code_size(bytes, next)) != 0) break;
            }
            size_t nal_end = next;
            while (nal_end > nal_start && bytes[nal_end - 1] == std::byte{0}) --nal_end;
            if (nal_end <= nal_start ||
                !valid_nal_header(bytes.data() + nal_start, nal_end - nal_start)) return false;
            nals.push_back({bytes.data() + nal_start, nal_end - nal_start});
            if (next == bytes.size()) break;
            nal_start = next + next_size;
        }
        return !nals.empty();
    }

    return false;
}

bool split_length_prefixed4(std::span<const std::byte> bytes,
                            std::vector<NalSpan>& nals) {
    size_t offset = 0;
    while (offset + 4 <= bytes.size()) {
        const uint32_t length =
            (std::to_integer<uint32_t>(bytes[offset]) << 24) |
            (std::to_integer<uint32_t>(bytes[offset + 1]) << 16) |
            (std::to_integer<uint32_t>(bytes[offset + 2]) << 8) |
            std::to_integer<uint32_t>(bytes[offset + 3]);
        offset += 4;
        if (length == 0 || length > bytes.size() - offset ||
            !valid_nal_header(bytes.data() + offset, length)) return false;
        nals.push_back({bytes.data() + offset, length});
        offset += length;
    }
    return offset == bytes.size() && !nals.empty();
}

void append_u16(std::vector<std::byte>& out, size_t value) {
    out.push_back(static_cast<std::byte>((value >> 8) & 0xff));
    out.push_back(static_cast<std::byte>(value & 0xff));
}

bool append_avcc_nals(const std::vector<NalSpan>& nals,
                      std::vector<std::byte>& out) {
    for (const auto& nal : nals) {
        if (nal.size == 0 || nal.size > UINT32_MAX) return false;
        const auto length = static_cast<uint32_t>(nal.size);
        out.push_back(static_cast<std::byte>((length >> 24) & 0xff));
        out.push_back(static_cast<std::byte>((length >> 16) & 0xff));
        out.push_back(static_cast<std::byte>((length >> 8) & 0xff));
        out.push_back(static_cast<std::byte>(length & 0xff));
        out.insert(out.end(), nal.data, nal.data + nal.size);
    }
    return true;
}

bool read_sample(IMFSample* sample, std::vector<std::byte>& bytes,
                 std::string* error) {
    if (!sample) return fail("Null Media Foundation H.264 sample", error);
    ComPtr buffer;
    HRESULT hr = sample->ConvertToContiguousBuffer(&buffer);
    BYTE* data = nullptr;
    DWORD length = 0;
    if (SUCCEEDED(hr)) hr = buffer->Lock(&data, nullptr, &length);
    if (FAILED(hr) || !data || length == 0) {
        if (buffer && data) buffer->Unlock();
        return fail("Could not access H.264 sample bytes", error);
    }
    bytes.resize(length);
    std::memcpy(bytes.data(), data, length);
    const HRESULT unlock_hr = buffer->Unlock();
    if (FAILED(unlock_hr)) return fail("Could not unlock H.264 sample bytes", error);
    return true;
}

} // namespace

bool make_h264_avcc_format(std::span<const std::byte> sequence_header_annex_b,
                           uint32_t width, uint32_t height,
                           uint32_t fps_num, uint32_t fps_den,
                           EncodedTrackFormat& format,
                           std::string* error) {
    std::vector<NalSpan> nals;
    if (width == 0 || height == 0 || fps_num == 0 || fps_den == 0 ||
        !split_annex_b(sequence_header_annex_b, nals)) {
        return fail("Invalid H.264 sequence header or track dimensions", error);
    }
    std::vector<NalSpan> sps;
    std::vector<NalSpan> pps;
    for (const auto& nal : nals) {
        const uint8_t type = std::to_integer<uint8_t>(nal.data[0]) & 0x1f;
        if (type == 7) sps.push_back(nal);
        else if (type == 8) pps.push_back(nal);
    }
    if (sps.empty() || pps.empty() || sps.size() > 31 || pps.size() > 255 ||
        sps.front().size < 4 || sps.front().size > UINT16_MAX) {
        return fail("H.264 sequence header must contain valid SPS and PPS NAL units", error);
    }
    for (const auto& nal : pps) {
        if (nal.size == 0 || nal.size > UINT16_MAX) {
            return fail("H.264 PPS exceeds AVC configuration limits", error);
        }
    }

    auto codec_data = std::make_shared<std::vector<std::byte>>();
    codec_data->reserve(11 + sps.size() * 8 + pps.size() * 8);
    codec_data->push_back(std::byte{1});
    codec_data->push_back(sps.front().data[1]);
    codec_data->push_back(sps.front().data[2]);
    codec_data->push_back(sps.front().data[3]);
    codec_data->push_back(std::byte{0xff}); // four-byte NAL lengths
    codec_data->push_back(static_cast<std::byte>(0xe0 | sps.size()));
    for (const auto& nal : sps) {
        append_u16(*codec_data, nal.size);
        codec_data->insert(codec_data->end(), nal.data, nal.data + nal.size);
    }
    codec_data->push_back(static_cast<std::byte>(pps.size()));
    for (const auto& nal : pps) {
        append_u16(*codec_data, nal.size);
        codec_data->insert(codec_data->end(), nal.data, nal.data + nal.size);
    }

    format = {};
    format.kind = EncodedTrackKind::Video;
    format.codec = EncodedCodec::H264;
    format.framing = EncodedFraming::H264Avcc;
    format.codec_data = std::move(codec_data);
    format.width = width;
    format.height = height;
    format.frame_rate_num = fps_num;
    format.frame_rate_den = fps_den;
    return format.is_valid();
}

bool packetize_mf_h264_sample(IMFSample* sample,
                              const EncodedTrackFormat& format,
                              MfH264SampleFraming source_framing,
                              int64_t fallback_pts_100ns,
                              int64_t fallback_duration_100ns,
                              uint64_t sequence,
                              EncodedPacket& packet,
                              std::string* error) {
    if (!format.is_valid() || format.kind != EncodedTrackKind::Video ||
        format.framing != EncodedFraming::H264Avcc || fallback_pts_100ns < 0 ||
        fallback_duration_100ns <= 0) {
        return fail("Invalid H.264 track format or packet fallback timing", error);
    }
    std::vector<std::byte> bytes;
    if (!read_sample(sample, bytes, error)) return false;
    std::vector<NalSpan> nals;
    const bool parsed = source_framing == MfH264SampleFraming::AnnexB
        ? split_annex_b(bytes, nals)
        : split_length_prefixed4(bytes, nals);
    if (!parsed) return fail("H.264 sample did not match its declared source framing", error);
    auto payload = std::make_shared<std::vector<std::byte>>();
    payload->reserve(bytes.size() + nals.size() * 4);
    bool idr = false;
    for (const auto& nal : nals) {
        const uint8_t type = std::to_integer<uint8_t>(nal.data[0]) & 0x1f;
        idr = idr || type == 5;
    }
    if (!append_avcc_nals(nals, *payload))
        return fail("Could not convert H.264 NAL units to AVCC", error);

    LONGLONG pts = fallback_pts_100ns;
    if (FAILED(sample->GetSampleTime(&pts))) pts = fallback_pts_100ns;
    LONGLONG duration = fallback_duration_100ns;
    if (FAILED(sample->GetSampleDuration(&duration)) || duration <= 0)
        duration = fallback_duration_100ns;
    UINT64 decode_time = static_cast<UINT64>(pts);
    if (SUCCEEDED(sample->GetUINT64(MFSampleExtension_DecodeTimestamp, &decode_time)) &&
        decode_time <= static_cast<UINT64>((std::numeric_limits<int64_t>::max)())) {
        // Keep the sample's DTS when the encoder supplies it.
    } else {
        decode_time = static_cast<UINT64>(pts);
    }
    if (pts < 0 || duration <= 0 ||
        pts > (std::numeric_limits<int64_t>::max)() - duration ||
        decode_time > static_cast<UINT64>((std::numeric_limits<int64_t>::max)()) -
                          static_cast<uint64_t>(duration)) {
        return fail("H.264 sample contains invalid timestamps", error);
    }
    packet = {};
    packet.kind = EncodedTrackKind::Video;
    packet.codec = EncodedCodec::H264;
    packet.pts_100ns = pts;
    packet.dts_100ns = static_cast<int64_t>(decode_time);
    packet.duration_100ns = duration;
    packet.keyframe = idr;
    packet.sequence = sequence;
    packet.payload = std::move(payload);
    if (!format.accepts(packet)) return fail("Converted H.264 packet is invalid", error);
    return true;
}

} // namespace sr
