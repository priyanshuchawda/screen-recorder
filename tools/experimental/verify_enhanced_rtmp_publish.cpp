extern "C" {
#include <libavformat/avformat.h>
}

#include "streaming/gst_enhanced_rtmp_sink.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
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

  sr::fedora::GstEnhancedRtmpSink sink(argv[2]);
  const auto video_format =
      track_format(input->streams[video_index], sr::EncodedTrackKind::Video);
  const auto audio_format =
      track_format(input->streams[audio_index], sr::EncodedTrackKind::Audio);
  if (!sink.configure(video_format, audio_format)) {
    std::cerr << sink.last_error() << '\n';
    avformat_close_input(&input);
    return 5;
  }

  std::uint64_t sequence[2]{};
  std::uint64_t submitted_video = 0;
  std::uint64_t submitted_audio = 0;
  AVPacket *packet = av_packet_alloc();
  bool failed = false;
  int read_result = 0;
  while ((read_result = av_read_frame(input, packet)) >= 0) {
    const int index = packet->stream_index;
    if (index == video_index || index == audio_index) {
      const auto kind = index == video_index ? sr::EncodedTrackKind::Video
                                             : sr::EncodedTrackKind::Audio;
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
      auto payload = std::make_shared<std::vector<std::byte>>(
          static_cast<std::size_t>(packet->size));
      std::copy_n(reinterpret_cast<const std::byte *>(packet->data),
                  packet->size, payload->begin());
      sr::EncodedPacket encoded;
      encoded.kind = kind;
      encoded.codec = kind == sr::EncodedTrackKind::Video
                          ? sr::EncodedCodec::H265
                          : sr::EncodedCodec::AacLc;
      encoded.pts_100ns = pts;
      encoded.dts_100ns = dts;
      encoded.duration_100ns = duration;
      encoded.keyframe = (packet->flags & AV_PKT_FLAG_KEY) != 0;
      encoded.sequence =
          sequence[kind == sr::EncodedTrackKind::Video ? 0 : 1]++;
      encoded.payload = std::move(payload);

      auto result = sink.submit(encoded);
      const auto deadline =
          std::chrono::steady_clock::now() + std::chrono::seconds{5};
      while (result == sr::EncodedSinkResult::Backpressure &&
             std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
        result = sink.submit(encoded);
      }
      if (result != sr::EncodedSinkResult::Accepted) {
        std::cerr << "packet submission failed: " << sink.last_error() << '\n';
        failed = true;
        av_packet_unref(packet);
        break;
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
    sink.abort();
    return 6;
  }

  // Read transport statistics while the sink is still alive; finalize tears
  // down rtmp2sink after the EOS handshake.
  std::this_thread::sleep_for(std::chrono::milliseconds{100});
  const auto stats = sink.transport_stats();
  const bool finalized = sink.finalize();
  std::cout << "submitted_video=" << submitted_video
            << " submitted_audio=" << submitted_audio
            << " finalized=" << finalized
            << " transport_stats_available=" << stats.available
            << " outgoing_bytes=" << stats.bytes_total
            << " acknowledged_bytes=" << stats.bytes_acked << '\n';
  if (!finalized)
    std::cerr << sink.last_error() << '\n';
  return finalized ? 0 : 7;
}
