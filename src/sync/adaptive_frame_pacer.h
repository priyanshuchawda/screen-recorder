#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

namespace sr {

enum class AdaptiveFrameKind : uint8_t {
    Opening,
    ContentChange,
    StaticHeartbeat,
    Resume,
};

enum class AdaptiveFrameStatus : uint8_t {
    Scheduled,
    Deferred,
    Coalesced,
    NoChange,
    NoDueSample,
    DuplicateTimestamp,
    RegressingTimestamp,
    InvalidTimestamp,
    InvalidBoundary,
    InvalidConfiguration,
    EncoderUnavailable,
    FutureCapture,
    Paused,
    Stopped,
    InvalidState,
};

struct AdaptiveFramePacerConfig {
    uint32_t max_fps = 0;
    int64_t max_static_interval_100ns = 0;
};

// An origin may be established by a compositor timestamp slightly ahead of
// the current controller clock. Preserve that condition explicitly instead
// of rebasing a negative clock value to zero.
inline std::optional<int64_t> try_media_pts_since_origin(
    int64_t session_pts_100ns, int64_t origin_session_pts_100ns) noexcept {
    if (session_pts_100ns < 0 || origin_session_pts_100ns < 0 ||
        session_pts_100ns < origin_session_pts_100ns) return std::nullopt;
    return session_pts_100ns - origin_session_pts_100ns;
}

// One identity and lifecycle record travels with an encoded sample. A missing
// duration means the live interval is still open; only the scheduler may close it.
struct AdaptiveVideoSampleTiming {
    uint64_t source_capture_id = 0;
    uint64_t submission_id = 0;
    int64_t source_pts_100ns = 0;
    int64_t pts_100ns = 0;
    std::optional<int64_t> duration_100ns;
    AdaptiveFrameKind kind = AdaptiveFrameKind::Opening;
    uint64_t epoch = 1;
};

struct AdaptiveFrameUpdate {
    AdaptiveFrameStatus status = AdaptiveFrameStatus::NoDueSample;
    std::optional<AdaptiveVideoSampleTiming> scheduled;
    std::optional<AdaptiveVideoSampleTiming> finalized;
    uint64_t coalesced_captures = 0;
    uint64_t missed_refresh_deadlines = 0;
    uint64_t cancelled_captures = 0;
    uint64_t cancelled_submissions = 0;
    std::vector<uint64_t> cancelled_capture_ids;
    std::vector<uint64_t> cancelled_submission_ids;
};

// Pure scheduling policy. It does not own textures, encoder samples, clocks, or
// writer queues. The caller supplies pause-aware media PTS and retains the
// texture associated with any deferred source_capture_id until it is admitted.
class AdaptiveFramePacer {
public:
    static constexpr int64_t kTicksPerSecond = 10'000'000;

    explicit AdaptiveFramePacer(AdaptiveFramePacerConfig config) : config_(config) {
        valid_ = config_.max_fps > 0 && config_.max_fps <= 1'000 &&
                 config_.max_static_interval_100ns > 0 &&
                 config_.max_static_interval_100ns >= minimum_legal_interval_100ns();
    }

    bool valid() const noexcept { return valid_; }
    bool paused() const noexcept { return paused_; }
    bool stopped() const noexcept { return stopped_; }
    uint64_t epoch() const noexcept { return epoch_; }
    uint64_t coalesced_capture_count() const noexcept { return coalesced_capture_count_; }
    uint64_t missed_refresh_deadline_count() const noexcept { return missed_refresh_deadline_count_; }

    std::optional<int64_t> next_deadline_pts(
        bool encoder_capacity_available = true) const noexcept {
        if (!valid_ || paused_ || stopped_) return std::nullopt;
        // A full encoder is woken by its capacity event, not an expired timer.
        if (!encoder_capacity_available) return std::nullopt;
        if (pending_opening_) return pending_opening_->source_pts_100ns;
        if (!active_) return std::nullopt;
        if (pending_change_) {
            int64_t earliest = 0;
            if (!checked_add(active_->pts_100ns, next_min_interval_100ns(), earliest)) {
                return std::nullopt;
            }
            const int64_t change_deadline = (std::max)(earliest, pending_change_->source_pts_100ns);
            int64_t heartbeat = 0;
            if (checked_add(active_->pts_100ns, config_.max_static_interval_100ns, heartbeat)) {
                return (std::min)(change_deadline, heartbeat);
            }
            return change_deadline;
        }
        int64_t heartbeat = 0;
        if (!checked_add(active_->pts_100ns, config_.max_static_interval_100ns, heartbeat)) {
            return std::nullopt;
        }
        return heartbeat;
    }

