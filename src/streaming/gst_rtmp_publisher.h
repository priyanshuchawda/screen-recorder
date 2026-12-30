#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include <gst/gst.h>

#include "streaming/encoded_packet.h"

namespace sr {
class FfmpegFlvSink;
namespace fedora {

struct GstRtmpPublisherSnapshot {
    std::uint64_t accepted_packets{};
    std::uint64_t submitted_packets{};
    std::uint64_t dropped_packets{};
    std::size_t pending_packets{};
    std::size_t pending_bytes{};
    std::size_t in_flight_packets{};
    std::size_t in_flight_bytes{};
    std::uint64_t aggregate_queued_packets{};
    std::uint64_t aggregate_queued_bytes{};
    std::uint64_t aggregate_queued_time_ns{};
    std::uint64_t aggregate_bytes_high_watermark{};
    std::uint64_t aggregate_packets_high_watermark{};
    std::uint64_t aggregate_time_high_watermark_ns{};
    std::uint64_t transport_discarded_packets{};
    bool configured{};
    bool finishing{};
    bool finished{};
    bool failed{};
    bool transport_connected{};
    std::uint64_t video_discontinuities{};
    std::uint64_t audio_discontinuities{};
    std::uint64_t video_missing_duration_100ns{};
    std::uint64_t audio_missing_duration_100ns{};
    std::uint64_t sink_pending_bytes{};
    std::uint64_t sink_pending_buffers{};
    std::uint64_t sink_pending_time_ns{};
    std::uint64_t sink_pending_bytes_high_watermark{};
    std::uint64_t sink_pending_packets_high_watermark{};
    std::uint64_t sink_reconnect_attempts{};
    std::uint64_t sink_reconnect_successes{};
    bool transport_stats_available{};
    std::uint64_t transport_bytes_total{};
    std::uint64_t transport_bytes_acked{};
};

class GstEnhancedRtmpSink;

// Converts compressed appsink samples and hands them to the portable RTMPS
// sink on an owned worker. GStreamer streaming callbacks only copy/queue data;
// network startup and I/O never run on encoder or audio-mixer threads.
class GstRtmpPublisher final {
public:
    explicit GstRtmpPublisher(std::string stream_url,
                              std::size_t max_pending_bytes = 8U * 1024U * 1024U,
                              std::size_t max_pending_packets = 512,
                              std::uint64_t max_pending_time_ns = 8'000'000'000ULL);
    explicit GstRtmpPublisher(std::unique_ptr<EncodedPacketSink> sink,
                              std::size_t max_pending_bytes = 8U * 1024U * 1024U,
                              std::size_t max_pending_packets = 512,
                              std::uint64_t max_pending_time_ns = 8'000'000'000ULL);
    ~GstRtmpPublisher();

    GstRtmpPublisher(const GstRtmpPublisher&) = delete;
    GstRtmpPublisher& operator=(const GstRtmpPublisher&) = delete;

    bool submit_sample(GstSample* sample, EncodedTrackKind kind,
                       bool* request_keyframe = nullptr,
                       bool upstream_discontinuity = false);
    void finalize_async();
    void abort() noexcept;
    bool finished() const;
    std::string last_error() const;
    GstRtmpPublisherSnapshot snapshot() const;

private:
    void worker_main(std::stop_token stop_token);
    void set_failure(std::string message);

    const std::size_t max_pending_bytes_;
    const std::size_t max_pending_packets_;
    const std::uint64_t max_pending_time_ns_;
    mutable std::mutex mutex_;
    std::condition_variable_any changed_;
    std::deque<EncodedPacket> pending_;
    std::optional<EncodedTrackFormat> video_format_;
    std::optional<EncodedTrackFormat> audio_format_;
    GstCaps* video_caps_{};
    GstCaps* audio_caps_{};
    std::string last_error_;
    std::size_t pending_bytes_{};
    std::uint64_t pending_time_ns_{};
    std::size_t in_flight_bytes_{};
    std::uint64_t in_flight_time_ns_{};
    bool in_flight_{};
    std::uint64_t aggregate_bytes_high_watermark_{};
    std::uint64_t aggregate_packets_high_watermark_{};
    std::uint64_t aggregate_time_high_watermark_ns_{};
    std::uint64_t next_video_sequence_{};
    std::uint64_t next_audio_sequence_{};
    std::uint64_t resume_after_video_sequence_{};
    std::uint64_t accepted_packets_{};
    std::uint64_t submitted_packets_{};
    std::uint64_t dropped_packets_{};
    std::uint64_t transport_discarded_packets_{};
    std::uint64_t video_discontinuities_{};
    std::uint64_t audio_discontinuities_{};
    std::uint64_t video_missing_duration_100ns_{};
    std::uint64_t audio_missing_duration_100ns_{};
    std::optional<std::int64_t> next_video_dts_100ns_;
    std::optional<std::int64_t> next_audio_dts_100ns_;
    bool configured_{};
    bool finishing_{};
    bool aborted_{};
    bool failed_{};
    bool finished_{};
    bool waiting_for_video_keyframe_{};
    bool keyframe_request_pending_{};
    bool rebase_timestamps_on_keyframe_{};
    bool transport_recovery_pending_{};
    std::optional<std::int64_t> timestamp_offset_100ns_;
    std::unique_ptr<EncodedPacketSink> sink_;
    FfmpegFlvSink* ffmpeg_sink_{};
    GstEnhancedRtmpSink* enhanced_rtmp_sink_{};
    std::jthread worker_;
};

}  // namespace sr::fedora
}  // namespace sr
