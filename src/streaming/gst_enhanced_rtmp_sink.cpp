#include "streaming/gst_enhanced_rtmp_sink.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>

namespace sr::fedora {
namespace {

GstBuffer *make_codec_buffer(
    const std::shared_ptr<const std::vector<std::byte>> &codec_data) {
  if (!codec_data || codec_data->empty())
    return nullptr;
  GstBuffer *buffer =
      gst_buffer_new_allocate(nullptr, codec_data->size(), nullptr);
  if (!buffer)
    return nullptr;
  gst_buffer_fill(buffer, 0, codec_data->data(), codec_data->size());
  return buffer;
}

bool to_clock_time(int64_t value_100ns, GstClockTime &value_ns) {
  if (value_100ns < 0 ||
      static_cast<uint64_t>(value_100ns) > GST_CLOCK_TIME_NONE / 100U)
    return false;
  value_ns = static_cast<GstClockTime>(value_100ns) * 100U;
  return GST_CLOCK_TIME_IS_VALID(value_ns);
}

} // namespace

GstEnhancedRtmpSink::GstEnhancedRtmpSink(std::string output_url,
                                         std::size_t max_queued_bytes,
                                         std::size_t max_queued_buffers,
                                         std::uint64_t max_queued_time_ns)
    : output_url_(std::move(output_url)), max_queued_bytes_(max_queued_bytes),
      max_queued_buffers_(max_queued_buffers),
      max_queued_time_ns_(max_queued_time_ns) {}

GstEnhancedRtmpSink::~GstEnhancedRtmpSink() { abort(); }

bool GstEnhancedRtmpSink::supports(const EncodedTrackFormat &video,
                                   const EncodedTrackFormat &audio) noexcept {
  return video.is_valid() && video.kind == EncodedTrackKind::Video &&
         video.codec == EncodedCodec::H265 &&
         video.framing == EncodedFraming::H265Hvc1 && audio.is_valid() &&
         audio.kind == EncodedTrackKind::Audio &&
         audio.codec == EncodedCodec::AacLc &&
         audio.framing == EncodedFraming::AacRaw;
}

bool GstEnhancedRtmpSink::set_caps(GstAppSrc *source,
                                   const EncodedTrackFormat &format) {
  GstBuffer *codec_data = make_codec_buffer(format.codec_data);
  if (!codec_data)
    return false;
  GstCaps *caps = nullptr;
  if (format.kind == EncodedTrackKind::Video) {
    caps = gst_caps_new_simple(
        "video/x-h265", "stream-format", G_TYPE_STRING, "hvc1", "alignment",
        G_TYPE_STRING, "au", "width", G_TYPE_INT,
        static_cast<int>(format.width), "height", G_TYPE_INT,
        static_cast<int>(format.height), "framerate", GST_TYPE_FRACTION,
        static_cast<int>(format.frame_rate_num),
        static_cast<int>(format.frame_rate_den), "codec_data", GST_TYPE_BUFFER,
        codec_data, nullptr);
  } else {
    caps = gst_caps_new_simple("audio/mpeg", "mpegversion", G_TYPE_INT, 4,
                               "stream-format", G_TYPE_STRING, "raw", "rate",
                               G_TYPE_INT, static_cast<int>(format.sample_rate),
                               "channels", G_TYPE_INT,
                               static_cast<int>(format.channels), "codec_data",
                               GST_TYPE_BUFFER, codec_data, nullptr);
  }
  gst_buffer_unref(codec_data);
  if (!caps)
    return false;
  gst_app_src_set_caps(source, caps);
  gst_caps_unref(caps);
  return true;
}

bool GstEnhancedRtmpSink::configure(const EncodedTrackFormat &video,
                                    const EncodedTrackFormat &audio) {
  std::lock_guard lock{mutex_};
  cleanup_locked();
  error_.clear();
  finalizing_ = false;
  if (aborted_) {
    error_ = "Enhanced RTMP configuration was cancelled";
    return false;
  }
  if (!supports(video, audio) || output_url_.empty() ||
      max_queued_bytes_ == 0 || max_queued_buffers_ == 0 ||
      max_queued_time_ns_ == 0 ||
      (output_url_.rfind("rtmp://", 0) != 0 &&
       output_url_.rfind("rtmps://", 0) != 0)) {
    error_ = "Enhanced RTMP requires H.265/HVC1 video, AAC audio, and an "
             "RTMP(S) URL";
    return false;
  }
  video_format_ = video;
  audio_format_ = audio;
  connected_ = false;
  connection_started_ = std::chrono::steady_clock::now();

  pipeline_ = gst_pipeline_new("enhanced-rtmp-pipeline");
  GstElement *mux = gst_element_factory_make("eflvmux", "enhanced_flv_mux");
  GstElement *sink =
      gst_element_factory_make("rtmp2sink", "enhanced_rtmp_sink");
  GstElement *video_element =
      gst_element_factory_make("appsrc", "enhanced_video_source");
  GstElement *audio_element =
      gst_element_factory_make("appsrc", "enhanced_audio_source");
  if (!pipeline_ || !mux || !sink || !video_element || !audio_element) {
    if (mux)
      gst_object_unref(mux);
    if (sink)
      gst_object_unref(sink);
    if (video_element)
      gst_object_unref(video_element);
    if (audio_element)
      gst_object_unref(audio_element);
    error_ = "GStreamer eflvmux, rtmp2sink, or appsrc is unavailable";
    cleanup_locked();
    return false;
  }

  g_object_set(mux, "streamable", TRUE, "enforce-increasing-timestamps", TRUE,
               nullptr);
  g_object_set(sink, "location", output_url_.c_str(), "sync", FALSE, "async",
               FALSE, nullptr);
  if (g_object_class_find_property(G_OBJECT_GET_CLASS(sink), "timeout"))
    g_object_set(sink, "timeout", 5, nullptr);
  const auto configure_appsrc = [this](GstElement *element) {
    g_object_set(element, "is-live", TRUE, "format", GST_FORMAT_TIME, "block",
                 FALSE, "max-bytes", static_cast<guint64>(max_queued_bytes_),
                 "max-buffers", static_cast<guint64>(max_queued_buffers_),
                 "max-time", static_cast<guint64>(max_queued_time_ns_), nullptr);
  };
  configure_appsrc(video_element);
  configure_appsrc(audio_element);
  video_source_ = GST_APP_SRC(video_element);
  audio_source_ = GST_APP_SRC(audio_element);
  if (!set_caps(video_source_, video) || !set_caps(audio_source_, audio)) {
    error_ = "could not configure Enhanced RTMP track caps";
    gst_object_unref(mux);
    gst_object_unref(sink);
    gst_object_unref(video_element);
    gst_object_unref(audio_element);
    cleanup_locked();
    return false;
  }

  gst_bin_add_many(GST_BIN(pipeline_), video_element, audio_element, mux, sink,
                   nullptr);
  transport_sink_ = sink;
  if (!gst_element_link(mux, sink)) {
    error_ = "could not link Enhanced FLV muxer to RTMP transport";
    cleanup_locked();
    return false;
  }
  GstPad *video_pad = gst_element_request_pad_simple(mux, "video");
  GstPad *audio_pad = gst_element_request_pad_simple(mux, "audio");
  if (!video_pad || !audio_pad) {
    if (video_pad)
      gst_object_unref(video_pad);
    if (audio_pad)
      gst_object_unref(audio_pad);
    error_ = "could not request Enhanced FLV track pads";
    cleanup_locked();
    return false;
  }
  // The default pads must explicitly use the Enhanced non-multitrack mode;
  // their default is legacy FLV, which cannot signal H.265.
  g_object_set(video_pad, "flv-track-mode", 1, nullptr);
  g_object_set(audio_pad, "flv-track-mode", 1, nullptr);
  GstPad *video_src_pad = gst_element_get_static_pad(video_element, "src");
  GstPad *audio_src_pad = gst_element_get_static_pad(audio_element, "src");
  const bool linked =
      video_src_pad && audio_src_pad &&
      gst_pad_link(video_src_pad, video_pad) == GST_PAD_LINK_OK &&
      gst_pad_link(audio_src_pad, audio_pad) == GST_PAD_LINK_OK;
  if (video_src_pad)
    gst_object_unref(video_src_pad);
  if (audio_src_pad)
    gst_object_unref(audio_src_pad);
  gst_object_unref(video_pad);
  gst_object_unref(audio_pad);
  if (!linked) {
    error_ = "could not link H.265/AAC appsrc tracks to eflvmux";
    cleanup_locked();
    return false;
  }

  bus_ = gst_element_get_bus(pipeline_);
  if (gst_element_set_state(pipeline_, GST_STATE_PLAYING) ==
      GST_STATE_CHANGE_FAILURE) {
    error_ = "Enhanced RTMP transport failed to start";
    cleanup_locked();
    return false;
  }
  configured_ = true;
  return true;
}

EncodedSinkResult GstEnhancedRtmpSink::submit(const EncodedPacket &packet) {
  std::lock_guard lock{mutex_};
  if (!configured_ || finalizing_ || aborted_ || !packet.is_valid() ||
      (packet.kind == EncodedTrackKind::Video &&
       packet.codec != EncodedCodec::H265) ||
      (packet.kind == EncodedTrackKind::Audio &&
       packet.codec != EncodedCodec::AacLc)) {
    return EncodedSinkResult::Failed;
  }
  GstAppSrc *source = nullptr;
  if (packet.kind == EncodedTrackKind::Video &&
      packet.codec == EncodedCodec::H265)
    source = video_source_;
  else if (packet.kind == EncodedTrackKind::Audio &&
           packet.codec == EncodedCodec::AacLc)
    source = audio_source_;
  else
    return EncodedSinkResult::Failed;

  const auto usage = queue_usage_locked();
  const auto payload_bytes = packet.allocated_payload_bytes();
  const auto duration_100ns = static_cast<std::uint64_t>(packet.duration_100ns);
  if (duration_100ns > (std::numeric_limits<std::uint64_t>::max)() / 100U)
    return EncodedSinkResult::Failed;
  const auto payload_time_ns = duration_100ns * 100U;
  if (!rtmp_queue_budget_allows(usage, payload_bytes, payload_time_ns,
                                max_queued_bytes_, max_queued_buffers_,
                                max_queued_time_ns_))
    return EncodedSinkResult::Backpressure;

  GstClockTime pts = GST_CLOCK_TIME_NONE;
  GstClockTime dts = GST_CLOCK_TIME_NONE;
  GstClockTime duration = GST_CLOCK_TIME_NONE;
  if (!to_clock_time(packet.pts_100ns, pts) ||
      !to_clock_time(packet.dts_100ns, dts) ||
      !to_clock_time(packet.duration_100ns, duration))
    return EncodedSinkResult::Failed;
  GstBuffer *buffer =
      gst_buffer_new_allocate(nullptr, packet.payload->size(), nullptr);
  if (!buffer)
    return EncodedSinkResult::Failed;
  gst_buffer_fill(buffer, 0, packet.payload->data(), packet.payload->size());
  GST_BUFFER_PTS(buffer) = pts;
  GST_BUFFER_DTS(buffer) = dts;
  GST_BUFFER_DURATION(buffer) = duration;
  if (packet.kind == EncodedTrackKind::Video && !packet.keyframe)
    GST_BUFFER_FLAG_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT);
  const GstFlowReturn flow = gst_app_src_push_buffer(source, buffer);
  if (flow == GST_FLOW_OK)
    return EncodedSinkResult::Accepted;
  error_ = "Enhanced RTMP transport stopped accepting packets";
  return EncodedSinkResult::Failed;
}