    AdaptiveFrameUpdate observe_capture(uint64_t source_capture_id, int64_t source_pts_100ns,
                                        bool content_changed,
                                        bool encoder_capacity_available = true,
                                        int64_t clock_pts_100ns =
                                            (std::numeric_limits<int64_t>::max)()) {
        if (!valid_) return {AdaptiveFrameStatus::InvalidConfiguration};
        if (stopped_) return {AdaptiveFrameStatus::Stopped};
        if (paused_) return {AdaptiveFrameStatus::Paused};
        if (source_pts_100ns < 0 || clock_pts_100ns < 0)
            return {AdaptiveFrameStatus::InvalidTimestamp};
        const bool capture_is_future = source_pts_100ns > clock_pts_100ns;
        if (last_capture_pts_) {
            if (source_pts_100ns == *last_capture_pts_) {
                return {AdaptiveFrameStatus::DuplicateTimestamp};
            }
            if (source_pts_100ns < *last_capture_pts_) {
                return {AdaptiveFrameStatus::RegressingTimestamp};
            }
        }

        last_capture_pts_ = source_pts_100ns;
        latest_capture_id_ = source_capture_id;
        latest_capture_pts_ = source_pts_100ns;

        if (!active_ && !pending_opening_) {
            Candidate opening{source_capture_id, source_pts_100ns, AdaptiveFrameKind::Opening};
            if (capture_is_future) {
                pending_opening_ = opening;
                return {AdaptiveFrameStatus::FutureCapture};
            }
            if (!encoder_capacity_available) {
                pending_opening_ = opening;
                return {AdaptiveFrameStatus::EncoderUnavailable};
            }
            return schedule(opening, source_pts_100ns, AdaptiveFrameStatus::Scheduled);
        }

        if (!content_changed) return {AdaptiveFrameStatus::NoChange};

        Candidate change{source_capture_id, source_pts_100ns, AdaptiveFrameKind::ContentChange};
        if (pending_opening_) {
            auto update = defer_change(change);
            if (capture_is_future) update.status = AdaptiveFrameStatus::FutureCapture;
            return update;
        }

        if (!active_) return {AdaptiveFrameStatus::InvalidState};
        int64_t earliest = 0;
        if (!checked_add(active_->pts_100ns, next_min_interval_100ns(), earliest)) {
            return {AdaptiveFrameStatus::InvalidBoundary};
        }

        if (capture_is_future || !encoder_capacity_available || source_pts_100ns < earliest) {
            auto update = defer_change(change, !encoder_capacity_available);
            if (capture_is_future) update.status = AdaptiveFrameStatus::FutureCapture;
            return update;
        }
        const bool replaces_deferred = pending_change_.has_value();
        if (replaces_deferred) {
            pending_change_.reset();
            ++coalesced_capture_count_;
        }
        auto update = schedule(change, source_pts_100ns, AdaptiveFrameStatus::Scheduled);
        if (replaces_deferred) update.coalesced_captures = 1;
        return update;
    }

