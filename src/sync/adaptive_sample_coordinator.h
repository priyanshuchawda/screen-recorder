#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <vector>

#include "sync/adaptive_frame_pacer.h"

namespace sr {

enum class AdaptiveSampleCoordinatorStatus : uint8_t {
    Accepted,
    Ready,
    Cancelled,
    InvalidConfiguration,
    InvalidTimestamp,
    InvalidDuration,
    DuplicateSubmission,
    DuplicateOutput,
    UnknownSubmission,
    StaleEpoch,
    NonMonotonicPts,
    TimelineGap,
    OutputTimestampMismatch,
    PendingSamplesLimit,
    RetainedBytesLimit,
};

struct AdaptiveSampleCancellation {
    uint64_t submission_id = 0;
    uint64_t source_capture_id = 0;
    uint64_t epoch = 0;
    uint64_t retained_allocation_bytes = 0;
};

struct AdaptiveSampleCancellationResult {
    AdaptiveSampleCoordinatorStatus status = AdaptiveSampleCoordinatorStatus::UnknownSubmission;
    std::optional<AdaptiveSampleCancellation> cancelled;
};

struct AdaptiveSampleCoordinatorConfig {
    size_t max_pending_samples = 4;
    uint64_t max_retained_bytes = 32 * 1024 * 1024;
    int64_t max_unresolved_age_100ns = 10'000'000;
    int64_t max_audio_lead_100ns = 20'000'000;
};

template <typename EncodedPayload>
struct CoordinatedAdaptiveVideoSample {
    AdaptiveVideoSampleTiming timing{};
    std::shared_ptr<EncodedPayload> payload;
    uint64_t retained_allocation_bytes = 0;
};

// Bounded join of scheduler metadata and asynchronous encoder output. A video
// sample can transfer to its consumer only after both its duration and output
// are known. The component carries ownership via shared_ptr and never drops an
// unmatched event implicitly.
template <typename EncodedPayload>
class AdaptiveSampleCoordinator {
public:
    explicit AdaptiveSampleCoordinator(AdaptiveSampleCoordinatorConfig config)
        : config_(config), valid_(config.max_pending_samples > 0 &&
                                 config.max_retained_bytes > 0 &&
                                 config.max_unresolved_age_100ns > 0 &&
                                 config.max_audio_lead_100ns >= 0) {}

    bool valid() const noexcept { return valid_; }
    size_t pending_samples() const noexcept { return pending_.size(); }
    uint64_t retained_bytes() const noexcept { return retained_bytes_; }
    size_t pending_high_watermark() const noexcept { return pending_high_watermark_; }
    uint64_t retained_bytes_high_watermark() const noexcept {
        return retained_bytes_high_watermark_;
    }
    int64_t unresolved_age_high_watermark_100ns() const noexcept {
        return unresolved_age_high_watermark_100ns_;
    }
    uint64_t epoch() const noexcept { return epoch_; }
    std::optional<int64_t> earliest_unresolved_pts() const noexcept {
        if (pending_.empty()) return std::nullopt;
        int64_t earliest = (std::numeric_limits<int64_t>::max)();
        for (const auto& [id, item] : pending_) {
            (void)id;
            earliest = (std::min)(earliest, item.timing.pts_100ns);
        }
        return earliest;
    }
    int64_t audio_admission_limit_100ns() const noexcept {
        const auto anchor = audio_anchor_pts();
        if (!anchor || *anchor > (std::numeric_limits<int64_t>::max)() -
                                     config_.max_audio_lead_100ns) {
            return (std::numeric_limits<int64_t>::max)();
        }
        return *anchor + config_.max_audio_lead_100ns;
    }
    bool has_output(uint64_t submission_id) const noexcept {
        const auto it = pending_.find(submission_id);
        return it != pending_.end() && static_cast<bool>(it->second.payload);
    }
    bool has_duration(uint64_t submission_id) const noexcept {
        const auto it = pending_.find(submission_id);
        return it != pending_.end() && it->second.timing.duration_100ns.has_value();
    }