bool GstEnhancedRtmpSink::finalize() {
  GstBus *bus = nullptr;
  {
    std::lock_guard lock{mutex_};
    if (!configured_ || aborted_ || finalizing_)
      return false;
    finalizing_ = true;
    gst_app_src_end_of_stream(video_source_);
    gst_app_src_end_of_stream(audio_source_);
    bus = GST_BUS(gst_object_ref(bus_));
  }
  GstMessage *message = gst_bus_timed_pop_filtered(
      bus, 10 * GST_SECOND,
      static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
  const bool clean = message && GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS;
  if (message)
    gst_message_unref(message);
  gst_object_unref(bus);
  {
    std::lock_guard lock{mutex_};
    if (!clean && error_.empty())
      error_ = "Enhanced RTMP stream did not finalize cleanly";
    cleanup_locked();
  }
  return clean;
}

void GstEnhancedRtmpSink::abort() noexcept {
  request_cancel();
  std::lock_guard lock{mutex_};
  cleanup_locked();
}

void GstEnhancedRtmpSink::request_cancel() noexcept {
  std::lock_guard lock{mutex_};
  aborted_ = true;
  if (bus_)
    gst_bus_set_flushing(bus_, TRUE);
  reconnect_changed_.notify_all();
}

std::string GstEnhancedRtmpSink::last_error() const {
  std::lock_guard lock{mutex_};
  return error_;
}

std::optional<std::string> GstEnhancedRtmpSink::poll_transport_error() {
  std::lock_guard lock{mutex_};
  if (!bus_ || aborted_ || !configured_)
    return std::nullopt;
  GstMessage *message = gst_bus_pop_filtered(bus_, GST_MESSAGE_ERROR);
  if (!message)
  {
    const auto stats = transport_stats_locked();
    if (stats.available && (stats.bytes_total != 0 || stats.bytes_acked != 0)) {
      if (!connected_ && reconnect_attempts_since_connection_ != 0)
        ++reconnect_successes_;
      connected_ = true;
      reconnect_attempts_since_connection_ = 0;
      reconnect_backoff_ = std::chrono::milliseconds{200};
    }
    if (!connected_ && connection_started_ != std::chrono::steady_clock::time_point{} &&
        std::chrono::steady_clock::now() - connection_started_ >= std::chrono::seconds{5}) {
      error_ = "Enhanced RTMP connection timed out before outbound transport activity";
      return error_;
    }
    return std::nullopt;
  }
  GError *error = nullptr;
  gchar *debug = nullptr;
  gst_message_parse_error(message, &error, &debug);
  // GStreamer error/debug strings can contain a full RTMPS URL or only its
  // stream-key path. Keep the diagnostics useful without copying either.
  const auto domain = error ? g_quark_to_string(error->domain) : nullptr;
  const auto code = error ? error->code : 0;
  if (error)
    g_error_free(error);
  g_free(debug);
  gst_message_unref(message);
  error_ = std::string{"Enhanced RTMP transport error (message redacted; domain="} +
            (domain ? domain : "unknown") + ", code=" + std::to_string(code) + ")";
  return error_;
}

GstRtmpTransportStats GstEnhancedRtmpSink::transport_stats() const {
  std::lock_guard lock{mutex_};
  return transport_stats_locked();
}

GstRtmpTransportStats GstEnhancedRtmpSink::transport_stats_locked() const {
  GstRtmpTransportStats result;
  result.connected = connected_;
  result.reconnect_attempts = reconnect_attempts_;
  result.reconnect_successes = reconnect_successes_;
  if (!transport_sink_ ||
      !g_object_class_find_property(G_OBJECT_GET_CLASS(transport_sink_), "stats"))
    return result;
  GstStructure *stats = nullptr;
  g_object_get(transport_sink_, "stats", &stats, nullptr);
  if (!stats)
    return result;
  const bool total = gst_structure_get_uint64(stats, "out-bytes-total",
                                               &result.bytes_total);
  const bool acked = gst_structure_get_uint64(stats, "out-bytes-acked",
                                               &result.bytes_acked);
  result.available = total || acked;
  gst_structure_free(stats);
  return result;
}

bool GstEnhancedRtmpSink::reconnect() {
  EncodedTrackFormat video;
  EncodedTrackFormat audio;
  {
    std::lock_guard lock{mutex_};
    if (aborted_ || !video_format_ || !audio_format_)
      return false;
    if (reconnect_attempts_since_connection_ >= 8)
      return false;
    video = *video_format_;
    audio = *audio_format_;
    cleanup_locked();
    error_.clear();
  }

  constexpr std::uint64_t max_attempts = 8;
  for (std::uint64_t attempt = 0; attempt < max_attempts; ++attempt) {
    std::chrono::milliseconds delay;
    {
      std::unique_lock lock{mutex_};
      if (aborted_)
        return false;
      if (reconnect_attempts_since_connection_ >= max_attempts)
        return false;
      ++reconnect_attempts_;
      ++reconnect_attempts_since_connection_;
      delay = reconnect_backoff_;
      reconnect_backoff_ = (std::min)(reconnect_backoff_ * 2,
                                      std::chrono::milliseconds{1'600});
      if (reconnect_changed_.wait_for(lock, delay, [this] { return aborted_; }))
        return false;
    }
    if (configure(video, audio)) {
      return true;
    }
    std::lock_guard lock{mutex_};
    if (aborted_)
      return false;
  }
  return false;
}

GstRtmpQueueUsage GstEnhancedRtmpSink::queue_usage_locked() const {
  GstRtmpQueueUsage result;
  if (!video_source_ || !audio_source_)
    return result;
  const auto add_saturated = [](std::uint64_t left, std::uint64_t right) {
    const auto max = (std::numeric_limits<std::uint64_t>::max)();
    return right > max - left ? max : left + right;
  };
  result.bytes = add_saturated(gst_app_src_get_current_level_bytes(video_source_),
                               gst_app_src_get_current_level_bytes(audio_source_));
  result.buffers = add_saturated(gst_app_src_get_current_level_buffers(video_source_),
                                 gst_app_src_get_current_level_buffers(audio_source_));
  result.time_ns = add_saturated(gst_app_src_get_current_level_time(video_source_),
                                 gst_app_src_get_current_level_time(audio_source_));
  return result;
}

GstRtmpQueueUsage GstEnhancedRtmpSink::queue_usage() const {
  std::lock_guard lock{mutex_};
  return queue_usage_locked();
}

void GstEnhancedRtmpSink::cleanup_locked() noexcept {
  if (pipeline_) {
    gst_element_set_state(pipeline_, GST_STATE_NULL);
    gst_object_unref(pipeline_);
  }
  pipeline_ = nullptr;
  video_source_ = nullptr;
  audio_source_ = nullptr;
  transport_sink_ = nullptr;
  if (bus_)
    gst_object_unref(bus_);
  bus_ = nullptr;
  configured_ = false;
  finalizing_ = false;
  connected_ = false;
}

} // namespace sr::fedora