    // Called by the event loop on capture/capacity events and the current
    // next_deadline_pts(). One call emits at most one sample: delayed work can
    // never create an unbounded catch-up burst.
    AdaptiveFrameUpdate advance(int64_t now_pts_100ns,
                                bool encoder_capacity_available = true) {
        if (!valid_) return {AdaptiveFrameStatus::InvalidConfiguration};
        if (stopped_) return {AdaptiveFrameStatus::Stopped};
        if (paused_) return {AdaptiveFrameStatus::Paused};
        if (now_pts_100ns < 0) return {AdaptiveFrameStatus::InvalidTimestamp};
        // A WGC compositor timestamp may be slightly ahead of the controller's
        // current clock. Such a capture remains deferred until its own PTS;
        // only regression of the scheduler clock itself is invalid.
        if (last_clock_pts_ && now_pts_100ns < *last_clock_pts_) {
            return {AdaptiveFrameStatus::RegressingTimestamp};
        }
        last_clock_pts_ = now_pts_100ns;

        if (!encoder_capacity_available) {
            if (pending_opening_ || pending_change_ || heartbeat_is_due(now_pts_100ns)) {
                return {AdaptiveFrameStatus::EncoderUnavailable};
            }
            return {AdaptiveFrameStatus::NoDueSample};
        }

        if (pending_opening_) {
            if (now_pts_100ns < pending_opening_->source_pts_100ns) {
                return {AdaptiveFrameStatus::NoDueSample};
            }
            const Candidate opening = *pending_opening_;
            pending_opening_.reset();
            return schedule(opening, opening.source_pts_100ns,
                            AdaptiveFrameStatus::Scheduled);
        }

        if (pending_change_) {
            if (!active_) return {AdaptiveFrameStatus::InvalidState};
            int64_t earliest = 0;
            if (!checked_add(active_->pts_100ns, next_min_interval_100ns(), earliest)) {
                return {AdaptiveFrameStatus::InvalidBoundary};
            }
            const int64_t scheduled_pts = (std::max)(earliest, pending_change_->source_pts_100ns);
            int64_t heartbeat = 0;
            if (!checked_add(active_->pts_100ns, config_.max_static_interval_100ns, heartbeat)) {
                return {AdaptiveFrameStatus::InvalidBoundary};
            }
            // Do not let a compositor timestamp from the future suppress a
            // heartbeat of the last admitted image. Keep the deferred change
            // and its texture lease until it becomes legally schedulable.
            if (heartbeat < scheduled_pts && now_pts_100ns >= heartbeat) {
                const Candidate last_valid{active_->source_capture_id,
                    active_->source_pts_100ns, AdaptiveFrameKind::StaticHeartbeat};
                return schedule(last_valid, heartbeat, AdaptiveFrameStatus::Scheduled);
            }
            if (now_pts_100ns < scheduled_pts) return {AdaptiveFrameStatus::NoDueSample};

            const Candidate change = *pending_change_;
            pending_change_.reset();
            return schedule(change, scheduled_pts, AdaptiveFrameStatus::Scheduled);
        }

        if (!active_) return {AdaptiveFrameStatus::NoDueSample};
        int64_t deadline = 0;
        if (!checked_add(active_->pts_100ns, config_.max_static_interval_100ns, deadline)) {
            return {AdaptiveFrameStatus::NoDueSample};
        }
        if (now_pts_100ns < deadline) return {AdaptiveFrameStatus::NoDueSample};

        Candidate heartbeat{active_->source_capture_id, active_->source_pts_100ns,
                            AdaptiveFrameKind::StaticHeartbeat};
        return schedule(heartbeat, now_pts_100ns, AdaptiveFrameStatus::Scheduled);
    }

    AdaptiveFrameUpdate pause(int64_t cutoff_pts_100ns) {
        if (!valid_) return {AdaptiveFrameStatus::InvalidConfiguration};
        if (stopped_) return {AdaptiveFrameStatus::Stopped};
        if (paused_) return {AdaptiveFrameStatus::Paused};
        if (cutoff_pts_100ns < 0) return {AdaptiveFrameStatus::InvalidTimestamp};
        if (last_clock_pts_ && cutoff_pts_100ns < *last_clock_pts_) {
            return {AdaptiveFrameStatus::InvalidBoundary};
        }
        AdaptiveFrameUpdate update{AdaptiveFrameStatus::Paused};
        if (active_ && cutoff_pts_100ns < active_->pts_100ns) {
            return {AdaptiveFrameStatus::InvalidBoundary};
        }
        cancel_pending(update);
        if (active_) {
            if (cutoff_pts_100ns == active_->pts_100ns) {
                const auto submission_id = active_->submission_id;
                active_.reset();
                ++update.cancelled_submissions;
                update.cancelled_submission_ids.push_back(submission_id);
            } else {
                auto finalized = close_active(cutoff_pts_100ns);
                if (!finalized) return {AdaptiveFrameStatus::InvalidBoundary};
                record_finalized(update, *finalized);
            }
        }
        paused_at_pts_ = cutoff_pts_100ns;
        last_clock_pts_ = cutoff_pts_100ns;
        paused_ = true;
        return update;
    }

    AdaptiveFrameUpdate resume(int64_t media_pts_100ns, uint64_t retained_capture_id) {
        if (!valid_) return {AdaptiveFrameStatus::InvalidConfiguration};
        if (stopped_) return {AdaptiveFrameStatus::Stopped};
        if (!paused_) return {AdaptiveFrameStatus::InvalidState};
        if (media_pts_100ns < 0) return {AdaptiveFrameStatus::InvalidTimestamp};
        if (media_pts_100ns != paused_at_pts_.value_or(0)) {
            return {AdaptiveFrameStatus::InvalidBoundary};
        }

        ++epoch_;
        paused_ = false;
        last_capture_pts_ = media_pts_100ns;
        latest_capture_pts_ = media_pts_100ns;
        latest_capture_id_ = retained_capture_id;
        Candidate resumed{retained_capture_id, media_pts_100ns, AdaptiveFrameKind::Resume};
        return schedule(resumed, media_pts_100ns, AdaptiveFrameStatus::Scheduled);
    }

