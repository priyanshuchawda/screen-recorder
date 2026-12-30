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
                               std::size_t max_queued_buffers = 16);
  ~GstEnhancedRtmpSink() override;

  GstEnhancedRtmpSink(const GstEnhancedRtmpSink &) = delete;
  GstEnhancedRtmpSink &operator=(const GstEnhancedRtmpSink &) = delete;

  bool configure(const EncodedTrackFormat &video,
                 const EncodedTrackFormat &audio) override;
  EncodedSinkResult submit(const EncodedPacket &packet) override;
  bool finalize() override;
  void abort() noexcept override;

  std::string last_error() const;
  std::optional<std::string> poll_transport_error();
  GstRtmpTransportStats transport_stats() const;
  static bool supports(const EncodedTrackFormat &video,
                       const EncodedTrackFormat &audio) noexcept;

private:
  void cleanup_locked() noexcept;
  bool set_caps(GstAppSrc *source, const EncodedTrackFormat &format);

  const std::string output_url_;
  const std::size_t max_queued_bytes_;
  const std::size_t max_queued_buffers_;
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
