#include "streaming/ffmpeg_flv_sink.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/time.h>
}

namespace sr {
namespace {

constexpr AVRational kMediaTimeBase{1, 10'000'000};
constexpr auto kOpenTimeout = std::chrono::seconds(20);
constexpr auto kWriteTimeout = std::chrono::seconds(10);
constexpr auto kFinalizeTimeout = std::chrono::seconds(10);
constexpr std::size_t kMaxQueuedPackets = 2048;

std::string ffmpeg_error(int error) {
    char buffer[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(error, buffer, sizeof(buffer));
    return buffer;
}

bool copy_extradata(AVCodecParameters* parameters,
                    const std::shared_ptr<const std::vector<std::byte>>& data) {
    if (!data || data->empty() ||
        data->size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return false;
    }
    auto* copy = static_cast<uint8_t*>(av_mallocz(data->size() + AV_INPUT_BUFFER_PADDING_SIZE));
    if (!copy) return false;
    std::memcpy(copy, data->data(), data->size());
    parameters->extradata = copy;
    parameters->extradata_size = static_cast<int>(data->size());
    return true;
}

} // namespace

struct FfmpegFlvSink::Impl {
    struct InterruptState {
        std::atomic<bool> cancelled{false};
        std::chrono::steady_clock::time_point deadline{};
    };

    std::string url;
    std::size_t queue_limit;
    mutable std::mutex mutex;
    std::mutex join_mutex;
    std::condition_variable changed;
    std::deque<EncodedPacket> queue;
    std::size_t queued_bytes = 0;
    bool in_flight = false;
    EncodedTrackFormat video_format;
    EncodedTrackFormat audio_format;
    std::thread worker;
    bool configured = false;
    bool open_done = false;
    bool open_ok = false;
    bool finalizing = false;
    bool aborted = false;
    bool finished = false;
    bool failed = false;
    bool saw_video_keyframe = false;
    std::string error;
    InterruptState interrupt;
    AVFormatContext* format = nullptr;
    AVStream* video_stream = nullptr;
    AVStream* audio_stream = nullptr;

    Impl(std::string output, std::size_t limit)
        : url(std::move(output)), queue_limit(limit) {}

    ~Impl() {
        close_format();
        clear_url();
    }

    void clear_url() noexcept {
        volatile char* bytes = url.empty() ? nullptr : url.data();
        for (std::size_t i = 0; i < url.size(); ++i) bytes[i] = 0;
        url.clear();
    }

    static int should_interrupt(void* opaque) {
        const auto* state = static_cast<const InterruptState*>(opaque);
        return state->cancelled.load(std::memory_order_relaxed) ||
               (state->deadline != std::chrono::steady_clock::time_point{} &&
                std::chrono::steady_clock::now() >= state->deadline);
    }

    void set_error_locked(std::string message) {
        failed = true;
        if (error.empty()) error = std::move(message);
    }

