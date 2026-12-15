#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "streaming/ffmpeg_flv_sink.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
}

namespace {

constexpr AVRational kRecorderTimeBase{1, 10'000'000};

std::shared_ptr<const std::vector<std::byte>> copy_extra_data(
    const AVCodecParameters* parameters) {
    if (!parameters->extradata || parameters->extradata_size <= 0) return {};
    auto bytes = std::make_shared<std::vector<std::byte>>(
        static_cast<std::size_t>(parameters->extradata_size));
    std::memcpy(bytes->data(), parameters->extradata, bytes->size());
    return bytes;
}

int64_t to_recorder_time(int64_t value, AVRational time_base) {
    if (value == AV_NOPTS_VALUE) return AV_NOPTS_VALUE;
    return av_rescale_q_rnd(value, time_base, kRecorderTimeBase,
                            static_cast<AVRounding>(AV_ROUND_NEAR_INF |
                                                    AV_ROUND_PASS_MINMAX));
}

} // namespace

int main(int argc, char** argv) {
    using namespace sr;
    const bool pace_realtime = argc >= 4 && std::string(argv[3]) == "--pace-realtime";
    const bool disable_reconnect = argc == 5 && std::string(argv[4]) == "--no-reconnect";
    const bool valid_arguments = argc == 3 ||
        (argc == 4 && pace_realtime) ||
        (argc == 5 && pace_realtime && disable_reconnect);
    if (!valid_arguments) {
        std::cerr << "usage: ffmpeg_packet_passthrough_probe <input-h264-aac.mp4> "
                     "<output.flv-or-rtmps-url> [--pace-realtime [--no-reconnect]]\n";
        return 2;
    }

    AVFormatContext* input = nullptr;
    int result = avformat_open_input(&input, argv[1], nullptr, nullptr);
    if (result < 0) {
        std::cerr << "open input failed: " << result << '\n';
        return 3;
    }
    result = avformat_find_stream_info(input, nullptr);
    if (result < 0) {
        std::cerr << "read input stream info failed: " << result << '\n';
        avformat_close_input(&input);
        return 4;
    }

    int video_index = -1;
    int audio_index = -1;
    for (unsigned i = 0; i < input->nb_streams; ++i) {
        const auto* parameters = input->streams[i]->codecpar;
        if (parameters->codec_type == AVMEDIA_TYPE_VIDEO &&
            parameters->codec_id == AV_CODEC_ID_H264) {
            video_index = static_cast<int>(i);
        } else if (parameters->codec_type == AVMEDIA_TYPE_AUDIO &&
                   parameters->codec_id == AV_CODEC_ID_AAC) {
            audio_index = static_cast<int>(i);
        }
    }
    if (video_index < 0 || audio_index < 0) {
        std::cerr << "input must contain H.264 video and AAC audio\n";
        avformat_close_input(&input);
        return 5;
    }

    const auto* video_parameters = input->streams[video_index]->codecpar;
    const auto* audio_parameters = input->streams[audio_index]->codecpar;
    const auto* video_rate = &input->streams[video_index]->avg_frame_rate;
    if (video_rate->num == 0 || video_rate->den == 0) {
        video_rate = &input->streams[video_index]->r_frame_rate;
    }
    EncodedTrackFormat video;
    video.kind = EncodedTrackKind::Video;
    video.codec = EncodedCodec::H264;
    video.framing = EncodedFraming::H264Avcc;
    video.codec_data = copy_extra_data(video_parameters);
    video.width = static_cast<uint32_t>(video_parameters->width);
    video.height = static_cast<uint32_t>(video_parameters->height);
    video.frame_rate_num = static_cast<uint32_t>(std::max(video_rate->num, 0));
    video.frame_rate_den = static_cast<uint32_t>(std::max(video_rate->den, 0));

    EncodedTrackFormat audio;
    audio.kind = EncodedTrackKind::Audio;
    audio.codec = EncodedCodec::AacLc;
    audio.framing = EncodedFraming::AacRaw;
    audio.codec_data = copy_extra_data(audio_parameters);
    audio.sample_rate = static_cast<uint32_t>(std::max(audio_parameters->sample_rate, 0));
    audio.channels = static_cast<uint16_t>(std::clamp(
        audio_parameters->ch_layout.nb_channels, 0, 65'535));

    FfmpegFlvSinkOptions sink_options;
    if (disable_reconnect) sink_options.max_reconnect_attempts = 0;
    FfmpegFlvSink sink(argv[2], sink_options);
    if (!sink.configure(video, audio)) {
        std::cerr << "configure output failed: " << sink.last_error() << '\n';
        avformat_close_input(&input);
        return 6;
    }

    uint64_t video_packets = 0;
    uint64_t audio_packets = 0;
    int64_t realtime_origin_dts = AV_NOPTS_VALUE;
    int64_t timeline_shift_100ns = AV_NOPTS_VALUE;
    const auto realtime_origin = std::chrono::steady_clock::now();
    AVPacket* packet = av_packet_alloc();
    if (!packet) {
        sink.abort();
        avformat_close_input(&input);
        return 7;
    }
    while ((result = av_read_frame(input, packet)) >= 0) {
        if (packet->stream_index != video_index && packet->stream_index != audio_index) {
            av_packet_unref(packet);
            continue;
        }
        const auto kind = packet->stream_index == video_index
                              ? EncodedTrackKind::Video
                              : EncodedTrackKind::Audio;
        const auto time_base = input->streams[packet->stream_index]->time_base;
        int64_t pts = to_recorder_time(packet->pts, time_base);
        int64_t dts = to_recorder_time(packet->dts, time_base);
        int64_t duration = to_recorder_time(packet->duration, time_base);
        if (pts == AV_NOPTS_VALUE || dts == AV_NOPTS_VALUE || duration <= 0 ||
            packet->size <= 0) {
            std::cerr << "input packet has missing/invalid timing\n";
            av_packet_free(&packet);
            sink.abort();
            avformat_close_input(&input);
            return 8;
        }
        // AAC encoders commonly emit a priming packet before media time zero.
        // The sink contract requires nonnegative timestamps, so shift the whole
        // packet timeline once, preserving all inter-track offsets and gaps.
        if (timeline_shift_100ns == AV_NOPTS_VALUE) {
            const int64_t earliest = (std::min)(pts, dts);
            timeline_shift_100ns = earliest < 0 ? -earliest : 0;
        }
        if (pts < -timeline_shift_100ns || dts < -timeline_shift_100ns) {
            std::cerr << "packet timestamp precedes the normalized common media origin\n";
            av_packet_free(&packet);
            sink.abort();
            avformat_close_input(&input);
            return 8;
        }
        pts += timeline_shift_100ns;
        dts += timeline_shift_100ns;
        if (pace_realtime) {
            if (realtime_origin_dts == AV_NOPTS_VALUE) realtime_origin_dts = dts;
            const int64_t relative_dts = (std::max)(int64_t{0}, dts - realtime_origin_dts);
            std::this_thread::sleep_until(realtime_origin +
                std::chrono::nanoseconds(relative_dts * 100));
        }

        auto payload = std::make_shared<std::vector<std::byte>>(
            static_cast<std::size_t>(packet->size));
        std::memcpy(payload->data(), packet->data, payload->size());
        EncodedPacket encoded;
        encoded.kind = kind;
        encoded.codec = kind == EncodedTrackKind::Video
                            ? EncodedCodec::H264
                            : EncodedCodec::AacLc;
        encoded.pts_100ns = pts;
        encoded.dts_100ns = dts;
        encoded.duration_100ns = duration;
        encoded.keyframe = (packet->flags & AV_PKT_FLAG_KEY) != 0;
        encoded.sequence = kind == EncodedTrackKind::Video ? video_packets : audio_packets;
        encoded.payload = std::move(payload);
        const auto submitted = sink.submit(encoded);
        if (submitted != EncodedSinkResult::Accepted) {
            sink.abort();
            const auto accounting = sink.snapshot();
            std::cerr << "packet submit failed: " << static_cast<int>(submitted)
                      << " " << sink.last_error()
                      << " video_accepted=" << accounting.video.accepted
                      << " video_muxed=" << accounting.video.muxed
                      << " video_abandoned=" << accounting.video.abandoned
                      << " audio_accepted=" << accounting.audio.accepted
                      << " audio_muxed=" << accounting.audio.muxed
                      << " audio_abandoned=" << accounting.audio.abandoned
                      << " accounting_reconciles=" << accounting.reconciles() << '\n';
            av_packet_free(&packet);
            avformat_close_input(&input);
            return 9;
        }
        if (kind == EncodedTrackKind::Video) ++video_packets;
        else ++audio_packets;
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&input);
    if (result != AVERROR_EOF) {
        std::cerr << "input packet read failed: " << result << '\n';
        sink.abort();
        return 10;
    }
    if (!sink.finalize()) {
        const auto accounting = sink.snapshot();
        std::cerr << "finalize failed: " << sink.last_error()
                  << " video_accepted=" << accounting.video.accepted
                  << " video_muxed=" << accounting.video.muxed
                  << " video_abandoned=" << accounting.video.abandoned
                  << " audio_accepted=" << accounting.audio.accepted
                  << " audio_muxed=" << accounting.audio.muxed
                  << " audio_abandoned=" << accounting.audio.abandoned
                  << " accounting_reconciles=" << accounting.reconciles() << '\n';
        return 11;
    }
    const auto accounting = sink.snapshot();
    std::cout << "remuxed H.264 packets=" << video_packets
              << " AAC packets=" << audio_packets << " without re-encoding"
              << " reconnect_attempts=" << accounting.reconnect_attempts
              << " reconnect_successes=" << accounting.reconnect_successes
              << " video_accepted=" << accounting.video.accepted
              << " video_muxed=" << accounting.video.muxed
              << " video_abandoned=" << accounting.video.abandoned
              << " audio_accepted=" << accounting.audio.accepted
              << " audio_muxed=" << accounting.audio.muxed
              << " audio_abandoned=" << accounting.audio.abandoned
              << " accounting_reconciles=" << accounting.reconciles() << '\n';
    return 0;
}