    AdaptiveFrameUpdate stop(int64_t cutoff_pts_100ns) {
        if (!valid_) return {AdaptiveFrameStatus::InvalidConfiguration};
        if (stopped_) return {AdaptiveFrameStatus::Stopped};
        if (cutoff_pts_100ns < 0) return {AdaptiveFrameStatus::InvalidTimestamp};
        if (paused_ && cutoff_pts_100ns != paused_at_pts_.value_or(0)) {
            return {AdaptiveFrameStatus::InvalidBoundary};
        }
        if (!paused_ && last_clock_pts_ && cutoff_pts_100ns < *last_clock_pts_) {
            return {AdaptiveFrameStatus::InvalidBoundary};
        }

        AdaptiveFrameUpdate update{AdaptiveFrameStatus::Stopped};
        if (active_ && cutoff_pts_100ns < active_->pts_100ns) {
            return {AdaptiveFrameStatus::InvalidBoundary};
        }
        cancel_pending(update);
        if (active_) {
            if (cutoff_pts_100ns == active_->pts_100ns) {
                const auto submission_id = active_->submission_id;
                active_.reset();
                ++update.cancelled_submissions;
                update.cancelled_submission_ids.push_back(submission_id);
            } else {
                auto finalized = close_active(cutoff_pts_100ns);
                if (!finalized) return {AdaptiveFrameStatus::InvalidBoundary};
                record_finalized(update, *finalized);
            }
        }
        last_clock_pts_ = cutoff_pts_100ns;
        stopped_ = true;
        return update;
    }

private:
    struct Candidate {
        uint64_t source_capture_id = 0;
        int64_t source_pts_100ns = 0;
        AdaptiveFrameKind kind = AdaptiveFrameKind::ContentChange;
    };

    static bool checked_add(int64_t lhs, int64_t rhs, int64_t& result) noexcept {
        if (lhs < 0 || rhs < 0 || lhs > (std::numeric_limits<int64_t>::max)() - rhs) {
            return false;
        }
        result = lhs + rhs;
        return true;
    }

    int64_t minimum_legal_interval_100ns() const noexcept {
        if (config_.max_fps == 0) return 0;
        return (kTicksPerSecond + config_.max_fps - 1) / config_.max_fps;
    }

    int64_t next_min_interval_100ns() const noexcept {
        if (config_.max_fps == 0) return 0;
        const uint64_t numerator = static_cast<uint64_t>(kTicksPerSecond) +
                                   frame_interval_remainder_;
        return static_cast<int64_t>(numerator / config_.max_fps);
    }

    uint64_t count_missed_refreshes(int64_t duration) const noexcept {
        if (duration <= config_.max_static_interval_100ns) return 0;
        return static_cast<uint64_t>((duration - 1) / config_.max_static_interval_100ns);
    }

    void record_finalized(AdaptiveFrameUpdate& update,
                          const AdaptiveVideoSampleTiming& finalized) {
        update.finalized = finalized;
        update.missed_refresh_deadlines = count_missed_refreshes(
            finalized.duration_100ns.value_or(0));
        missed_refresh_deadline_count_ += update.missed_refresh_deadlines;
    }

    bool heartbeat_is_due(int64_t now_pts_100ns) const noexcept {
        if (!active_) return false;
        int64_t deadline = 0;
        return checked_add(active_->pts_100ns, config_.max_static_interval_100ns, deadline) &&
               now_pts_100ns >= deadline;
    }

    AdaptiveFrameUpdate defer_change(const Candidate& candidate,
                                    bool encoder_unavailable = false) {
        if (pending_change_) {
            pending_change_ = candidate;
            ++coalesced_capture_count_;
            AdaptiveFrameUpdate update{AdaptiveFrameStatus::Coalesced};
            update.coalesced_captures = 1;
            return update;
        }
        pending_change_ = candidate;
        return {encoder_unavailable ? AdaptiveFrameStatus::EncoderUnavailable
                                    : AdaptiveFrameStatus::Deferred};
    }

