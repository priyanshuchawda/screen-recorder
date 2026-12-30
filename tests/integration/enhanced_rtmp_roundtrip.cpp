extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/mathematics.h>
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

std::shared_ptr<const std::vector<std::byte>> copy_bytes(const uint8_t *data,
                                                         int size) {
  if (!data || size <= 0)
    return {};
  auto result =
      std::make_shared<std::vector<std::byte>>(static_cast<std::size_t>(size));
  std::copy_n(reinterpret_cast<const std::byte *>(data), size, result->begin());
  return result;
}

} // namespace

int main(int argc, char **argv) {
  if (argc != 3) {
    std::cerr << "usage: enhanced_rtmp_roundtrip INPUT.mp4 "
                 "rtmp://127.0.0.1:PORT/live/test\n";
    return 1;
  }
  gst_init(nullptr, nullptr);
  AVFormatContext *input = nullptr;
  if (avformat_open_input(&input, argv[1], nullptr, nullptr) < 0 ||
      avformat_find_stream_info(input, nullptr) < 0) {
    if (input)
      avformat_close_input(&input);
    std::cerr << "could not open HEVC/AAC fixture\n";
    return 2;
  }

  int video_index = -1;
  int audio_index = -1;
  for (unsigned i = 0; i < input->nb_streams; ++i) {
    const auto codec = input->streams[i]->codecpar->codec_id;
    if (codec == AV_CODEC_ID_HEVC)
      video_index = static_cast<int>(i);
    if (codec == AV_CODEC_ID_AAC)
      audio_index = static_cast<int>(i);
  }
  if (video_index < 0 || audio_index < 0) {
    avformat_close_input(&input);
    std::cerr << "fixture must contain HEVC video and AAC audio\n";
    return 3;
  }

  auto make_format = [&](int stream_index, sr::EncodedTrackKind kind) {
    auto *stream = input->streams[stream_index];
    auto *codec = stream->codecpar;
    sr::EncodedTrackFormat format;
    format.kind = kind;
    format.codec = kind == sr::EncodedTrackKind::Video
                       ? sr::EncodedCodec::H265
                       : sr::EncodedCodec::AacLc;
    format.framing = kind == sr::EncodedTrackKind::Video
                         ? sr::EncodedFraming::H265Hvc1
                         : sr::EncodedFraming::AacRaw;
    format.codec_data = copy_bytes(codec->extradata, codec->extradata_size);
    if (kind == sr::EncodedTrackKind::Video) {
      format.width = static_cast<uint32_t>(codec->width);
      format.height = static_cast<uint32_t>(codec->height);
      const auto rate = av_guess_frame_rate(input, stream, nullptr);
      format.frame_rate_num =
          static_cast<uint32_t>(rate.num > 0 ? rate.num : 30);
      format.frame_rate_den =
          static_cast<uint32_t>(rate.den > 0 ? rate.den : 1);
    } else {
      format.sample_rate = static_cast<uint32_t>(codec->sample_rate);
      format.channels = static_cast<uint16_t>(codec->ch_layout.nb_channels);
    }
    return format;
  };
  const auto video_format =
      make_format(video_index, sr::EncodedTrackKind::Video);
  const auto audio_format =
      make_format(audio_index, sr::EncodedTrackKind::Audio);
  sr::fedora::GstEnhancedRtmpSink sink(argv[2]);
  if (!sink.configure(video_format, audio_format)) {
    std::cerr << sink.last_error() << '\n';
    avformat_close_input(&input);
    return 4;
  }

  std::uint64_t sequence[2]{};
  AVPacket *packet = av_packet_alloc();
  const auto wall_start = std::chrono::steady_clock::now();
  int video_packets = 0;
  int audio_packets = 0;
  while (av_read_frame(input, packet) >= 0) {
    const int index = packet->stream_index;
    if (index == video_index || index == audio_index) {
      const bool is_video = index == video_index;
      auto *stream = input->streams[index];
      const auto clock = AVRational{1, 10'000'000};
      const auto convert = [&](int64_t value) {
        return value == AV_NOPTS_VALUE
                   ? int64_t{0}
                   : av_rescale_q(value, stream->time_base, clock);
      };
      const auto dts = std::max<int64_t>(0, convert(packet->dts));
      std::this_thread::sleep_until(wall_start +
                                    std::chrono::nanoseconds(dts * 100));
      sr::EncodedPacket encoded;
      encoded.kind =
          is_video ? sr::EncodedTrackKind::Video : sr::EncodedTrackKind::Audio;
      encoded.codec =
          is_video ? sr::EncodedCodec::H265 : sr::EncodedCodec::AacLc;
      encoded.pts_100ns = std::max<int64_t>(0, convert(packet->pts));
      encoded.dts_100ns = dts;
      encoded.duration_100ns = convert(packet->duration);
      if (encoded.duration_100ns <= 0)
        encoded.duration_100ns = is_video ? 333'333 : 213'333;
      encoded.keyframe = (packet->flags & AV_PKT_FLAG_KEY) != 0;
      encoded.sequence = sequence[is_video ? 0 : 1]++;
      encoded.payload = copy_bytes(packet->data, packet->size);
      auto result = sink.submit(encoded);
      while (result == sr::EncodedSinkResult::Backpressure) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        result = sink.submit(encoded);
      }
      if (result != sr::EncodedSinkResult::Accepted) {
        std::cerr << "submit failed: " << sink.last_error() << '\n';
        sink.abort();
        av_packet_free(&packet);
        avformat_close_input(&input);
        return 5;
      }
      if (is_video)
        ++video_packets;
      else
        ++audio_packets;
    }
    av_packet_unref(packet);
  }
  av_packet_free(&packet);
  avformat_close_input(&input);
  if (!sink.finalize()) {
    std::cerr << sink.last_error() << '\n';
    return 6;
  }
  std::cout << "submitted HEVC=" << video_packets << " AAC=" << audio_packets
            << " via eflvmux/rtmp2sink\n";
  return video_packets >= 75 && audio_packets >= 120 ? 0 : 7;
}
