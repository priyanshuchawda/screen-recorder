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
    bool configured{};
    bool finishing{};
    bool finished{};
    bool failed{};
};

// Converts compressed appsink samples and hands them to the portable RTMPS
// sink on an owned worker. GStreamer streaming callbacks only copy/queue data;
// network startup and I/O never run on encoder or audio-mixer threads.
class GstRtmpPublisher final {
public:
    explicit GstRtmpPublisher(std::string stream_url,
                              std::size_t max_pending_bytes = 8U * 1024U * 1024U,
                              std::size_t max_pending_packets = 512);
    explicit GstRtmpPublisher(std::unique_ptr<EncodedPacketSink> sink,
                              std::size_t max_pending_bytes = 8U * 1024U * 1024U,
                              std::size_t max_pending_packets = 512);
    ~GstRtmpPublisher();

    GstRtmpPublisher(const GstRtmpPublisher&) = delete;
    GstRtmpPublisher& operator=(const GstRtmpPublisher&) = delete;

    bool submit_sample(GstSample* sample, EncodedTrackKind kind);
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
    mutable std::mutex mutex_;
    std::condition_variable_any changed_;
    std::deque<EncodedPacket> pending_;
    std::optional<EncodedTrackFormat> video_format_;
    std::optional<EncodedTrackFormat> audio_format_;
    std::string last_error_;
    std::size_t pending_bytes_{};
    std::uint64_t next_video_sequence_{};
    std::uint64_t next_audio_sequence_{};
    std::uint64_t resume_after_video_sequence_{};
    std::uint64_t accepted_packets_{};
    std::uint64_t submitted_packets_{};
    std::uint64_t dropped_packets_{};
    bool configured_{};
    bool finishing_{};
    bool aborted_{};
    bool failed_{};
    bool finished_{};
    bool waiting_for_video_keyframe_{};
    std::unique_ptr<EncodedPacketSink> sink_;
    FfmpegFlvSink* ffmpeg_sink_{};
    std::jthread worker_;
};

}  // namespace sr::fedora
}  // namespace sr
