#include "streaming/gst_rtmp_publisher.h"

#include <utility>
#include <stdexcept>

#include "streaming/ffmpeg_flv_sink.h"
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

}  // namespace

GstRtmpPublisher::GstRtmpPublisher(std::string stream_url,
                                   std::size_t max_pending_bytes,
                                   std::size_t max_pending_packets)
    : GstRtmpPublisher(make_ffmpeg_sink(std::move(stream_url)),
                       max_pending_bytes, max_pending_packets) {}

GstRtmpPublisher::GstRtmpPublisher(std::unique_ptr<EncodedPacketSink> sink,
                                   std::size_t max_pending_bytes,
                                   std::size_t max_pending_packets)
    :
      max_pending_bytes_(max_pending_bytes),
      max_pending_packets_(max_pending_packets),
      sink_(std::move(sink)),
      ffmpeg_sink_(dynamic_cast<FfmpegFlvSink*>(sink_.get())) {
    if (!sink_) throw std::invalid_argument("GstRtmpPublisher requires an encoded packet sink");
    worker_ = std::jthread([this](std::stop_token token) { worker_main(token); });
}

GstRtmpPublisher::~GstRtmpPublisher() {
    abort();
    worker_.request_stop();
    changed_.notify_all();
    if (worker_.joinable()) worker_.join();
}

bool GstRtmpPublisher::submit_sample(GstSample* sample, EncodedTrackKind kind) {
    if (!sample || max_pending_bytes_ == 0 || max_pending_packets_ == 0) return false;
    std::optional<EncodedTrackFormat> parsed_format;
    {
        std::lock_guard lock{mutex_};
        const auto& cached = kind == EncodedTrackKind::Video ? video_format_ : audio_format_;
        if (cached) parsed_format = *cached;
    }
    if (!parsed_format) parsed_format = encoded_track_format_from_caps(gst_sample_get_caps(sample), kind);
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
            return false;
        }
        if (!cached) cached = *parsed_format;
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
        if (aborted_ || finishing_ || failed_ || packet_bytes > max_pending_bytes_ ||
            pending_.size() >= max_pending_packets_ ||
            pending_bytes_ > max_pending_bytes_ - packet_bytes) {
            ++dropped_packets_;
            if (packet->kind == EncodedTrackKind::Video) {
                waiting_for_video_keyframe_ = true;
                if (packet->sequence > resume_after_video_sequence_)
                    resume_after_video_sequence_ = packet->sequence;
            }
            return false;
        }
        pending_bytes_ += packet_bytes;
        pending_.push_back(std::move(*packet));
        ++accepted_packets_;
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
    }
    if (ffmpeg_sink_) ffmpeg_sink_->request_cancel();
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
    return {accepted_packets_, submitted_packets_, dropped_packets_, pending_.size(), pending_bytes_,
            configured_, finishing_, finished_, failed_};
}

void GstRtmpPublisher::set_failure(std::string message) {
    std::lock_guard lock{mutex_};
    if (last_error_.empty()) last_error_ = std::move(message);
    failed_ = true;
    dropped_packets_ += pending_.size();
    pending_.clear();
    pending_bytes_ = 0;
    finished_ = true;
    changed_.notify_all();
}

void GstRtmpPublisher::worker_main(std::stop_token stop_token) {
    for (;;) {
        std::optional<EncodedTrackFormat> video;
        std::optional<EncodedTrackFormat> audio;
        std::optional<EncodedPacket> packet;
        bool should_configure = false;
        bool should_finalize = false;
        bool should_abort = false;
        {
            std::unique_lock lock{mutex_};
            changed_.wait(lock, stop_token, [this] {
                return aborted_ || failed_ || finishing_ ||
                       (!configured_ && video_format_ && audio_format_) ||
                       (configured_ && (!pending_.empty() || finishing_));
            });
            if (stop_token.stop_requested() || aborted_) {
                should_abort = true;
            } else if (failed_) {
                return;
            } else if (!configured_ && video_format_ && audio_format_) {
                video = video_format_;
                audio = audio_format_;
                should_configure = true;
            } else if (configured_ && !pending_.empty()) {
                packet = std::move(pending_.front());
                pending_.pop_front();
                pending_bytes_ -= static_cast<std::size_t>(packet->allocated_payload_bytes());
            } else if (finishing_ && configured_) {
                should_finalize = true;
            } else if (finishing_ && !configured_) {
                lock.unlock();
                set_failure("stream ended before both H.264 and AAC track formats were available");
                return;
            }
        }

        if (should_abort) {
            sink_->abort();
            std::lock_guard lock{mutex_};
            finished_ = true;
            return;
        }
        if (should_configure) {
            const bool configured = sink_->configure(*video, *audio);
            if (!configured) {
                const auto error = ffmpeg_sink_ ? ffmpeg_sink_->last_error() : std::string{};
                set_failure(error.empty() ? "RTMPS output could not be configured" : error);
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
                    packet->kind == EncodedTrackKind::Video &&
                    packet->sequence > resume_after_video_sequence_ && !packet->keyframe;
                if (skip_until_keyframe) ++dropped_packets_;
            }
            if (skip_until_keyframe) continue;

            const auto result = sink_->submit(*packet);
            {
                std::lock_guard lock{mutex_};
                if (result == EncodedSinkResult::Accepted) {
                    ++submitted_packets_;
                    if (packet->kind == EncodedTrackKind::Video && packet->keyframe &&
                        packet->sequence > resume_after_video_sequence_)
                        waiting_for_video_keyframe_ = false;
                } else if (result == EncodedSinkResult::Backpressure) {
                    ++dropped_packets_;
                    if (packet->kind == EncodedTrackKind::Video) {
                        waiting_for_video_keyframe_ = true;
                        if (packet->sequence > resume_after_video_sequence_)
                            resume_after_video_sequence_ = packet->sequence;
                    }
                } else {
                    last_error_ = ffmpeg_sink_ ? ffmpeg_sink_->last_error() : std::string{};
                    if (last_error_.empty()) last_error_ = "RTMPS output failed while submitting a packet";
                    failed_ = true;
                    dropped_packets_ += pending_.size();
                    pending_.clear();
                    pending_bytes_ = 0;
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
                const auto error = ffmpeg_sink_ ? ffmpeg_sink_->last_error() : std::string{};
                set_failure(error.empty() ? "RTMPS output did not finalize cleanly" : error);
                return;
            }
            std::lock_guard lock{mutex_};
            finished_ = true;
            return;
        }
    }
}

}  // namespace sr::fedora