    bool setup_format(const EncodedTrackFormat& video,
                      const EncodedTrackFormat& audio) {
        int result = avformat_alloc_output_context2(&format, nullptr, "flv", url.c_str());
        if (result < 0 || !format) {
            std::lock_guard lock(mutex);
            set_error_locked(result < 0 ? "allocate FLV output: " + ffmpeg_error(result)
                                        : "allocate FLV output returned no context");
            return false;
        }
        format->interrupt_callback = {&Impl::should_interrupt, &interrupt};
        // Do not let av_interleaved_write_frame hold video indefinitely when
        // the audio source starts late or is absent.
        format->max_interleave_delta = 500'000;

        video_stream = avformat_new_stream(format, nullptr);
        audio_stream = avformat_new_stream(format, nullptr);
        if (!video_stream || !audio_stream) {
            std::lock_guard lock(mutex);
            set_error_locked("allocate FLV streams failed");
            return false;
        }

        auto* video_parameters = video_stream->codecpar;
        video_parameters->codec_type = AVMEDIA_TYPE_VIDEO;
        video_parameters->codec_id = AV_CODEC_ID_H264;
        video_parameters->width = static_cast<int>(video.width);
        video_parameters->height = static_cast<int>(video.height);
        video_stream->time_base = kMediaTimeBase;
        video_stream->avg_frame_rate = {
            static_cast<int>(video.frame_rate_num),
            static_cast<int>(video.frame_rate_den)};
        if (!copy_extradata(video_parameters, video.codec_data)) {
            std::lock_guard lock(mutex);
            set_error_locked("copy H.264 AVCC configuration failed");
            return false;
        }

        auto* audio_parameters = audio_stream->codecpar;
        audio_parameters->codec_type = AVMEDIA_TYPE_AUDIO;
        audio_parameters->codec_id = AV_CODEC_ID_AAC;
        audio_parameters->sample_rate = static_cast<int>(audio.sample_rate);
        av_channel_layout_default(&audio_parameters->ch_layout, audio.channels);
        audio_stream->time_base = kMediaTimeBase;
        if (!copy_extradata(audio_parameters, audio.codec_data)) {
            std::lock_guard lock(mutex);
            set_error_locked("copy AAC-LC AudioSpecificConfig failed");
            return false;
        }

        if (!(format->oformat->flags & AVFMT_NOFILE)) {
            AVDictionary* options = nullptr;
            av_dict_set(&options, "rw_timeout", "10000000", 0);
            if (url.rfind("rtmps://", 0) == 0)
                av_dict_set(&options, "tls_verify", "1", 0);
            interrupt.deadline = std::chrono::steady_clock::now() + kOpenTimeout;
            result = avio_open2(&format->pb, url.c_str(), AVIO_FLAG_WRITE,
                                &format->interrupt_callback, &options);
            av_dict_free(&options);
            interrupt.deadline = {};
            if (result < 0) {
                std::lock_guard lock(mutex);
                set_error_locked("open output transport: " + ffmpeg_error(result));
                return false;
            }
        }

        result = avformat_write_header(format, nullptr);
        if (result < 0) {
            std::lock_guard lock(mutex);
            set_error_locked("write FLV header: " + ffmpeg_error(result));
            return false;
        }
        return true;
    }

    bool write_packet(const EncodedPacket& source) {
        AVPacket* packet = av_packet_alloc();
        if (!packet) {
            std::lock_guard lock(mutex);
            set_error_locked("allocate FFmpeg packet failed");
            return false;
        }
        if (source.payload->size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()) ||
            av_new_packet(packet, static_cast<int>(source.payload->size())) < 0) {
            av_packet_free(&packet);
            std::lock_guard lock(mutex);
            set_error_locked("allocate FFmpeg packet payload failed");
            return false;
        }
        std::memcpy(packet->data, source.payload->data(), source.payload->size());
        AVStream* output_stream = source.kind == EncodedTrackKind::Video
                                      ? video_stream
                                      : audio_stream;
        packet->stream_index = output_stream->index;
        const AVRational source_time_base = kMediaTimeBase;
        packet->pts = av_rescale_q(source.pts_100ns, source_time_base,
                                   output_stream->time_base);
        packet->dts = av_rescale_q(source.dts_100ns, source_time_base,
                                   output_stream->time_base);
        packet->duration = av_rescale_q(source.duration_100ns, source_time_base,
                                        output_stream->time_base);
        packet->pos = -1;
        if (source.keyframe) packet->flags |= AV_PKT_FLAG_KEY;
        interrupt.deadline = std::chrono::steady_clock::now() + kWriteTimeout;
        const int result = av_interleaved_write_frame(format, packet);
        interrupt.deadline = {};
        av_packet_free(&packet);
        if (result < 0) {
            std::lock_guard lock(mutex);
            set_error_locked("write encoded packet: " + ffmpeg_error(result));
            return false;
        }
        return true;
    }

    void close_format() noexcept {
        if (!format) return;
        if (format->pb && !(format->oformat->flags & AVFMT_NOFILE)) {
            avio_closep(&format->pb);
        }
        avformat_free_context(format);
        format = nullptr;
        video_stream = nullptr;
        audio_stream = nullptr;
    }