    AdaptiveSampleCoordinatorStatus register_submission(
        AdaptiveVideoSampleTiming timing, int64_t now_100ns) {
        if (!valid_) return AdaptiveSampleCoordinatorStatus::InvalidConfiguration;
        if (now_100ns < 0 || timing.pts_100ns < 0 || timing.source_pts_100ns < 0) {
            return AdaptiveSampleCoordinatorStatus::InvalidTimestamp;
        }
        if (timing.epoch != epoch_) return AdaptiveSampleCoordinatorStatus::StaleEpoch;
        if (timing.submission_id == 0 || timing.submission_id <= last_submission_id_ ||
            pending_.contains(timing.submission_id)) {
            return AdaptiveSampleCoordinatorStatus::DuplicateSubmission;
        }
        if (last_video_pts_ && timing.pts_100ns <= *last_video_pts_) {
            return AdaptiveSampleCoordinatorStatus::NonMonotonicPts;
        }
        if (last_video_pts_ && (!next_video_pts_ || timing.pts_100ns != *next_video_pts_)) {
            return AdaptiveSampleCoordinatorStatus::TimelineGap;
        }
        if (timing.duration_100ns.has_value()) {
            return AdaptiveSampleCoordinatorStatus::InvalidDuration;
        }
        if (pending_.size() >= config_.max_pending_samples) {
            return AdaptiveSampleCoordinatorStatus::PendingSamplesLimit;
        }

        Pending item{};
        item.timing = timing;
        item.registered_at_100ns = now_100ns;
        pending_.emplace(timing.submission_id, std::move(item));
        last_submission_id_ = timing.submission_id;
        last_video_pts_ = timing.pts_100ns;
        update_high_watermarks(now_100ns);
        return AdaptiveSampleCoordinatorStatus::Accepted;
    }

    AdaptiveSampleCoordinatorStatus finalize_duration(uint64_t submission_id,
                                                       uint64_t epoch,
                                                       int64_t duration_100ns,
                                                       int64_t now_100ns) {
        if (!valid_) return AdaptiveSampleCoordinatorStatus::InvalidConfiguration;
        auto it = pending_.find(submission_id);
        if (it == pending_.end()) {
            return epoch != epoch_ ? AdaptiveSampleCoordinatorStatus::StaleEpoch
                                   : AdaptiveSampleCoordinatorStatus::UnknownSubmission;
        }
        if (epoch != it->second.timing.epoch) return AdaptiveSampleCoordinatorStatus::StaleEpoch;
        if (now_100ns < 0) return AdaptiveSampleCoordinatorStatus::InvalidTimestamp;
        if (duration_100ns <= 0 || it->second.timing.duration_100ns.has_value()) {
            return AdaptiveSampleCoordinatorStatus::InvalidDuration;
        }
        it->second.timing.duration_100ns = duration_100ns;
        int64_t end_pts = 0;
        if (it->second.timing.pts_100ns >
            (std::numeric_limits<int64_t>::max)() - duration_100ns) {
            it->second.timing.duration_100ns.reset();
            return AdaptiveSampleCoordinatorStatus::InvalidDuration;
        }
        end_pts = it->second.timing.pts_100ns + duration_100ns;
        if (submission_id == last_submission_id_) next_video_pts_ = end_pts;
        update_high_watermarks(now_100ns);
        return is_ready(it->second) ? AdaptiveSampleCoordinatorStatus::Ready
                                    : AdaptiveSampleCoordinatorStatus::Accepted;
    }

