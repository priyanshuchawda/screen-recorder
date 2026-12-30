#include "streaming/ffmpeg_flv_sink.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <system_error>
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
constexpr auto kMinimumTimeout = std::chrono::milliseconds(1);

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
        std::atomic<int64_t> operation_deadline_ns{0};
        std::atomic<int64_t> overall_deadline_ns{0};

        static int64_t now_ns() noexcept {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        static int64_t deadline_after(std::chrono::steady_clock::duration duration) noexcept {
            const int64_t now = now_ns();
            const int64_t delta = std::chrono::duration_cast<std::chrono::nanoseconds>(
                duration).count();
            return delta > 0 && now > (std::numeric_limits<int64_t>::max)() - delta
                ? (std::numeric_limits<int64_t>::max)() : now + delta;
        }
    };

    std::string url;
    std::mutex url_mutex;
    FfmpegFlvSinkOptions options;
    mutable std::mutex mutex;
    std::mutex join_mutex;
    std::condition_variable changed;
    std::deque<EncodedPacket> queue;
    std::size_t pending_bytes = 0;
    std::size_t pending_bytes_high_watermark = 0;
    std::size_t pending_packets_high_watermark = 0;
    EncodedSinkTrackSnapshot video_packets;
    EncodedSinkTrackSnapshot audio_packets;
    bool has_in_flight = false;
    std::uint64_t in_flight_time_ns = 0;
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
    bool reconnecting = false;
    bool recovery_waiting_for_keyframe = false;
    uint64_t reconnect_attempts = 0;
    uint64_t reconnect_successes = 0;
    std::string error;
    InterruptState interrupt;
    AVFormatContext* format = nullptr;
    AVStream* video_stream = nullptr;
    AVStream* audio_stream = nullptr;
    int last_ffmpeg_error = 0; // worker-thread-only recovery classification

    Impl(std::string output, FfmpegFlvSinkOptions sink_options)
        : url(std::move(output)), options(std::move(sink_options)) {
        options.startup_timeout = (std::max)(options.startup_timeout, kMinimumTimeout);
        options.network_io_timeout = (std::max)(options.network_io_timeout, kMinimumTimeout);
        options.finalize_timeout = (std::max)(options.finalize_timeout, kMinimumTimeout);
        options.cancellation_grace = (std::max)(options.cancellation_grace,
                                                 std::chrono::milliseconds(0));
        options.max_queued_packets = (std::max)(options.max_queued_packets, std::size_t{1});
        options.reconnect_initial_delay = (std::max)(options.reconnect_initial_delay,
                                                       std::chrono::milliseconds(1));
        options.reconnect_max_delay = (std::max)(options.reconnect_max_delay,
                                                   options.reconnect_initial_delay);
    }

    ~Impl() {
        close_format();
        clear_url();
    }

    void clear_url() noexcept {
        std::lock_guard lock(url_mutex);
        volatile char* bytes = url.empty() ? nullptr : url.data();
        for (std::size_t i = 0; i < url.size(); ++i) bytes[i] = 0;
        url.clear();
    }

    static int should_interrupt(void* opaque) {
        const auto* state = static_cast<const InterruptState*>(opaque);
        if (state->cancelled.load(std::memory_order_relaxed)) return 1;
        const int64_t now = InterruptState::now_ns();
        const int64_t operation = state->operation_deadline_ns.load(std::memory_order_relaxed);
        const int64_t overall = state->overall_deadline_ns.load(std::memory_order_relaxed);
        return (operation != 0 && now >= operation) || (overall != 0 && now >= overall);
    }

    void set_error_locked(std::string message, bool terminal = true) {
        if (terminal) failed = true;
        if (error.empty()) error = std::move(message);
    }

    static bool is_recoverable_ffmpeg_error(int code) noexcept {
        switch (code) {
        case 0:
        case AVERROR(EINVAL):
        case AVERROR(ENOMEM):
        case AVERROR(ENOSYS):
        case AVERROR_EOF:
        case AVERROR_EXIT:
        case AVERROR_PATCHWELCOME:
            return false;
        default:
            return true;
        }
    }

    EncodedSinkTrackSnapshot& stats_for(EncodedTrackKind kind) noexcept {
        return kind == EncodedTrackKind::Video ? video_packets : audio_packets;
    }

    void abandon_queued_locked() noexcept {
        std::size_t abandoned_bytes = 0;
        for (const auto& packet : queue) {
            auto& stats = stats_for(packet.kind);
            if (stats.queued > 0) --stats.queued;
            ++stats.abandoned;
            const auto packet_bytes = static_cast<std::size_t>(
                packet.allocated_payload_bytes());
            abandoned_bytes = abandoned_bytes <=
                    (std::numeric_limits<std::size_t>::max)() - packet_bytes
                ? abandoned_bytes + packet_bytes
                : (std::numeric_limits<std::size_t>::max)();
        }
        queue.clear();
        pending_bytes = pending_bytes >= abandoned_bytes
            ? pending_bytes - abandoned_bytes : (has_in_flight ? pending_bytes : 0);
    }

    bool setup_format(const EncodedTrackFormat& video,
                      const EncodedTrackFormat& audio) {
        last_ffmpeg_error = 0;
        int result = avformat_alloc_output_context2(&format, nullptr, "flv", url.c_str());
        if (result < 0 || !format) {
            last_ffmpeg_error = result < 0 ? result : AVERROR(EINVAL);
            std::lock_guard lock(mutex);
            set_error_locked(result < 0 ? "allocate FLV output: " + ffmpeg_error(result)
                                        : "allocate FLV output returned no context", false);
            return false;
        }
        format->interrupt_callback = {&Impl::should_interrupt, &interrupt};
        // Do not let av_interleaved_write_frame hold video indefinitely when
        // the audio source starts late or is absent.
        format->max_interleave_delta = 500'000;

        video_stream = avformat_new_stream(format, nullptr);
        audio_stream = avformat_new_stream(format, nullptr);
        if (!video_stream || !audio_stream) {
            last_ffmpeg_error = AVERROR(ENOMEM);
            std::lock_guard lock(mutex);
            set_error_locked("allocate FLV streams failed", false);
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
            last_ffmpeg_error = AVERROR(ENOMEM);
            std::lock_guard lock(mutex);
            set_error_locked("copy H.264 AVCC configuration failed", false);
            return false;
        }

        auto* audio_parameters = audio_stream->codecpar;
        audio_parameters->codec_type = AVMEDIA_TYPE_AUDIO;
        audio_parameters->codec_id = AV_CODEC_ID_AAC;
        audio_parameters->sample_rate = static_cast<int>(audio.sample_rate);
        av_channel_layout_default(&audio_parameters->ch_layout, audio.channels);
        audio_stream->time_base = kMediaTimeBase;
        if (!copy_extradata(audio_parameters, audio.codec_data)) {
            last_ffmpeg_error = AVERROR(ENOMEM);
            std::lock_guard lock(mutex);
            set_error_locked("copy AAC-LC AudioSpecificConfig failed", false);
            return false;
        }

        interrupt.overall_deadline_ns.store(
            InterruptState::deadline_after(options.startup_timeout), std::memory_order_relaxed);
        if (!(format->oformat->flags & AVFMT_NOFILE)) {
            AVDictionary* transport_options = nullptr;
            const auto io_timeout_us = std::chrono::duration_cast<std::chrono::microseconds>(
                options.network_io_timeout).count();
            result = av_dict_set_int(&transport_options, "rw_timeout", io_timeout_us, 0);
            if (result >= 0 && url.rfind("rtmps://", 0) == 0)
                result = av_dict_set(&transport_options, "tls_verify", "1", 0);
            if (result < 0) {
                last_ffmpeg_error = result;
                av_dict_free(&transport_options);
                interrupt.overall_deadline_ns.store(0, std::memory_order_relaxed);
                std::lock_guard lock(mutex);
                set_error_locked("configure output transport: " + ffmpeg_error(result), false);
                return false;
            }
            result = avio_open2(&format->pb, url.c_str(), AVIO_FLAG_WRITE,
                                &format->interrupt_callback, &transport_options);
            av_dict_free(&transport_options);
            if (result < 0) {
                last_ffmpeg_error = result;
                interrupt.overall_deadline_ns.store(0, std::memory_order_relaxed);
                std::lock_guard lock(mutex);
                set_error_locked("open output transport: " + ffmpeg_error(result), false);
                return false;
            }
        }

        result = avformat_write_header(format, nullptr);
        interrupt.overall_deadline_ns.store(0, std::memory_order_relaxed);
        if (result < 0) {
            last_ffmpeg_error = result;
            std::lock_guard lock(mutex);
            set_error_locked("write FLV header: " + ffmpeg_error(result), false);
            return false;
        }
        return true;
    }

    bool write_packet(const EncodedPacket& source, bool& recoverable) {
        recoverable = false;
        AVPacket* packet = av_packet_alloc();
        if (!packet) {
            last_ffmpeg_error = AVERROR(ENOMEM);
            std::lock_guard lock(mutex);
            set_error_locked("allocate FFmpeg packet failed", false);
            return false;
        }
        if (source.payload->size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
            last_ffmpeg_error = AVERROR(EINVAL);
            av_packet_free(&packet);
            std::lock_guard lock(mutex);
            set_error_locked("allocate FFmpeg packet payload failed", false);
            return false;
        }
        const int allocation_result = av_new_packet(packet,
            static_cast<int>(source.payload->size()));
        if (allocation_result < 0) {
            last_ffmpeg_error = allocation_result;
            av_packet_free(&packet);
            std::lock_guard lock(mutex);
            set_error_locked("allocate FFmpeg packet payload failed", false);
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
        interrupt.operation_deadline_ns.store(
            InterruptState::deadline_after(options.network_io_timeout), std::memory_order_relaxed);
        const int result = av_interleaved_write_frame(format, packet);
        interrupt.operation_deadline_ns.store(0, std::memory_order_relaxed);
        av_packet_free(&packet);
        if (result < 0) {
            last_ffmpeg_error = result;
            recoverable = is_recoverable_ffmpeg_error(result);
            std::lock_guard lock(mutex);
            set_error_locked("write encoded packet: " + ffmpeg_error(result), false);
            return false;
        }
        return true;
    }

    void close_format(bool terminal_error = true) noexcept {
        if (!format) return;
        if (format->pb && !(format->oformat->flags & AVFMT_NOFILE)) {
            const int result = avio_closep(&format->pb);
            if (result < 0) {
                std::lock_guard lock(mutex);
                set_error_locked("close output transport: " + ffmpeg_error(result), terminal_error);
            }
        }
        avformat_free_context(format);
        format = nullptr;
        video_stream = nullptr;
        audio_stream = nullptr;
    }

    bool queue_has_keyframe_locked() const noexcept {
        return std::any_of(queue.begin(), queue.end(), [](const EncodedPacket& packet) {
            return packet.kind == EncodedTrackKind::Video && packet.keyframe;
        });
    }

    bool restart_queue_at_keyframe_locked() noexcept {
        const auto keyframe = std::find_if(queue.begin(), queue.end(), [](const EncodedPacket& packet) {
            return packet.kind == EncodedTrackKind::Video && packet.keyframe;
        });
        if (keyframe == queue.end()) return false;
        const int64_t restart_pts = keyframe->pts_100ns;
        bool before_video_keyframe = true;
        for (auto it = queue.begin(); it != queue.end();) {
            if (it == keyframe) before_video_keyframe = false;
            bool drop = it->kind == EncodedTrackKind::Video && before_video_keyframe;
            if (it->kind == EncodedTrackKind::Audio && it->pts_100ns < restart_pts &&
                it->duration_100ns > 0 &&
                it->pts_100ns <= (std::numeric_limits<int64_t>::max)() - it->duration_100ns &&
                it->pts_100ns + it->duration_100ns > restart_pts) {
                // Keep the AAC access unit that straddles the first recovered
                // video keyframe so audio can resume without an extra gap.
                drop = false;
            } else if (it->kind == EncodedTrackKind::Audio &&
                       it->pts_100ns < restart_pts) {
                drop = true;
            }
            if (!drop) {
                ++it;
                continue;
            }
            auto& stats = stats_for(it->kind);
            if (stats.queued > 0) --stats.queued;
            ++stats.abandoned;
            const auto bytes = static_cast<std::size_t>(it->allocated_payload_bytes());
            pending_bytes = pending_bytes >= bytes ? pending_bytes - bytes : 0;
            it = queue.erase(it);
        }
        return true;
    }

    bool reconnect_output(const EncodedTrackFormat& video,
                         const EncodedTrackFormat& audio) {
        close_format(false);
        {
            std::lock_guard lock(mutex);
            if (aborted) return false;
            reconnecting = true;
        }
        auto delay = options.reconnect_initial_delay;
        for (uint32_t attempt = 0; attempt < options.max_reconnect_attempts; ++attempt) {
            {
                std::unique_lock lock(mutex);
                if (aborted) {
                    reconnecting = false;
                    return false;
                }
                if (changed.wait_for(lock, delay, [&] { return aborted; })) {
                    reconnecting = false;
                    return false;
                }
                ++reconnect_attempts;
                error.clear();
                failed = false;
            }

            if (setup_format(video, audio)) {
                std::lock_guard lock(mutex);
                ++reconnect_successes;
                reconnecting = false;
                recovery_waiting_for_keyframe = options.restart_with_keyframe;
                error.clear();
                failed = false;
                changed.notify_all();
                return true;
            }

            close_format(false);
            if (!is_recoverable_ffmpeg_error(last_ffmpeg_error)) {
                std::lock_guard lock(mutex);
                reconnecting = false;
                failed = true;
                abandon_queued_locked();
                finalizing = true;
                changed.notify_all();
                return false;
            }
            delay = delay >= options.reconnect_max_delay / 2
                ? options.reconnect_max_delay
                : delay * 2;
        }

        std::lock_guard lock(mutex);
        reconnecting = false;
        failed = true;
        const char* failure_prefix = options.max_reconnect_attempts == 0
            ? "automatic stream reconnection is disabled"
            : "stream reconnection attempts exhausted";
        if (error.empty()) error = failure_prefix;
        else error = std::string(failure_prefix) + ": " + error;
        abandon_queued_locked();
        finalizing = true;
        changed.notify_all();
        return false;
    }

    void run(EncodedTrackFormat video, EncodedTrackFormat audio) {
        const bool opened = setup_format(video, audio);
        {
            std::lock_guard lock(mutex);
            open_ok = opened;
            open_done = true;
            if (!opened) {
                failed = true;
                finished = true;
            }
        }
        changed.notify_all();
        if (!opened) {
            interrupt.cancelled.store(true, std::memory_order_relaxed);
            close_format();
            return;
        }

        for (;;) {
            EncodedPacket packet;
            bool have_packet = false;
            bool finish = false;
            {
                std::unique_lock lock(mutex);
                while (recovery_waiting_for_keyframe && !aborted) {
                    if (restart_queue_at_keyframe_locked()) {
                        recovery_waiting_for_keyframe = false;
                        break;
                    }
                    if (finalizing) {
                        failed = true;
                        set_error_locked("stream ended before a recovery keyframe arrived");
                        abandon_queued_locked();
                        finish = true;
                        break;
                    }
                    changed.wait(lock, [&] {
                        return aborted || finalizing || queue_has_keyframe_locked();
                    });
                }
                if (!finish) {
                    changed.wait(lock, [&] {
                        return aborted || !queue.empty() || finalizing;
                    });
                    if (aborted) {
                        interrupt.cancelled.store(true, std::memory_order_relaxed);
                        abandon_queued_locked();
                        finish = true;
                    } else if (!queue.empty()) {
                        packet = std::move(queue.front());
                        queue.pop_front();
                        auto& stats = stats_for(packet.kind);
                        if (stats.queued > 0) --stats.queued;
                        ++stats.in_flight;
                        has_in_flight = true;
                        const auto duration = packet.duration_100ns > 0
                            ? static_cast<std::uint64_t>(packet.duration_100ns) : 0;
                        in_flight_time_ns = duration >
                            (std::numeric_limits<std::uint64_t>::max)() / 100U
                            ? (std::numeric_limits<std::uint64_t>::max)()
                            : duration * 100U;
                        have_packet = true;
                    } else if (finalizing) {
                        finish = true;
                    }
                }
            }
            bool recoverable_write_error = false;
            const bool packet_written = !have_packet ||
                write_packet(packet, recoverable_write_error);
            bool should_reconnect = false;
            if (have_packet) {
                {
                    std::lock_guard lock(mutex);
                    auto& stats = stats_for(packet.kind);
                    if (stats.in_flight > 0) --stats.in_flight;
                    has_in_flight = false;
                    in_flight_time_ns = 0;
                    if (packet_written) {
                        const auto packet_bytes = static_cast<std::size_t>(
                            packet.allocated_payload_bytes());
                        pending_bytes = pending_bytes >= packet_bytes
                            ? pending_bytes - packet_bytes : 0;
                        ++stats.muxed;
                    } else if (!aborted && recoverable_write_error) {
                        ++stats.queued;
                        queue.push_front(std::move(packet));
                        reconnecting = true;
                        should_reconnect = true;
                    } else {
                        const auto packet_bytes = static_cast<std::size_t>(
                            packet.allocated_payload_bytes());
                        pending_bytes = pending_bytes >= packet_bytes
                            ? pending_bytes - packet_bytes : 0;
                        ++stats.abandoned;
                        if (!aborted) {
                            failed = true;
                            abandon_queued_locked();
                            finalizing = true;
                        }
                    }
                }
                if (should_reconnect && !reconnect_output(video, audio)) {
                    std::lock_guard lock(mutex);
                    if (!aborted && !failed) {
                        failed = true;
                        set_error_locked("stream reconnection failed");
                        abandon_queued_locked();
                        finalizing = true;
                    }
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
            const int result = av_write_trailer(format);
            if (result < 0) {
                std::lock_guard lock(mutex);
                set_error_locked("finalize FLV output: " + ffmpeg_error(result));
            }
        }
        close_format();
        interrupt.operation_deadline_ns.store(0, std::memory_order_relaxed);
        interrupt.overall_deadline_ns.store(0, std::memory_order_relaxed);
        {
            std::lock_guard lock(mutex);
            finished = true;
        }
        changed.notify_all();
    }
};

FfmpegFlvSink::FfmpegFlvSink(std::string output_url, std::size_t max_queued_bytes)
    : FfmpegFlvSink(std::move(output_url), [&] {
          FfmpegFlvSinkOptions options;
          options.max_queued_bytes = max_queued_bytes;
          return options;
      }()) {}

FfmpegFlvSink::FfmpegFlvSink(std::string output_url, FfmpegFlvSinkOptions options)
    : impl_(std::make_unique<Impl>(std::move(output_url), std::move(options))) {}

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
    if (!supports(video, audio) || impl_->url.empty() || impl_->options.max_queued_bytes == 0) return false;
    std::unique_lock lock(impl_->mutex);
    if (impl_->configured || impl_->worker.joinable() || impl_->aborted) return false;
    impl_->configured = true;
    impl_->video_format = video;
    impl_->audio_format = audio;
    try {
        impl_->worker = std::thread([impl = impl_.get(), video, audio] {
            impl->run(video, audio);
        });
    } catch (const std::system_error& exception) {
        impl_->set_error_locked(std::string("create stream worker: ") + exception.what());
        impl_->open_done = true;
        impl_->finished = true;
        impl_->aborted = true;
        impl_->clear_url();
        return false;
    }
    const bool signaled = impl_->changed.wait_for(
        lock, impl_->options.startup_timeout + impl_->options.cancellation_grace,
        [&] { return impl_->open_done; });
    if (!signaled) {
        impl_->interrupt.cancelled.store(true, std::memory_order_relaxed);
        impl_->aborted = true;
        impl_->set_error_locked("stream startup exceeded its configured cancellation deadline");
        lock.unlock();
        impl_->changed.notify_all();
        std::lock_guard join_lock(impl_->join_mutex);
        if (impl_->worker.joinable()) impl_->worker.join();
        impl_->clear_url();
        return false;
    }
    const bool ready = impl_->open_ok && !impl_->aborted && !impl_->failed;
    if (!ready) impl_->clear_url();
    // Keep the destination only while this active sink may need to reconnect.
    // It is never included in diagnostics and is erased after finalize/abort.
    return ready;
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
    if (packet_bytes > impl_->options.max_queued_bytes) {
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
    if (impl_->queue.size() + (impl_->has_in_flight ? 1U : 0U) >= impl_->options.max_queued_packets ||
        impl_->pending_bytes > impl_->options.max_queued_bytes - packet_bytes) {
        return EncodedSinkResult::Backpressure;
    }
    impl_->pending_bytes += packet_bytes;
    impl_->queue.push_back(packet);
    auto& stats = impl_->stats_for(packet.kind);
    ++stats.accepted;
    ++stats.queued;
    impl_->pending_bytes_high_watermark = (std::max)(
        impl_->pending_bytes_high_watermark, impl_->pending_bytes);
    impl_->pending_packets_high_watermark = (std::max)(
        impl_->pending_packets_high_watermark, impl_->queue.size() +
            (impl_->has_in_flight ? 1U : 0U));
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
            impl_->abandon_queued_locked();
        }
        impl_->interrupt.overall_deadline_ns.store(
            Impl::InterruptState::deadline_after(impl_->options.finalize_timeout),
            std::memory_order_relaxed);
        impl_->finalizing = true;
    }
    impl_->changed.notify_all();
    {
        std::unique_lock lock(impl_->mutex);
        if (!impl_->changed.wait_for(lock,
                                     impl_->options.finalize_timeout + impl_->options.cancellation_grace,
                                     [&] { return impl_->finished; })) {
            impl_->set_error_locked("stream finalization exceeded its configured I/O deadline and cancellation grace");
            impl_->aborted = true;
            impl_->interrupt.cancelled.store(true, std::memory_order_relaxed);
            impl_->abandon_queued_locked();
        }
    }
    impl_->changed.notify_all();
    {
        std::lock_guard join_lock(impl_->join_mutex);
        if (impl_->worker.joinable()) impl_->worker.join();
    }
    bool success = false;
    {
        std::lock_guard lock(impl_->mutex);
        success = impl_->finished && !impl_->failed && !impl_->aborted;
    }
    impl_->clear_url();
    return success;
}

