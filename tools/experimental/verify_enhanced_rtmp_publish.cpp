extern "C" {
#include <libavformat/avformat.h>
}

#include "streaming/gst_enhanced_rtmp_sink.h"
#include "streaming/gst_rtmp_publisher.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

std::shared_ptr<const std::vector<std::byte>>
copy_codec_data(const AVCodecParameters *parameters) {
  if (!parameters->extradata || parameters->extradata_size <= 0)
    return {};
  auto copy = std::make_shared<std::vector<std::byte>>(
      static_cast<std::size_t>(parameters->extradata_size));
  std::copy_n(reinterpret_cast<const std::byte *>(parameters->extradata),
              parameters->extradata_size, copy->begin());
  return copy;
}

sr::EncodedTrackFormat track_format(AVStream *stream,
                                    sr::EncodedTrackKind kind) {
  const auto *parameters = stream->codecpar;
  sr::EncodedTrackFormat format;
  format.kind = kind;
  format.codec = kind == sr::EncodedTrackKind::Video ? sr::EncodedCodec::H265
                                                     : sr::EncodedCodec::AacLc;
  format.framing = kind == sr::EncodedTrackKind::Video
                       ? sr::EncodedFraming::H265Hvc1
                       : sr::EncodedFraming::AacRaw;
  format.codec_data = copy_codec_data(parameters);
  if (kind == sr::EncodedTrackKind::Video) {
    format.width = static_cast<unsigned>(parameters->width);
    format.height = static_cast<unsigned>(parameters->height);
    const auto rate = av_guess_frame_rate(nullptr, stream, nullptr);
    format.frame_rate_num =
        rate.num > 0 ? static_cast<unsigned>(rate.num) : 30U;
    format.frame_rate_den = rate.den > 0 ? static_cast<unsigned>(rate.den) : 1U;
  } else {
    format.sample_rate = static_cast<unsigned>(parameters->sample_rate);
    format.channels =
        static_cast<std::uint16_t>(parameters->ch_layout.nb_channels);
  }
  return format;
}

std::int64_t to_100ns(std::int64_t value, AVRational time_base) {
  if (value == AV_NOPTS_VALUE)
    return AV_NOPTS_VALUE;
  return av_rescale_q(value, time_base, AVRational{1, 10'000'000});
}

GstCaps *sample_caps(const sr::EncodedTrackFormat &format) {
  GstBuffer *codec_data = nullptr;
  if (format.codec_data && !format.codec_data->empty()) {
    codec_data = gst_buffer_new_allocate(nullptr, format.codec_data->size(), nullptr);
    if (!codec_data)
      return nullptr;
    gst_buffer_fill(codec_data, 0, format.codec_data->data(), format.codec_data->size());
  }
  GstCaps *caps = nullptr;
  if (format.kind == sr::EncodedTrackKind::Video) {
    caps = gst_caps_new_simple("video/x-h265", "stream-format", G_TYPE_STRING,
        "hvc1", "alignment", G_TYPE_STRING, "au", "width", G_TYPE_INT,
        static_cast<int>(format.width), "height", G_TYPE_INT,
        static_cast<int>(format.height), "framerate", GST_TYPE_FRACTION,
        static_cast<int>(format.frame_rate_num), static_cast<int>(format.frame_rate_den),
        "codec_data", GST_TYPE_BUFFER, codec_data, nullptr);
  } else {
    caps = gst_caps_new_simple("audio/mpeg", "mpegversion", G_TYPE_INT, 4,
        "stream-format", G_TYPE_STRING, "raw", "rate", G_TYPE_INT,
        static_cast<int>(format.sample_rate), "channels", G_TYPE_INT,
        static_cast<int>(format.channels), "codec_data", GST_TYPE_BUFFER,
        codec_data, nullptr);
  }
  if (codec_data)
    gst_buffer_unref(codec_data);
  return caps;
}

GstSample *sample_from_packet(const AVPacket *packet, GstCaps *caps,
                              std::int64_t pts_100ns, std::int64_t dts_100ns,
                              std::int64_t duration_100ns) {
  GstBuffer *buffer = gst_buffer_new_allocate(nullptr,
      static_cast<gsize>(packet->size), nullptr);
  if (!buffer)
    return nullptr;
  gst_buffer_fill(buffer, 0, packet->data, static_cast<gsize>(packet->size));
  GST_BUFFER_PTS(buffer) = static_cast<GstClockTime>(pts_100ns) * 100U;
  GST_BUFFER_DTS(buffer) = static_cast<GstClockTime>(dts_100ns) * 100U;
  GST_BUFFER_DURATION(buffer) = static_cast<GstClockTime>(duration_100ns) * 100U;
  if (packet->stream_index >= 0 && !(packet->flags & AV_PKT_FLAG_KEY))
    GST_BUFFER_FLAG_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT);
  GstSegment segment;
  gst_segment_init(&segment, GST_FORMAT_TIME);
  GstSample *sample = gst_sample_new(buffer, caps, &segment, nullptr);
  gst_buffer_unref(buffer);
  return sample;
}

} // namespace

