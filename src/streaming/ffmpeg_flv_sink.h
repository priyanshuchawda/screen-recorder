#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <cstdint>
#include <chrono>

#include "streaming/encoded_packet.h"

namespace sr {

struct EncodedSinkTrackSnapshot {
    uint64_t accepted = 0;
    uint64_t queued = 0;
    uint64_t in_flight = 0;
    uint64_t muxed = 0;
    uint64_t abandoned = 0;

    bool reconciles() const noexcept {
        return accepted == queued + in_flight + muxed + abandoned;
    }
};

struct EncodedSinkSnapshot {
    EncodedSinkTrackSnapshot video;
    EncodedSinkTrackSnapshot audio;
    uint64_t pending_bytes = 0; // queued plus the one packet currently in FFmpeg
    uint64_t pending_bytes_high_watermark = 0;
    uint64_t pending_packets_high_watermark = 0;
    bool open = false;
    bool finalizing = false;
    bool finished = false;
    bool aborted = false;
    bool failed = false;
    bool reconnecting = false;
    uint64_t reconnect_attempts = 0;
    uint64_t reconnect_successes = 0;

    bool reconciles() const noexcept {
        return video.reconciles() && audio.reconciles();
    }
    bool transport_finalized_cleanly() const noexcept {
        return finished && !aborted && !failed && video.queued == 0 &&
               audio.queued == 0 && video.in_flight == 0 && audio.in_flight == 0 &&
               video.abandoned == 0 && audio.abandoned == 0 &&
               video.accepted == video.muxed && audio.accepted == audio.muxed;
    }
};

struct FfmpegFlvSinkOptions {
    std::size_t max_queued_bytes = 64 * 1024 * 1024;
    std::size_t max_queued_packets = 2048;
    std::chrono::milliseconds startup_timeout{20'000};
    std::chrono::milliseconds network_io_timeout{10'000};
    std::chrono::milliseconds finalize_timeout{10'000};
    std::chrono::milliseconds cancellation_grace{2'000};
    uint32_t max_reconnect_attempts = 8;
    std::chrono::milliseconds reconnect_initial_delay{500};
    std::chrono::milliseconds reconnect_max_delay{4'000};
    bool restart_with_keyframe = true;
};

// Optional FFmpeg-backed FLV mux/RTMPS sink. The caller's submit path only
// queues immutable packets; muxing and network I/O run on an owned worker.
// Initial support is intentionally limited to H.264 AVCC and AAC-LC raw
// access units with codec configuration records supplied in track formats.
class FfmpegFlvSink final : public EncodedPacketSink {
public:
    explicit FfmpegFlvSink(std::string output_url,
                           std::size_t max_queued_bytes = 64 * 1024 * 1024);
    FfmpegFlvSink(std::string output_url, FfmpegFlvSinkOptions options);
    ~FfmpegFlvSink() override;

    FfmpegFlvSink(const FfmpegFlvSink&) = delete;
    FfmpegFlvSink& operator=(const FfmpegFlvSink&) = delete;

    bool configure(const EncodedTrackFormat& video,
                   const EncodedTrackFormat& audio) override;
    EncodedSinkResult submit(const EncodedPacket& packet) override;
    EncodedSinkQueueUsage queue_usage() const override;
    bool finalize() override;
    // Requests interruption without joining the worker; useful for responsive
    // UI cancellation while configure() is waiting for a network handshake.
    void request_cancel() noexcept override;
    void abort() noexcept override;

    std::string last_error() const;
    EncodedSinkSnapshot snapshot() const;

    static bool supports(const EncodedTrackFormat& video,
                         const EncodedTrackFormat& audio) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace sr