    void run(EncodedTrackFormat video, EncodedTrackFormat audio) {
        const bool opened = setup_format(video, audio);
        {
            std::lock_guard lock(mutex);
            open_ok = opened;
            open_done = true;
            if (!opened) finished = true;
        }
        changed.notify_all();
        if (!opened) {
            close_format();
            return;
        }

        for (;;) {
            EncodedPacket packet;
            bool have_packet = false;
            bool finish = false;
            {
                std::unique_lock lock(mutex);
                changed.wait(lock, [&] {
                    return aborted || !queue.empty() || finalizing;
                });
                if (aborted) {
                    interrupt.cancelled.store(true, std::memory_order_relaxed);
                    queue.clear();
                    queued_bytes = 0;
                    finish = true;
                } else if (!queue.empty()) {
                    packet = std::move(queue.front());
                    queue.pop_front();
                    in_flight = true;
                    have_packet = true;
                } else if (finalizing) {
                    finish = true;
                }
            }
            const bool packet_written = !have_packet || write_packet(packet);
            if (have_packet) {
                std::lock_guard lock(mutex);
                const auto packet_bytes = static_cast<std::size_t>(
                    packet.allocated_payload_bytes());
                queued_bytes = queued_bytes >= packet_bytes ? queued_bytes - packet_bytes : 0;
                in_flight = false;
                if (!packet_written) {
                    queue.clear();
                    queued_bytes = 0;
                    finalizing = true;
                    interrupt.cancelled.store(true, std::memory_order_relaxed);
                }
            }
            if (finish) break;
        }

        bool write_trailer = false;
        {
            std::lock_guard lock(mutex);
            write_trailer = !aborted && !failed;
        }
        if (write_trailer) {
            interrupt.deadline = std::chrono::steady_clock::now() + kFinalizeTimeout;
            const int result = av_write_trailer(format);
            interrupt.deadline = {};
            if (result < 0) {
                std::lock_guard lock(mutex);
                set_error_locked("finalize FLV output: " + ffmpeg_error(result));
            }
        }
        close_format();
        {
            std::lock_guard lock(mutex);
            finished = true;
        }
        changed.notify_all();
    }
};

FfmpegFlvSink::FfmpegFlvSink(std::string output_url, std::size_t max_queued_bytes)
    : impl_(std::make_unique<Impl>(std::move(output_url), max_queued_bytes)) {}

FfmpegFlvSink::~FfmpegFlvSink() { abort(); }

bool FfmpegFlvSink::supports(const EncodedTrackFormat& video,
                             const EncodedTrackFormat& audio) noexcept {
    return video.is_valid() && audio.is_valid() &&
           video.kind == EncodedTrackKind::Video &&
           video.codec == EncodedCodec::H264 &&
           video.framing == EncodedFraming::H264Avcc && video.codec_data &&
           audio.kind == EncodedTrackKind::Audio &&
           audio.codec == EncodedCodec::AacLc &&
           audio.framing == EncodedFraming::AacRaw && audio.codec_data &&
           video.width <= static_cast<uint32_t>((std::numeric_limits<int>::max)()) &&
           video.height <= static_cast<uint32_t>((std::numeric_limits<int>::max)()) &&
           video.frame_rate_num <= static_cast<uint32_t>((std::numeric_limits<int>::max)()) &&
           video.frame_rate_den <= static_cast<uint32_t>((std::numeric_limits<int>::max)()) &&
           audio.sample_rate <= static_cast<uint32_t>((std::numeric_limits<int>::max)()) &&
           audio.channels <= 64;
}

bool FfmpegFlvSink::configure(const EncodedTrackFormat& video,
                              const EncodedTrackFormat& audio) {
    if (!supports(video, audio) || impl_->url.empty() || impl_->queue_limit == 0) return false;
    std::unique_lock lock(impl_->mutex);
    if (impl_->configured || impl_->worker.joinable()) return false;
    impl_->configured = true;
    impl_->video_format = video;
    impl_->audio_format = audio;
    impl_->worker = std::thread([impl = impl_.get(), video, audio] {
        impl->run(video, audio);
    });
    const bool signaled = impl_->changed.wait_for(lock, kOpenTimeout + std::chrono::seconds(2), [&] {
        return impl_->open_done;
    });
    if (!signaled) {
        impl_->interrupt.cancelled.store(true, std::memory_order_relaxed);
        impl_->aborted = true;
        lock.unlock();
        impl_->changed.notify_all();
        std::lock_guard join_lock(impl_->join_mutex);
        if (impl_->worker.joinable()) impl_->worker.join();
        impl_->clear_url();
        return false;
    }
    impl_->clear_url();
    return impl_->open_ok;
}

EncodedSinkResult FfmpegFlvSink::submit(const EncodedPacket& packet) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->configured || !impl_->open_ok || impl_->finished || impl_->finalizing ||
        impl_->failed || impl_->aborted) {
        return EncodedSinkResult::Failed;
    }
    const auto& format = packet.kind == EncodedTrackKind::Video
                             ? impl_->video_format
                             : impl_->audio_format;
    if (!format.accepts(packet)) {
        impl_->set_error_locked("packet does not match the configured encoded track");
        return EncodedSinkResult::Failed;
    }
    const auto packet_bytes = static_cast<std::size_t>(packet.allocated_payload_bytes());
    if (packet_bytes > impl_->queue_limit) {
        impl_->set_error_locked("encoded packet exceeds the sink byte budget");
        return EncodedSinkResult::Failed;
    }
    const bool starting_keyframe =
        packet.kind == EncodedTrackKind::Video && !impl_->saw_video_keyframe;
    if (starting_keyframe) {
        if (!packet.keyframe) {
            impl_->set_error_locked("video sink must begin at an H.264 keyframe");
            return EncodedSinkResult::Failed;
        }
    }
    if (impl_->queue.size() + (impl_->in_flight ? 1U : 0U) >= kMaxQueuedPackets ||
        impl_->queued_bytes > impl_->queue_limit - packet_bytes) {
        return EncodedSinkResult::Backpressure;
    }
    impl_->queued_bytes += packet_bytes;
    impl_->queue.push_back(packet);
    if (starting_keyframe) impl_->saw_video_keyframe = true;
    impl_->changed.notify_one();
    return EncodedSinkResult::Accepted;
}