int main(int argc, char **argv) {
  if (argc != 3) {
    std::cerr << "usage: verify-enhanced-rtmp-publish INPUT_WITH_HEVC_AAC.flv "
                 "rtmp://127.0.0.1:1935/live/test\n";
    return 2;
  }
  gst_init(nullptr, nullptr);
  AVFormatContext *input = nullptr;
  if (avformat_open_input(&input, argv[1], nullptr, nullptr) < 0 ||
      avformat_find_stream_info(input, nullptr) < 0) {
    std::cerr << "could not open an input containing H.265 and AAC\n";
    if (input)
      avformat_close_input(&input);
    return 3;
  }
  int video_index = -1;
  int audio_index = -1;
  for (unsigned i = 0; i < input->nb_streams; ++i) {
    const auto *parameters = input->streams[i]->codecpar;
    if (parameters->codec_id == AV_CODEC_ID_HEVC)
      video_index = static_cast<int>(i);
    if (parameters->codec_id == AV_CODEC_ID_AAC)
      audio_index = static_cast<int>(i);
  }
  if (video_index < 0 || audio_index < 0) {
    std::cerr << "input must contain both H.265 video and AAC audio\n";
    avformat_close_input(&input);
    return 4;
  }

  const auto video_format =
      track_format(input->streams[video_index], sr::EncodedTrackKind::Video);
  const auto audio_format =
      track_format(input->streams[audio_index], sr::EncodedTrackKind::Audio);
  GstCaps *video_caps = sample_caps(video_format);
  GstCaps *audio_caps = sample_caps(audio_format);
  if (!video_caps || !audio_caps) {
    if (video_caps) gst_caps_unref(video_caps);
    if (audio_caps) gst_caps_unref(audio_caps);
    avformat_close_input(&input);
    std::cerr << "could not create encoded GStreamer caps\n";
    return 5;
  }
  auto sink = std::make_unique<sr::fedora::GstEnhancedRtmpSink>(argv[2]);
  sr::fedora::GstRtmpPublisher publisher(std::move(sink));

  std::uint64_t submitted_video = 0;
  std::uint64_t submitted_audio = 0;
  std::uint64_t input_video = 0;
  std::uint64_t input_audio = 0;
  std::optional<std::int64_t> first_media_dts;
  const auto wall_start = std::chrono::steady_clock::now();
  AVPacket *packet = av_packet_alloc();
  bool failed = false;
  int read_result = 0;
  while ((read_result = av_read_frame(input, packet)) >= 0) {
    const int index = packet->stream_index;
    if (index == video_index || index == audio_index) {
      const auto kind = index == video_index ? sr::EncodedTrackKind::Video
                                             : sr::EncodedTrackKind::Audio;
      if (kind == sr::EncodedTrackKind::Video)
        ++input_video;
      else
        ++input_audio;
      const auto time_base = input->streams[index]->time_base;
      auto pts = to_100ns(packet->pts, time_base);
      auto dts = to_100ns(packet->dts, time_base);
      if (pts == AV_NOPTS_VALUE)
        pts = dts;
      if (dts == AV_NOPTS_VALUE)
        dts = pts;
      auto duration = to_100ns(packet->duration, time_base);
      if (pts < 0 || dts < 0) {
        av_packet_unref(packet);
        continue;
      }
      if (duration <= 0)
        duration = kind == sr::EncodedTrackKind::Video ? 333'333 : 232'200;
      if (!first_media_dts)
        first_media_dts = dts;
      if (dts >= *first_media_dts) {
        const auto offset = std::chrono::nanoseconds{(dts - *first_media_dts) * 100};
        std::this_thread::sleep_until(wall_start + offset);
      }
      GstCaps *caps = kind == sr::EncodedTrackKind::Video ? video_caps : audio_caps;
      GstSample *sample = sample_from_packet(packet, caps, pts, dts, duration);
      bool request_keyframe = false;
      const bool accepted = sample && publisher.submit_sample(
          sample, kind, &request_keyframe);
      if (sample)
        gst_sample_unref(sample);
      if (!accepted) {
        const auto snapshot = publisher.snapshot();
        if (snapshot.failed) {
          std::cerr << "publisher failed after video=" << submitted_video
                    << " audio=" << submitted_audio << " keyframe_request="
                    << request_keyframe << " error=" << publisher.last_error() << '\n';
          failed = true;
        }
        av_packet_unref(packet);
        if (failed)
          break;
        continue;
      }
      if (kind == sr::EncodedTrackKind::Video)
        ++submitted_video;
      else
        ++submitted_audio;
    }
    av_packet_unref(packet);
  }
  if (!failed && read_result != AVERROR_EOF) {
    std::cerr << "input demux failed before end of file\n";
    failed = true;
  }
  av_packet_free(&packet);
  avformat_close_input(&input);
  if (failed) {
    publisher.abort();
    gst_caps_unref(video_caps);
    gst_caps_unref(audio_caps);
    return 6;
  }

  publisher.finalize_async();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{15};
  while (!publisher.finished() && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
  const auto snapshot = publisher.snapshot();
  const bool finalized = snapshot.finished && !snapshot.failed;
  std::cout << "submitted_video=" << submitted_video
            << " submitted_audio=" << submitted_audio
            << " input_video=" << input_video
            << " input_audio=" << input_audio
            << " publisher_accepted=" << snapshot.accepted_packets
            << " publisher_submitted=" << snapshot.submitted_packets
            << " publisher_dropped=" << snapshot.dropped_packets
            << " transport_discarded_queue_packets="
            << snapshot.transport_discarded_packets
            << " publisher_finished=" << snapshot.finished
            << " publisher_failed=" << snapshot.failed
            << " publisher_pending=" << snapshot.pending_packets
            << " reconnect_attempts=" << snapshot.sink_reconnect_attempts
            << " reconnect_successes=" << snapshot.sink_reconnect_successes
            << " transport_connected=" << snapshot.transport_connected
            << " finalized=" << finalized
            << " aggregate_bytes_high_watermark="
            << snapshot.aggregate_bytes_high_watermark << '\n';
  if (!finalized)
    std::cerr << publisher.last_error() << '\n';
  gst_caps_unref(video_caps);
  gst_caps_unref(audio_caps);
  return finalized ? 0 : 7;
}
