#include "streaming/gst_rtmp_publisher.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <utility>
#include <stdexcept>

#include "streaming/ffmpeg_flv_sink.h"
#include "streaming/gst_enhanced_rtmp_sink.h"
#include "streaming/gst_encoded_packet_adapter.h"

namespace sr::fedora {
namespace {

bool same_format(const EncodedTrackFormat& left, const EncodedTrackFormat& right) {
    if (left.kind != right.kind || left.codec != right.codec || left.framing != right.framing ||
        left.width != right.width || left.height != right.height ||
        left.frame_rate_num != right.frame_rate_num || left.frame_rate_den != right.frame_rate_den ||
        left.sample_rate != right.sample_rate || left.channels != right.channels) return false;
    if (!left.codec_data || !right.codec_data) return left.codec_data == right.codec_data;
    return *left.codec_data == *right.codec_data;
}

std::unique_ptr<EncodedPacketSink> make_ffmpeg_sink(std::string stream_url) {
    return std::make_unique<FfmpegFlvSink>(std::move(stream_url));
}

std::uint64_t saturated_add(std::uint64_t left, std::uint64_t right) {
    const auto max = (std::numeric_limits<std::uint64_t>::max)();
    return right > max - left ? max : left + right;
}

std::uint64_t packet_time_ns(const EncodedPacket& packet) {
    const auto duration = packet.duration_100ns > 0
        ? static_cast<std::uint64_t>(packet.duration_100ns) : 0;
    const auto max = (std::numeric_limits<std::uint64_t>::max)();
    return duration > max / 100U ? max : duration * 100U;
}

}  // namespace

GstRtmpPublisher::GstRtmpPublisher(std::string stream_url,
                                   std::size_t max_pending_bytes,
                                   std::size_t max_pending_packets,
                                   std::uint64_t max_pending_time_ns)
    : GstRtmpPublisher(make_ffmpeg_sink(std::move(stream_url)),
                       max_pending_bytes, max_pending_packets, max_pending_time_ns) {}

GstRtmpPublisher::GstRtmpPublisher(std::unique_ptr<EncodedPacketSink> sink,
                                   std::size_t max_pending_bytes,
                                   std::size_t max_pending_packets,
                                   std::uint64_t max_pending_time_ns)
    :
      max_pending_bytes_(max_pending_bytes),
      max_pending_packets_(max_pending_packets),
      max_pending_time_ns_(max_pending_time_ns),
      sink_(std::move(sink)),
      ffmpeg_sink_(dynamic_cast<FfmpegFlvSink*>(sink_.get())),
      enhanced_rtmp_sink_(dynamic_cast<GstEnhancedRtmpSink*>(sink_.get())) {
    if (!sink_) throw std::invalid_argument("GstRtmpPublisher requires an encoded packet sink");
    worker_ = std::jthread([this](std::stop_token token) { worker_main(token); });
}

GstRtmpPublisher::~GstRtmpPublisher() {
    abort();
    worker_.request_stop();
    changed_.notify_all();
    if (worker_.joinable()) worker_.join();
    if (video_caps_) gst_caps_unref(video_caps_);
    if (audio_caps_) gst_caps_unref(audio_caps_);
}

bool GstRtmpPublisher::submit_sample(GstSample* sample, EncodedTrackKind kind,
                                    bool* request_keyframe,
                                    bool upstream_discontinuity) {
    if (request_keyframe) *request_keyframe = false;
    if (!sample || max_pending_bytes_ == 0 || max_pending_packets_ == 0) return false;
    GstCaps* sample_caps = gst_sample_get_caps(sample);
    std::optional<EncodedTrackFormat> parsed_format;
    {
        std::lock_guard lock{mutex_};
        const auto* cached_caps = kind == EncodedTrackKind::Video ? video_caps_ : audio_caps_;
        const auto& cached_format = kind == EncodedTrackKind::Video ? video_format_ : audio_format_;
        if (sample_caps && cached_caps && cached_format && gst_caps_is_equal(sample_caps, cached_caps))
            parsed_format = *cached_format;
    }
    // Compare the current sample caps with the negotiated caps before using
    // the cached track description. A caps change gets parsed and checked;
    // unchanged samples avoid reallocating codec_data on every frame.
    if (!parsed_format) parsed_format = encoded_track_format_from_caps(
        sample_caps, kind);
    if (!parsed_format) {
        std::lock_guard lock{mutex_};
        ++dropped_packets_;
        return false;
    }

    EncodedTrackFormat format;
    std::uint64_t sequence = 0;
    {
        std::lock_guard lock{mutex_};
        if (aborted_ || finishing_ || failed_) {
            ++dropped_packets_;
            return false;
        }
        auto& cached = kind == EncodedTrackKind::Video ? video_format_ : audio_format_;
        if (cached && !same_format(*cached, *parsed_format)) {
            ++dropped_packets_;
            if (last_error_.empty()) {
                last_error_ = kind == EncodedTrackKind::Video
                    ? "RTMP(S) video track format changed after stream configuration"
                    : "RTMP(S) AAC track format changed after stream configuration";
            }
            failed_ = true;
            dropped_packets_ += pending_.size();
            pending_.clear();
            pending_bytes_ = 0;
            pending_time_ns_ = 0;
            changed_.notify_all();
            return false;
        }
        if (!cached) cached = *parsed_format;
        auto*& cached_caps = kind == EncodedTrackKind::Video ? video_caps_ : audio_caps_;
        if (sample_caps && (!cached_caps || !gst_caps_is_equal(sample_caps, cached_caps))) {
            if (cached_caps) gst_caps_unref(cached_caps);
            cached_caps = gst_caps_ref(sample_caps);
        }
        format = *cached;
        sequence = kind == EncodedTrackKind::Video ? next_video_sequence_++ : next_audio_sequence_++;
    }

    auto packet = encoded_packet_from_sample(sample, format, sequence);
    if (!packet) {
        std::lock_guard lock{mutex_};
        ++dropped_packets_;
        return false;
    }
    const auto packet_bytes = static_cast<std::size_t>(packet->allocated_payload_bytes());
    {
        std::lock_guard lock{mutex_};
        auto& next_dts = packet->kind == EncodedTrackKind::Video
            ? next_video_dts_100ns_ : next_audio_dts_100ns_;
        const auto tolerance = (std::max)(std::int64_t{10'000}, packet->duration_100ns / 4);
        const bool timestamp_gap = next_dts &&
            (packet->dts_100ns < *next_dts - tolerance ||
             packet->dts_100ns > *next_dts + tolerance);
        const auto* buffer = gst_sample_get_buffer(sample);
        const bool marked_discontinuity = next_dts && buffer &&
            GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_DISCONT);
        const bool discontinuity = timestamp_gap || marked_discontinuity ||
                                   upstream_discontinuity;
        if (discontinuity) {
            if (packet->kind == EncodedTrackKind::Video) {
                ++video_discontinuities_;
                if (next_dts && packet->dts_100ns > *next_dts + tolerance)
                    video_missing_duration_100ns_ += static_cast<std::uint64_t>(
                        packet->dts_100ns - *next_dts);
                if (!waiting_for_video_keyframe_) keyframe_request_pending_ = !packet->keyframe;
                waiting_for_video_keyframe_ = !packet->keyframe;
                resume_after_video_sequence_ = packet->sequence;
            } else {
                ++audio_discontinuities_;
                if (next_dts && packet->dts_100ns > *next_dts + tolerance)
                    audio_missing_duration_100ns_ += static_cast<std::uint64_t>(
                        packet->dts_100ns - *next_dts);
            }
        }
        next_dts = packet->dts_100ns + packet->duration_100ns;
        if (rebase_timestamps_on_keyframe_) {
            if (packet->kind == EncodedTrackKind::Audio) {
                ++dropped_packets_;
                return false;
            }
            if (packet->keyframe) {
                timestamp_offset_100ns_ = (std::min)(packet->pts_100ns,
                                                     packet->dts_100ns);
                rebase_timestamps_on_keyframe_ = false;
            }
        }
        if (timestamp_offset_100ns_) {
            if (packet->pts_100ns < *timestamp_offset_100ns_ ||
                packet->dts_100ns < *timestamp_offset_100ns_) {
                ++dropped_packets_;
                if (packet->kind == EncodedTrackKind::Video) {
                    waiting_for_video_keyframe_ = true;
                    keyframe_request_pending_ = true;
                }
                return false;
            }
            packet->pts_100ns -= *timestamp_offset_100ns_;
            packet->dts_100ns -= *timestamp_offset_100ns_;
        }
        if (packet->kind == EncodedTrackKind::Video && waiting_for_video_keyframe_ &&
            !packet->keyframe && packet->sequence >= resume_after_video_sequence_) {
            if (request_keyframe && keyframe_request_pending_) *request_keyframe = true;
            keyframe_request_pending_ = false;
            ++dropped_packets_;
            return false;
        }
        const auto sink_usage = sink_->queue_usage();
        std::uint64_t aggregate_bytes = saturated_add(pending_bytes_, in_flight_bytes_);
        aggregate_bytes = saturated_add(aggregate_bytes, sink_usage.bytes);
        std::uint64_t aggregate_packets = saturated_add(
            static_cast<std::uint64_t>(pending_.size()), in_flight_ ? 1U : 0U);
        aggregate_packets = saturated_add(aggregate_packets, sink_usage.buffers);
        std::uint64_t aggregate_time_ns = saturated_add(pending_time_ns_, in_flight_time_ns_);
        aggregate_time_ns = saturated_add(aggregate_time_ns, sink_usage.time_ns);
        const auto incoming_time_ns = packet_time_ns(*packet);
        const bool over_budget = packet_bytes > max_pending_bytes_ ||
            aggregate_bytes > max_pending_bytes_ - packet_bytes ||
            aggregate_packets >= max_pending_packets_ ||
            aggregate_time_ns > max_pending_time_ns_ ||
            incoming_time_ns > max_pending_time_ns_ - aggregate_time_ns;
        if (aborted_ || finishing_ || failed_ || over_budget) {
            ++dropped_packets_;
            if (packet->kind == EncodedTrackKind::Video) {
                if (!waiting_for_video_keyframe_) keyframe_request_pending_ = true;
                waiting_for_video_keyframe_ = true;
                if (packet->sequence > resume_after_video_sequence_)
                    resume_after_video_sequence_ = packet->sequence;
                if (request_keyframe && keyframe_request_pending_) *request_keyframe = true;
                keyframe_request_pending_ = false;
            }
            return false;
        }
        pending_bytes_ += packet_bytes;
        pending_time_ns_ = saturated_add(pending_time_ns_, incoming_time_ns);
        pending_.push_back(std::move(*packet));
        ++accepted_packets_;
        aggregate_bytes_high_watermark_ = (std::max)(aggregate_bytes_high_watermark_,
            saturated_add(aggregate_bytes, packet_bytes));
        aggregate_packets_high_watermark_ = (std::max)(aggregate_packets_high_watermark_,
            saturated_add(aggregate_packets, 1));
        aggregate_time_high_watermark_ns_ = (std::max)(aggregate_time_high_watermark_ns_,
            saturated_add(aggregate_time_ns, incoming_time_ns));
    }
    changed_.notify_one();
    return true;
}

void GstRtmpPublisher::finalize_async() {
    {
        std::lock_guard lock{mutex_};
        if (finished_ || aborted_ || failed_) return;
        finishing_ = true;
    }
    changed_.notify_one();
}

void GstRtmpPublisher::abort() noexcept {
    {
        std::lock_guard lock{mutex_};
        if (finished_ || aborted_) return;
        aborted_ = true;
        dropped_packets_ += pending_.size();
        pending_.clear();
        pending_bytes_ = 0;
        pending_time_ns_ = 0;
    }
    sink_->request_cancel();
    changed_.notify_all();
}

bool GstRtmpPublisher::finished() const {
    std::lock_guard lock{mutex_};
    return finished_;
}

std::string GstRtmpPublisher::last_error() const {
    std::lock_guard lock{mutex_};
    return last_error_;
}

GstRtmpPublisherSnapshot GstRtmpPublisher::snapshot() const {
    std::lock_guard lock{mutex_};
    GstRtmpPublisherSnapshot result;
    result.accepted_packets = accepted_packets_;
    result.submitted_packets = submitted_packets_;
    result.dropped_packets = dropped_packets_;
    result.transport_discarded_packets = transport_discarded_packets_;
    result.pending_packets = pending_.size();
    result.pending_bytes = pending_bytes_;
    result.configured = configured_;
    result.finishing = finishing_;
    result.finished = finished_;
    result.failed = failed_;
    result.video_discontinuities = video_discontinuities_;
    result.audio_discontinuities = audio_discontinuities_;
    result.video_missing_duration_100ns = video_missing_duration_100ns_;
    result.audio_missing_duration_100ns = audio_missing_duration_100ns_;
    const auto queue = sink_->queue_usage();
    result.in_flight_packets = in_flight_ ? 1U : 0U;
    result.in_flight_bytes = in_flight_bytes_;
    result.aggregate_queued_packets = saturated_add(
        saturated_add(static_cast<std::uint64_t>(pending_.size()), result.in_flight_packets),
        queue.buffers);
    result.aggregate_queued_bytes = saturated_add(
        saturated_add(pending_bytes_, in_flight_bytes_), queue.bytes);
    result.aggregate_queued_time_ns = saturated_add(
        saturated_add(pending_time_ns_, in_flight_time_ns_), queue.time_ns);
    result.aggregate_bytes_high_watermark = aggregate_bytes_high_watermark_;
    result.aggregate_packets_high_watermark = aggregate_packets_high_watermark_;
    result.aggregate_time_high_watermark_ns = aggregate_time_high_watermark_ns_;
    if (ffmpeg_sink_) {
        const auto sink = ffmpeg_sink_->snapshot();
        result.sink_pending_bytes = sink.pending_bytes;
        result.sink_pending_buffers = queue.buffers;
        result.sink_pending_time_ns = queue.time_ns;
        result.sink_pending_bytes_high_watermark = sink.pending_bytes_high_watermark;
        result.sink_pending_packets_high_watermark = sink.pending_packets_high_watermark;
        result.sink_reconnect_attempts = sink.reconnect_attempts;
        result.sink_reconnect_successes = sink.reconnect_successes;
    }
    if (enhanced_rtmp_sink_) {
        const auto sink = enhanced_rtmp_sink_->transport_stats();
        result.transport_stats_available = sink.available;
        result.transport_connected = sink.connected;
        result.transport_bytes_total = sink.bytes_total;
        result.transport_bytes_acked = sink.bytes_acked;
        result.sink_reconnect_attempts = sink.reconnect_attempts;
        result.sink_reconnect_successes = sink.reconnect_successes;
        const auto queue = enhanced_rtmp_sink_->queue_usage();
        result.sink_pending_bytes = queue.bytes;
        result.sink_pending_buffers = queue.buffers;
        result.sink_pending_time_ns = queue.time_ns;
    }
    return result;
}

void GstRtmpPublisher::set_failure(std::string message) {
    std::lock_guard lock{mutex_};
    if (last_error_.empty()) last_error_ = std::move(message);
    failed_ = true;
    dropped_packets_ += pending_.size();
    pending_.clear();
    pending_bytes_ = 0;
    pending_time_ns_ = 0;
    finished_ = true;
    changed_.notify_all();
}

void GstRtmpPublisher::worker_main(std::stop_token stop_token) {
    auto next_transport_poll = std::chrono::steady_clock::now() +
                               std::chrono::milliseconds{100};
    for (;;) {
        std::optional<EncodedTrackFormat> video;
        std::optional<EncodedTrackFormat> audio;
        std::optional<EncodedPacket> packet;
        bool should_configure = false;
        bool should_finalize = false;
        bool should_abort = false;
        bool should_poll_transport = false;
        {
            std::unique_lock lock{mutex_};
            changed_.wait_for(lock, stop_token, std::chrono::milliseconds{100}, [this] {
                return aborted_ || failed_ || finishing_ ||
                       (!configured_ && video_format_ && audio_format_) ||
                       (configured_ && (!pending_.empty() || finishing_));
            });
            const auto now = std::chrono::steady_clock::now();
            should_poll_transport = configured_ && now >= next_transport_poll;
            if (should_poll_transport)
                next_transport_poll = now + std::chrono::milliseconds{100};
            if (stop_token.stop_requested() || aborted_) {
                should_abort = true;
            } else if (failed_) {
                should_abort = true;
            } else if (should_poll_transport) {
                // Poll before dequeuing: a health check must never consume a
                // packet from pending_ and then skip its submit operation.
            } else if (!configured_ && video_format_ && audio_format_) {
                video = video_format_;
                audio = audio_format_;
                should_configure = true;
            } else if (configured_ && !pending_.empty()) {
                packet = std::move(pending_.front());
                pending_.pop_front();
                pending_bytes_ -= static_cast<std::size_t>(packet->allocated_payload_bytes());
                pending_time_ns_ -= packet_time_ns(*packet);
                in_flight_ = true;
                in_flight_bytes_ = static_cast<std::size_t>(packet->allocated_payload_bytes());
                in_flight_time_ns_ = packet_time_ns(*packet);
            } else if (finishing_ && configured_) {
                should_finalize = true;
            } else if (finishing_ && !configured_) {
                lock.unlock();
                set_failure("stream ended before both supported video and AAC track formats were available");
                return;
            }
        }

        if (should_abort) {
            sink_->abort();
            std::lock_guard lock{mutex_};
            finished_ = true;
            return;
        }
        if (should_poll_transport) {
            if (const auto transport_error = sink_->poll_transport_error()) {
                const auto sink_queue = sink_->queue_usage();
                {
                    std::lock_guard lock{mutex_};
                    dropped_packets_ += pending_.size();
                    pending_.clear();
                    pending_bytes_ = 0;
                    pending_time_ns_ = 0;
                    transport_discarded_packets_ = saturated_add(
                        transport_discarded_packets_, sink_queue.buffers);
                    waiting_for_video_keyframe_ = true;
                    keyframe_request_pending_ = true;
                    resume_after_video_sequence_ = next_video_sequence_;
                    rebase_timestamps_on_keyframe_ = true;
                    transport_recovery_pending_ = true;
                    timestamp_offset_100ns_.reset();
                }
                if (sink_->reconnect())
                    continue;
                bool cancelled = false;
                {
                    std::lock_guard lock{mutex_};
                    cancelled = aborted_ || stop_token.stop_requested();
                }
                sink_->abort();
                if (cancelled) {
                    std::lock_guard lock{mutex_};
                    finished_ = true;
                    return;
                }
                set_failure(*transport_error +
                    "; bounded RTMP reconnect attempts were exhausted");
                return;
            }
            continue;
        }
        if (should_configure) {
            const bool configured = sink_->configure(*video, *audio);
            if (!configured) {
                const auto error = ffmpeg_sink_ ? ffmpeg_sink_->last_error() :
                    enhanced_rtmp_sink_ ? enhanced_rtmp_sink_->last_error() : std::string{};
                set_failure(error.empty() ? "RTMP(S) output could not be configured" : error);
                return;
            }
            std::lock_guard lock{mutex_};
            configured_ = true;
            changed_.notify_one();
            continue;
        }
        if (packet) {
            bool skip_until_keyframe = false;
            bool abort_sink = false;
            {
                std::unique_lock lock{mutex_};
                skip_until_keyframe = waiting_for_video_keyframe_ &&
                    ((transport_recovery_pending_ &&
                      packet->kind == EncodedTrackKind::Audio) ||
                     (packet->kind == EncodedTrackKind::Video &&
                      packet->sequence >= resume_after_video_sequence_ &&
                      !packet->keyframe));
                if (skip_until_keyframe) ++dropped_packets_;
                if (skip_until_keyframe) {
                    in_flight_ = false;
                    in_flight_bytes_ = 0;
                    in_flight_time_ns_ = 0;
                }
            }
            if (skip_until_keyframe) continue;

            const auto result = sink_->submit(*packet);
            {
                std::lock_guard lock{mutex_};
                in_flight_ = false;
                in_flight_bytes_ = 0;
                in_flight_time_ns_ = 0;
                if (result == EncodedSinkResult::Accepted) {
                    ++submitted_packets_;
                    if (packet->kind == EncodedTrackKind::Video && packet->keyframe &&
                        packet->sequence >= resume_after_video_sequence_) {
                        waiting_for_video_keyframe_ = false;
                        keyframe_request_pending_ = false;
                        transport_recovery_pending_ = false;
                    }
                } else if (result == EncodedSinkResult::Backpressure) {
                    ++dropped_packets_;
                    if (packet->kind == EncodedTrackKind::Video) {
                        if (!waiting_for_video_keyframe_) keyframe_request_pending_ = true;
                        waiting_for_video_keyframe_ = true;
                        if (packet->sequence > resume_after_video_sequence_)
                            resume_after_video_sequence_ = packet->sequence;
                    }
                } else {
                    last_error_ = ffmpeg_sink_ ? ffmpeg_sink_->last_error() :
                        enhanced_rtmp_sink_ ? enhanced_rtmp_sink_->last_error() : std::string{};
                    if (last_error_.empty()) last_error_ = "RTMP(S) output failed while submitting a packet";
                    failed_ = true;
                    dropped_packets_ += pending_.size();
                    pending_.clear();
                    pending_bytes_ = 0;
                    pending_time_ns_ = 0;
                    abort_sink = true;
                }
            }
            if (abort_sink) {
                sink_->abort();
                std::lock_guard lock{mutex_};
                finished_ = true;
                return;
            }
            continue;
        }
        if (should_finalize) {
            const bool finalized = sink_->finalize();
            if (!finalized) {
                bool cancelled = false;
                {
                    std::lock_guard lock{mutex_};
                    cancelled = aborted_;
                }
                if (cancelled) {
                    // Cancellation is a normal terminal transition, not a
                    // transport failure. request_cancel() woke finalize.
                    sink_->abort();
                    std::lock_guard lock{mutex_};
                    finished_ = true;
                    return;
                }
                const auto error = ffmpeg_sink_ ? ffmpeg_sink_->last_error() :
                    enhanced_rtmp_sink_ ? enhanced_rtmp_sink_->last_error() : std::string{};
                set_failure(error.empty() ? "RTMP(S) output did not finalize cleanly" : error);
                return;
            }
            std::lock_guard lock{mutex_};
            finished_ = true;
            return;
        }
    }
}

}  // namespace sr::fedora