    AdaptiveSampleCoordinatorStatus accept_output(uint64_t submission_id,
                                                   uint64_t epoch,
                                                   int64_t output_pts_100ns,
                                                   std::shared_ptr<EncodedPayload> payload,
                                                   uint64_t retained_allocation_bytes,
                                                   int64_t now_100ns) {
        if (!valid_) return AdaptiveSampleCoordinatorStatus::InvalidConfiguration;
        auto it = pending_.find(submission_id);
        if (it == pending_.end()) {
            return epoch != epoch_ ? AdaptiveSampleCoordinatorStatus::StaleEpoch
                                   : AdaptiveSampleCoordinatorStatus::UnknownSubmission;
        }
        if (epoch != it->second.timing.epoch) return AdaptiveSampleCoordinatorStatus::StaleEpoch;
        if (now_100ns < 0 || output_pts_100ns < 0) {
            return AdaptiveSampleCoordinatorStatus::InvalidTimestamp;
        }
        if (it->second.payload) return AdaptiveSampleCoordinatorStatus::DuplicateOutput;
        if (output_pts_100ns != it->second.timing.pts_100ns) {
            return AdaptiveSampleCoordinatorStatus::OutputTimestampMismatch;
        }
        if (!payload || retained_allocation_bytes == 0) {
            return AdaptiveSampleCoordinatorStatus::InvalidConfiguration;
        }
        if (retained_allocation_bytes > config_.max_retained_bytes - retained_bytes_) {
            return AdaptiveSampleCoordinatorStatus::RetainedBytesLimit;
        }
        it->second.payload = std::move(payload);
        it->second.retained_allocation_bytes = retained_allocation_bytes;
        retained_bytes_ += retained_allocation_bytes;
        update_high_watermarks(now_100ns);
        return is_ready(it->second) ? AdaptiveSampleCoordinatorStatus::Ready
                                    : AdaptiveSampleCoordinatorStatus::Accepted;
    }

    // Only the earliest registered video PTS is eligible. A later encoder
    // completion cannot pass an earlier unresolved sample on the video stream.
    std::optional<CoordinatedAdaptiveVideoSample<EncodedPayload>> take_ready() {
        if (pending_.empty()) return std::nullopt;
        auto earliest = pending_.begin();
        for (auto it = std::next(pending_.begin()); it != pending_.end(); ++it) {
            if (it->second.timing.pts_100ns < earliest->second.timing.pts_100ns) earliest = it;
        }
        if (!is_ready(earliest->second)) return std::nullopt;

        CoordinatedAdaptiveVideoSample<EncodedPayload> result{};
        result.timing = earliest->second.timing;
        result.payload = std::move(earliest->second.payload);
        result.retained_allocation_bytes = earliest->second.retained_allocation_bytes;
        retained_bytes_ -= result.retained_allocation_bytes;
        pending_.erase(earliest);
        return result;
    }

    AdaptiveSampleCancellationResult cancel_submission(uint64_t submission_id,
                                                        uint64_t epoch) {
        auto it = pending_.find(submission_id);
        if (it == pending_.end()) {
            const auto status = epoch != epoch_ ? AdaptiveSampleCoordinatorStatus::StaleEpoch
                                                : AdaptiveSampleCoordinatorStatus::UnknownSubmission;
            return {status, std::nullopt};
        }
        if (epoch != it->second.timing.epoch) {
            return {AdaptiveSampleCoordinatorStatus::StaleEpoch, std::nullopt};
        }
        AdaptiveSampleCancellation cancelled{it->second.timing.submission_id,
            it->second.timing.source_capture_id, it->second.timing.epoch,
            it->second.retained_allocation_bytes};
        retained_bytes_ -= it->second.retained_allocation_bytes;
        pending_.erase(it); // shared_ptr releases encoder output ownership here.
        return {AdaptiveSampleCoordinatorStatus::Cancelled, cancelled};
    }

    // A pause/resume epoch changes the identity used for new submissions, but
    // already-accepted pre-boundary samples remain valid until they drain.
    bool advance_epoch(uint64_t next_epoch) {
        if (next_epoch <= epoch_) return false;
        epoch_ = next_epoch;
        return true;
    }

