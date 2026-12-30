extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/mathematics.h>
}
#include "streaming/ffmpeg_flv_sink.h"
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

int main(int argc, char **argv) {
  if (argc != 3) {
    std::cerr << "usage: ffmpeg_rtmp_roundtrip INPUT.mp4 "
                 "rtmp://127.0.0.1:PORT/live/test\n";
    return 1;
  }
  const std::string input_path = argv[1];
  const std::string output_url = argv[2];
  AVFormatContext *in = nullptr;
  if (avformat_open_input(&in, input_path.c_str(), nullptr, nullptr) < 0 ||
      avformat_find_stream_info(in, nullptr) < 0)
    return 2;
  int vi = -1, ai = -1;
  for (unsigned i = 0; i < in->nb_streams; ++i) {
    auto *p = in->streams[i]->codecpar;
    if (p->codec_id == AV_CODEC_ID_H264)
      vi = static_cast<int>(i);
    if (p->codec_id == AV_CODEC_ID_AAC)
      ai = static_cast<int>(i);
  }
  if (vi < 0 || ai < 0)
    return 3;
  auto format_for = [&](int index, sr::EncodedTrackKind kind) {
    auto *st = in->streams[index];
    auto *p = st->codecpar;
    sr::EncodedTrackFormat f;
    f.kind = kind;
    f.codec = kind == sr::EncodedTrackKind::Video ? sr::EncodedCodec::H264
                                                  : sr::EncodedCodec::AacLc;
    f.framing = kind == sr::EncodedTrackKind::Video
                    ? sr::EncodedFraming::H264Avcc
                    : sr::EncodedFraming::AacRaw;
    if (p->extradata && p->extradata_size > 0) {
      auto v = std::make_shared<std::vector<std::byte>>(p->extradata_size);
      std::copy_n(reinterpret_cast<const std::byte *>(p->extradata),
                  p->extradata_size, v->begin());
      f.codec_data = v;
    }
    if (kind == sr::EncodedTrackKind::Video) {
      f.width = p->width;
      f.height = p->height;
      f.frame_rate_num = 30;
      f.frame_rate_den = 1;
    } else {
      f.sample_rate = p->sample_rate;
      f.channels = static_cast<uint16_t>(p->ch_layout.nb_channels);
    }
    return f;
  };
  auto vf = format_for(vi, sr::EncodedTrackKind::Video),
       af = format_for(ai, sr::EncodedTrackKind::Audio);
  sr::FfmpegFlvSinkOptions opts;
  opts.startup_timeout = std::chrono::seconds(5);
  opts.network_io_timeout = std::chrono::seconds(5);
  sr::FfmpegFlvSink sink(output_url, opts);
  if (!sink.configure(vf, af)) {
    std::cerr << sink.last_error() << "\n";
    return 4;
  }
  uint64_t seq[2] = {0, 0};
  AVPacket *pkt = av_packet_alloc();
  int sent = 0;
  const auto wall_start = std::chrono::steady_clock::now();
  while (av_read_frame(in, pkt) >= 0) {
    const int idx = pkt->stream_index;
    if (idx == vi || idx == ai) {
      const auto kind =
          idx == vi ? sr::EncodedTrackKind::Video : sr::EncodedTrackKind::Audio;
      auto *st = in->streams[idx];
      const AVRational clock{1, 10000000};
      auto cvt = [&](int64_t x) {
        return x == AV_NOPTS_VALUE ? int64_t{0}
                                   : av_rescale_q(x, st->time_base, clock);
      };
      const auto target =
          wall_start +
          std::chrono::nanoseconds(std::max<int64_t>(0, cvt(pkt->dts)) * 100);
      std::this_thread::sleep_until(target);
      auto duration = cvt(pkt->duration);
      if (duration <= 0)
        duration = kind == sr::EncodedTrackKind::Video ? 333333 : 213333;
      auto data = std::make_shared<std::vector<std::byte>>(pkt->size);
      std::copy_n(reinterpret_cast<const std::byte *>(pkt->data), pkt->size,
                  data->begin());
      sr::EncodedPacket ep;
      ep.kind = kind;
      ep.codec = kind == sr::EncodedTrackKind::Video ? sr::EncodedCodec::H264
                                                     : sr::EncodedCodec::AacLc;
      ep.pts_100ns = std::max<int64_t>(0, cvt(pkt->pts));
      ep.dts_100ns = std::max<int64_t>(0, cvt(pkt->dts));
      ep.duration_100ns = duration;
      ep.keyframe = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
      ep.sequence = seq[kind == sr::EncodedTrackKind::Video ? 0 : 1]++;
      ep.payload = data;
      auto r = sink.submit(ep);
      while (r == sr::EncodedSinkResult::Backpressure) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        r = sink.submit(ep);
      }
      if (r != sr::EncodedSinkResult::Accepted) {
        std::cerr << "submit failed: " << sink.last_error() << "\n";
        return 5;
      }
      ++sent;
    }
    av_packet_unref(pkt);
  }
  av_packet_free(&pkt);
  avformat_close_input(&in);
  if (!sink.finalize()) {
    std::cerr << sink.last_error() << "\n";
    return 6;
  }
  auto s = sink.snapshot();
  std::cout << "sent=" << sent << " muxed_video=" << s.video.muxed
            << " muxed_audio=" << s.audio.muxed
            << " clean=" << s.transport_finalized_cleanly() << "\n";
  return s.transport_finalized_cleanly() ? 0 : 7;
}
