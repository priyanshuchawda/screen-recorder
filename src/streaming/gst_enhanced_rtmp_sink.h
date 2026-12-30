#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>

#include <gst/app/gstappsrc.h>
#include <gst/gst.h>

#include "streaming/encoded_packet.h"

namespace sr::fedora {

struct GstRtmpQueueUsage {
  std::uint64_t bytes{};
  std::uint64_t buffers{};
  std::uint64_t time_ns{};
};

constexpr bool rtmp_queue_budget_allows(const GstRtmpQueueUsage &usage,
                                         std::uint64_t packet_bytes,
                                         std::uint64_t packet_time_ns,
                                         std::uint64_t max_bytes,
                                         std::uint64_t max_buffers,
                                         std::uint64_t max_time_ns) noexcept {
  return usage.bytes <= max_bytes && packet_bytes <= max_bytes - usage.bytes &&
         usage.buffers < max_buffers && usage.time_ns <= max_time_ns &&
         packet_time_ns <= max_time_ns - usage.time_ns;
}

struct GstRtmpTransportStats {
  bool available{};
  std::uint64_t bytes_total{};
  std::uint64_t bytes_acked{};
};

// H.265/AAC Enhanced RTMP output using GStreamer's eflvmux and rtmp2sink.
// submit() only pushes into bounded appsrc queues; network I/O stays on the
// GStreamer sink task and cannot block the capture or encoder callbacks.
class GstEnhancedRtmpSink final : public EncodedPacketSink {
public:
  explicit GstEnhancedRtmpSink(std::string output_url,
                               std::size_t max_queued_bytes = 8U * 1024U *
                                                              1024U,
                               std::size_t max_queued_buffers = 16,
                               std::uint64_t max_queued_time_ns = GST_SECOND);
  ~GstEnhancedRtmpSink() override;

  GstEnhancedRtmpSink(const GstEnhancedRtmpSink &) = delete;
  GstEnhancedRtmpSink &operator=(const GstEnhancedRtmpSink &) = delete;

  bool configure(const EncodedTrackFormat &video,
                 const EncodedTrackFormat &audio) override;
  EncodedSinkResult submit(const EncodedPacket &packet) override;
  bool finalize() override;
  void abort() noexcept override;

  std::string last_error() const;
  std::optional<std::string> poll_transport_error() override;
  GstRtmpTransportStats transport_stats() const;
  GstRtmpQueueUsage queue_usage() const;
  void request_cancel() noexcept override;
  static bool supports(const EncodedTrackFormat &video,
                       const EncodedTrackFormat &audio) noexcept;

private:
  void cleanup_locked() noexcept;
  bool set_caps(GstAppSrc *source, const EncodedTrackFormat &format);
  GstRtmpQueueUsage queue_usage_locked() const;

  const std::string output_url_;
  const std::size_t max_queued_bytes_;
  const std::size_t max_queued_buffers_;
  const std::uint64_t max_queued_time_ns_;
  mutable std::mutex mutex_;
  GstElement *pipeline_{};
  GstAppSrc *video_source_{}; // owned by pipeline_
  GstAppSrc *audio_source_{}; // owned by pipeline_
  GstBus *bus_{};
  GstElement *transport_sink_{}; // owned by pipeline_
  std::string error_;
  bool configured_{};
  bool finalizing_{};
  bool aborted_{};
};

} // namespace sr::fedora