    // Explicit failure/cancellation path. Every removed submission identity is
    // returned so the caller can account for the exact unresolved work.
    std::vector<AdaptiveSampleCancellation> cancel_all() {
        std::vector<AdaptiveSampleCancellation> cancelled;
        cancelled.reserve(pending_.size());
        for (const auto& [id, item] : pending_) {
            (void)id;
            cancelled.push_back({item.timing.submission_id,
                item.timing.source_capture_id, item.timing.epoch,
                item.retained_allocation_bytes});
        }
        pending_.clear();
        retained_bytes_ = 0;
        return cancelled;
    }

    bool can_admit_audio(int64_t audio_pts_100ns) const noexcept {
        if (audio_pts_100ns < 0) return false;
        const auto anchor = audio_anchor_pts();
        if (!anchor || *anchor > (std::numeric_limits<int64_t>::max)() -
                                     config_.max_audio_lead_100ns) return false;
        return audio_pts_100ns <= *anchor + config_.max_audio_lead_100ns;
    }

    bool can_admit_audio_interval(int64_t audio_pts_100ns,
                                  int64_t duration_100ns) const noexcept {
        if (audio_pts_100ns < 0 || duration_100ns <= 0 ||
            audio_pts_100ns > (std::numeric_limits<int64_t>::max)() - duration_100ns) {
            return false;
        }
        const auto limit = audio_admission_limit_100ns();
        return audio_pts_100ns + duration_100ns <= limit;
    }

    bool has_expired(int64_t now_100ns) const noexcept {
        if (now_100ns < 0) return false;
        for (const auto& [id, item] : pending_) {
            (void)id;
            if (now_100ns >= item.registered_at_100ns &&
                now_100ns - item.registered_at_100ns > config_.max_unresolved_age_100ns) {
                return true;
            }
        }
        return false;
    }

    void observe_time(int64_t now_100ns) noexcept {
        if (now_100ns >= 0) update_high_watermarks(now_100ns);
    }

private:
    struct Pending {
        AdaptiveVideoSampleTiming timing{};
        int64_t registered_at_100ns = 0;
        std::shared_ptr<EncodedPayload> payload;
        uint64_t retained_allocation_bytes = 0;
    };

    static bool is_ready(const Pending& item) noexcept {
        return item.payload && item.timing.duration_100ns.has_value();
    }

    std::optional<int64_t> audio_anchor_pts() const noexcept {
        const auto unresolved = earliest_unresolved_pts();
        if (unresolved) return unresolved;
        if (next_video_pts_) return next_video_pts_;
        if (last_video_pts_) return last_video_pts_;
        return 0; // Pre-opening audio is bounded from the common media origin.
    }

    void update_high_watermarks(int64_t now_100ns) noexcept {
        pending_high_watermark_ = (std::max)(pending_high_watermark_, pending_.size());
        retained_bytes_high_watermark_ =
            (std::max)(retained_bytes_high_watermark_, retained_bytes_);
        for (const auto& [id, item] : pending_) {
            (void)id;
            if (now_100ns >= item.registered_at_100ns) {
                unresolved_age_high_watermark_100ns_ = (std::max)(
                    unresolved_age_high_watermark_100ns_,
                    now_100ns - item.registered_at_100ns);
            }
        }
    }

    AdaptiveSampleCoordinatorConfig config_{};
    bool valid_ = false;
    uint64_t epoch_ = 1;
    uint64_t last_submission_id_ = 0;
    uint64_t retained_bytes_ = 0;
    size_t pending_high_watermark_ = 0;
    uint64_t retained_bytes_high_watermark_ = 0;
    int64_t unresolved_age_high_watermark_100ns_ = 0;
    std::optional<int64_t> last_video_pts_;
    std::optional<int64_t> next_video_pts_;
    std::map<uint64_t, Pending> pending_;
};

} // namespace sr