    AdaptiveFrameUpdate schedule(const Candidate& candidate, int64_t pts,
                                 AdaptiveFrameStatus status) {
        if (pts < 0 || next_submission_id_ == 0 ||
            (active_ && (pts <= active_->pts_100ns ||
                         pts - active_->pts_100ns < next_min_interval_100ns()))) {
            return {AdaptiveFrameStatus::InvalidBoundary};
        }
        AdaptiveFrameUpdate update{status};
        if (active_) {
            auto finalized = close_active(pts);
            if (!finalized) return {AdaptiveFrameStatus::InvalidBoundary};
            record_finalized(update, *finalized);
        }
        AdaptiveVideoSampleTiming timing{};
        timing.source_capture_id = candidate.source_capture_id;
        timing.submission_id = next_submission_id_++;
        timing.source_pts_100ns = candidate.source_pts_100ns;
        timing.pts_100ns = pts;
        timing.kind = candidate.kind;
        timing.epoch = epoch_;
        active_ = timing;
        if (update.finalized) {
            frame_interval_remainder_ = static_cast<uint32_t>(
                (static_cast<uint64_t>(kTicksPerSecond) + frame_interval_remainder_) %
                config_.max_fps);
        }
        update.scheduled = timing;
        return update;
    }

    void cancel_pending(AdaptiveFrameUpdate& update) {
        if (pending_opening_) {
            update.cancelled_capture_ids.push_back(pending_opening_->source_capture_id);
            pending_opening_.reset();
            ++update.cancelled_captures;
        }
        if (pending_change_) {
            update.cancelled_capture_ids.push_back(pending_change_->source_capture_id);
            pending_change_.reset();
            ++update.cancelled_captures;
        }
    }

    std::optional<AdaptiveVideoSampleTiming> close_active(int64_t cutoff_pts_100ns) {
        if (!active_ || cutoff_pts_100ns <= active_->pts_100ns) return std::nullopt;
        auto finalized = *active_;
        finalized.duration_100ns = cutoff_pts_100ns - active_->pts_100ns;
        active_.reset();
        return finalized;
    }

    AdaptiveFramePacerConfig config_{};
    bool valid_ = false;
    bool paused_ = false;
    bool stopped_ = false;
    uint64_t epoch_ = 1;
    uint64_t coalesced_capture_count_ = 0;
    uint64_t missed_refresh_deadline_count_ = 0;
    std::optional<int64_t> last_capture_pts_;
    std::optional<int64_t> latest_capture_pts_;
    std::optional<int64_t> last_clock_pts_;
    std::optional<int64_t> paused_at_pts_;
    uint64_t latest_capture_id_ = 0;
    uint64_t next_submission_id_ = 1;
    uint32_t frame_interval_remainder_ = 0;
    std::optional<AdaptiveVideoSampleTiming> active_;
    std::optional<Candidate> pending_opening_;
    std::optional<Candidate> pending_change_;
};

// Owns the retry distinction for the opening image. A failed observation can
// still register that image inside the pacer; in that case retries must call
// advance(), not observe_capture() again with the same source timestamp.
class AdaptiveOpeningAdmission {
public:
    AdaptiveFrameUpdate observe(AdaptiveFramePacer& pacer, uint64_t capture_id,
                                int64_t source_pts_100ns, bool encoder_capacity,
                                int64_t clock_pts_100ns) {
        auto update = pacer.observe_capture(capture_id, source_pts_100ns, false,
                                            encoder_capacity, clock_pts_100ns);
        record(update);
        return update;
    }

    AdaptiveFrameUpdate retry(AdaptiveFramePacer& pacer, uint64_t capture_id,
                              int64_t source_pts_100ns, bool encoder_capacity,
                              int64_t clock_pts_100ns) {
        auto update = registered_with_pacer_
            ? pacer.advance(clock_pts_100ns, encoder_capacity)
            : pacer.observe_capture(capture_id, source_pts_100ns, false,
                                    encoder_capacity, clock_pts_100ns);
        record(update);
        return update;
    }

    bool registered_with_pacer() const noexcept { return registered_with_pacer_; }

private:
    void record(const AdaptiveFrameUpdate& update) noexcept {
        if (update.status == AdaptiveFrameStatus::Scheduled) {
            registered_with_pacer_ = false;
        } else if (update.status == AdaptiveFrameStatus::EncoderUnavailable ||
                   update.status == AdaptiveFrameStatus::FutureCapture ||
                   update.status == AdaptiveFrameStatus::NoDueSample) {
            registered_with_pacer_ = true;
        }
    }

    bool registered_with_pacer_ = false;
};

inline std::optional<int64_t> adaptive_next_wait_deadline(
    bool opening_admission_pending, std::optional<int64_t> video_deadline,
    std::optional<int64_t> audio_deadline) noexcept {
    // Audio cannot be admitted until the opening image establishes the common
    // media origin. An expired audio deadline must not turn that wait into spin.
    if (opening_admission_pending) return std::nullopt;
    if (!video_deadline) return audio_deadline;
    if (!audio_deadline) return video_deadline;
    return (std::min)(*video_deadline, *audio_deadline);
}

} // namespace sr