void FfmpegFlvSink::request_cancel() noexcept {
    if (!impl_) return;
    impl_->interrupt.cancelled.store(true, std::memory_order_relaxed);
    impl_->changed.notify_all();
    try {
        {
            std::lock_guard lock(impl_->mutex);
            if (!impl_->finished) {
                impl_->aborted = true;
                impl_->abandon_queued_locked();
            }
        }
        impl_->changed.notify_all();
    } catch (...) {
        // The interrupt flag is set before locking so a blocking FFmpeg call
        // can still observe cancellation even if bookkeeping cannot acquire
        // the sink mutex.
    }
}

void FfmpegFlvSink::abort() noexcept {
    if (!impl_) return;
    request_cancel();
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

EncodedSinkSnapshot FfmpegFlvSink::snapshot() const {
    std::lock_guard lock(impl_->mutex);
    EncodedSinkSnapshot result;
    result.video = impl_->video_packets;
    result.audio = impl_->audio_packets;
    result.pending_bytes = impl_->pending_bytes;
    result.pending_bytes_high_watermark = impl_->pending_bytes_high_watermark;
    result.pending_packets_high_watermark = impl_->pending_packets_high_watermark;
    result.open = impl_->open_ok;
    result.finalizing = impl_->finalizing;
    result.finished = impl_->finished;
    result.aborted = impl_->aborted;
    result.failed = impl_->failed;
    result.reconnecting = impl_->reconnecting;
    result.reconnect_attempts = impl_->reconnect_attempts;
    result.reconnect_successes = impl_->reconnect_successes;
    return result;
}

EncodedSinkQueueUsage FfmpegFlvSink::queue_usage() const {
    std::lock_guard lock(impl_->mutex);
    const auto add_saturated = [](uint64_t left, uint64_t right) {
        const auto max = (std::numeric_limits<uint64_t>::max)();
        return right > max - left ? max : left + right;
    };
    uint64_t time_ns = 0;
    for (const auto& packet : impl_->queue) {
        if (packet.duration_100ns > 0) {
            const auto duration = static_cast<uint64_t>(packet.duration_100ns);
            time_ns = add_saturated(time_ns,
                duration > (std::numeric_limits<uint64_t>::max)() / 100U
                    ? (std::numeric_limits<uint64_t>::max)() : duration * 100U);
        }
    }
    time_ns = add_saturated(time_ns, impl_->in_flight_time_ns);
    return {static_cast<uint64_t>(impl_->pending_bytes),
            static_cast<uint64_t>(impl_->queue.size() + (impl_->has_in_flight ? 1U : 0U)),
            time_ns};
}

} // namespace sr
