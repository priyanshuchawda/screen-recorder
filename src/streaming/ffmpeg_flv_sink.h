#pragma once

#include <cstddef>
#include <memory>
#include <string>

#include "streaming/encoded_packet.h"

namespace sr {

// Optional FFmpeg-backed FLV mux/RTMPS sink. The caller's submit path only
// queues immutable packets; muxing and network I/O run on an owned worker.
// Initial support is intentionally limited to H.264 AVCC and AAC-LC raw
// access units with codec configuration records supplied in track formats.
class FfmpegFlvSink final : public EncodedPacketSink {
public:
    explicit FfmpegFlvSink(std::string output_url,
                           std::size_t max_queued_bytes = 64 * 1024 * 1024);
    ~FfmpegFlvSink() override;

    FfmpegFlvSink(const FfmpegFlvSink&) = delete;
    FfmpegFlvSink& operator=(const FfmpegFlvSink&) = delete;

    bool configure(const EncodedTrackFormat& video,
                   const EncodedTrackFormat& audio) override;
    EncodedSinkResult submit(const EncodedPacket& packet) override;
    bool finalize() override;
    void abort() noexcept override;

    std::string last_error() const;

    static bool supports(const EncodedTrackFormat& video,
                         const EncodedTrackFormat& audio) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace sr