bool FfmpegFlvSink::finalize() {
    if (!impl_) return false;
    {
        std::lock_guard lock(impl_->mutex);
        if (!impl_->configured || impl_->aborted) return false;
        if (!impl_->saw_video_keyframe) {
            impl_->set_error_locked("stream ended before the first H.264 keyframe");
            impl_->aborted = true;
            impl_->interrupt.cancelled.store(true, std::memory_order_relaxed);
            impl_->queue.clear();
            impl_->queued_bytes = 0;
        }
        impl_->finalizing = true;
    }
    impl_->changed.notify_all();
    {
        std::unique_lock lock(impl_->mutex);
        if (!impl_->changed.wait_for(lock, kFinalizeTimeout, [&] { return impl_->finished; })) {
            impl_->set_error_locked("stream finalization exceeded its 10-second deadline");
            impl_->aborted = true;
            impl_->interrupt.cancelled.store(true, std::memory_order_relaxed);
            impl_->queue.clear();
            impl_->queued_bytes = 0;
        }
    }
    impl_->changed.notify_all();
    {
        std::lock_guard join_lock(impl_->join_mutex);
        if (impl_->worker.joinable()) impl_->worker.join();
    }
    std::lock_guard lock(impl_->mutex);
    return impl_->finished && !impl_->failed && !impl_->aborted;
}

void FfmpegFlvSink::abort() noexcept {
    if (!impl_) return;
    {
        std::lock_guard lock(impl_->mutex);
        impl_->aborted = true;
        impl_->interrupt.cancelled.store(true, std::memory_order_relaxed);
        impl_->queue.clear();
        impl_->queued_bytes = 0;
    }
    impl_->changed.notify_all();
    {
        std::lock_guard join_lock(impl_->join_mutex);
        if (impl_->worker.joinable()) impl_->worker.join();
    }
    impl_->clear_url();
}

std::string FfmpegFlvSink::last_error() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->error;
}

} // namespace sr
