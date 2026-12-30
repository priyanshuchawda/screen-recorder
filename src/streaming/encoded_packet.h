#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace sr {

enum class EncodedTrackKind : uint8_t { Video, Audio };
enum class EncodedCodec : uint8_t { H264, H265, AacLc };
enum class EncodedFraming : uint8_t {
    H264AnnexB, H264Avcc, H265Hvc1, AacRaw, AacAdts
};

// Codec configuration belongs to the stream, not an individual packet. The
// payload framing is explicit because MF encoders and FLV muxers may expect
// different H.264/AAC representations.
struct EncodedTrackFormat {
    EncodedTrackKind kind = EncodedTrackKind::Video;
    EncodedCodec codec = EncodedCodec::H264;
    EncodedFraming framing = EncodedFraming::H264AnnexB;
    std::shared_ptr<const std::vector<std::byte>> codec_data;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t frame_rate_num = 0;
    uint32_t frame_rate_den = 1;
    uint32_t sample_rate = 0;
    uint16_t channels = 0;

    bool is_valid() const noexcept {
        const bool has_codec_data = codec_data && !codec_data->empty();
        if (kind == EncodedTrackKind::Video) {
            const bool h264 = codec == EncodedCodec::H264 &&
                   (framing == EncodedFraming::H264AnnexB ||
                    framing == EncodedFraming::H264Avcc) &&
                   (framing != EncodedFraming::H264Avcc || has_codec_data);
            const bool h265 = codec == EncodedCodec::H265 &&
                   framing == EncodedFraming::H265Hvc1 && has_codec_data;
            return (h264 || h265) && width != 0 && height != 0 &&
                   frame_rate_num != 0 && frame_rate_den != 0;
        }
        return codec == EncodedCodec::AacLc &&
               (framing == EncodedFraming::AacRaw ||
                framing == EncodedFraming::AacAdts) &&
               sample_rate != 0 && channels != 0 &&
               (framing != EncodedFraming::AacRaw || has_codec_data);
    }

    bool accepts(const struct EncodedPacket& packet) const noexcept;
};

struct EncodedPacket {
    EncodedTrackKind kind = EncodedTrackKind::Video;
    EncodedCodec codec = EncodedCodec::H264;
    // All timestamps use the recorder's shared 100 ns media clock. The sink
    // converts them to its muxer's time base only at the output boundary.
    int64_t pts_100ns = 0;
    int64_t dts_100ns = 0;
    int64_t duration_100ns = 0;
    bool keyframe = false;
    uint64_t sequence = 0;
    std::shared_ptr<const std::vector<std::byte>> payload;

    bool is_valid() const noexcept {
        if (!payload || payload->empty() || pts_100ns < 0 || dts_100ns < 0 ||
            duration_100ns <= 0) {
            return false;
        }
        constexpr auto max = (std::numeric_limits<int64_t>::max)();
        return pts_100ns <= max - duration_100ns &&
               dts_100ns <= max - duration_100ns;
    }

    uint64_t allocated_payload_bytes() const noexcept {
        return payload ? static_cast<uint64_t>(payload->capacity()) : 0;
    }
};

inline bool EncodedTrackFormat::accepts(const EncodedPacket& packet) const noexcept {
    return is_valid() && packet.is_valid() && kind == packet.kind && codec == packet.codec;
}

enum class EncodedSinkResult : uint8_t { Accepted, Backpressure, Failed };

struct EncodedSinkQueueUsage {
    uint64_t bytes{};
    uint64_t buffers{};
    uint64_t time_ns{};
};

// Implementations must return promptly. A network sink owns a bounded queue
// and performs blocking mux/network I/O on its own worker, never on capture,
// audio-mix or encoder-output threads.
class EncodedPacketSink {
public:
    virtual ~EncodedPacketSink() = default;
    virtual bool configure(const EncodedTrackFormat& video,
                           const EncodedTrackFormat& audio) = 0;
    virtual EncodedSinkResult submit(const EncodedPacket& packet) = 0;
    // Non-blocking transport-health check called by the publisher worker.
    // Sinks without asynchronous transport errors can keep the default.
    virtual std::optional<std::string> poll_transport_error() {
        return std::nullopt;
    }
    // Queued and currently in-flight media owned by the sink. This excludes
    // opaque muxer/transport buffers and is used with publisher-side budgets.
    virtual EncodedSinkQueueUsage queue_usage() const { return {}; }
    // Rebuild a failed transport with the previously configured formats.
    // Implementations must bound retry time and honor request_cancel().
    virtual bool reconnect() { return false; }
    virtual bool finalize() = 0;
    // Must interrupt an in-flight finalize/connection attempt without joining
    // the sink's worker. The publisher's worker performs abort() afterwards.
    virtual void request_cancel() noexcept { abort(); }
    virtual void abort() noexcept = 0;
};

} // namespace sr
