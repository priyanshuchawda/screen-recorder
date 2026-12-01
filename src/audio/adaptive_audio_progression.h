#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>

namespace sr {

enum class AdaptiveAudioTimelineStatus : uint8_t {
    Ok,
    InvalidTimestamp,
    InvalidBoundary,
    InvalidState,
};

// Maps the shared pause-aware session clock onto the adaptive audio mixer.
// Video capture establishes the common origin once; audio then advances from
// that clock independently of visual sample cadence, bounded by both the
// reorder margin and the coordinator's audio-admission horizon.
class AdaptiveAudioProgression {
public:
    explicit AdaptiveAudioProgression(int64_t reorder_margin_100ns)
        : reorder_margin_100ns_(reorder_margin_100ns),
          valid_(reorder_margin_100ns >= 0) {}

    bool valid() const noexcept { return valid_; }
    bool started() const noexcept { return origin_session_pts_.has_value(); }
    bool paused() const noexcept { return paused_at_pts_.has_value(); }
    bool stopped() const noexcept { return stopped_; }
    std::optional<int64_t> stop_cutoff_pts() const noexcept { return stop_cutoff_pts_; }

    // Returns the shared-clock deadline at which a complete PCM block is safe
    // after reordering. Admission is checked against the block end before the
    // reorder margin is added; the margin is not media duration or lead.
    std::optional<int64_t> next_block_wakeup_pts(int64_t next_block_pts,
                                                 int64_t block_duration,
                                                 int64_t admission_limit) const noexcept {
        if (!valid_ || next_block_pts < 0 || block_duration <= 0 || admission_limit < 0 ||
            next_block_pts > (std::numeric_limits<int64_t>::max)() - block_duration) {
            return std::nullopt;
        }
        const int64_t block_end = next_block_pts + block_duration;
        if (block_end > admission_limit ||
            block_end > (std::numeric_limits<int64_t>::max)() - reorder_margin_100ns_) {
            return std::nullopt;
        }
        return block_end + reorder_margin_100ns_;
    }

    AdaptiveAudioTimelineStatus begin(int64_t common_session_origin_pts) noexcept {
        if (!valid_) return AdaptiveAudioTimelineStatus::InvalidState;
        if (common_session_origin_pts < 0) return AdaptiveAudioTimelineStatus::InvalidTimestamp;
        if (origin_session_pts_) return AdaptiveAudioTimelineStatus::InvalidState;
        origin_session_pts_ = common_session_origin_pts;
        return AdaptiveAudioTimelineStatus::Ok;
    }

    AdaptiveAudioTimelineStatus pause(int64_t media_cutoff_pts) noexcept {
        if (!started() || stopped_ || paused()) return AdaptiveAudioTimelineStatus::InvalidState;
        if (media_cutoff_pts < 0) return AdaptiveAudioTimelineStatus::InvalidTimestamp;
        if (last_watermark_pts_ && media_cutoff_pts < *last_watermark_pts_) {
            return AdaptiveAudioTimelineStatus::InvalidBoundary;
        }
        paused_at_pts_ = media_cutoff_pts;
        return AdaptiveAudioTimelineStatus::Ok;
    }

    AdaptiveAudioTimelineStatus resume(int64_t media_boundary_pts) noexcept {
        if (!paused_at_pts_ || stopped_) return AdaptiveAudioTimelineStatus::InvalidState;
        if (media_boundary_pts < 0) return AdaptiveAudioTimelineStatus::InvalidTimestamp;
        if (media_boundary_pts != *paused_at_pts_) return AdaptiveAudioTimelineStatus::InvalidBoundary;
        paused_at_pts_.reset();
        return AdaptiveAudioTimelineStatus::Ok;
    }

    AdaptiveAudioTimelineStatus stop(int64_t media_cutoff_pts) noexcept {
        if (!started() || stopped_) return AdaptiveAudioTimelineStatus::InvalidState;
        if (media_cutoff_pts < 0) return AdaptiveAudioTimelineStatus::InvalidTimestamp;
        if (paused_at_pts_ && media_cutoff_pts != *paused_at_pts_) {
            return AdaptiveAudioTimelineStatus::InvalidBoundary;
        }
        if (!paused_at_pts_ && last_watermark_pts_ && media_cutoff_pts < *last_watermark_pts_) {
            return AdaptiveAudioTimelineStatus::InvalidBoundary;
        }
        stop_cutoff_pts_ = media_cutoff_pts;
        stopped_ = true;
        return AdaptiveAudioTimelineStatus::Ok;
    }

    std::optional<int64_t> safe_watermark(int64_t shared_session_now_pts,
                                          int64_t coordinator_audio_limit_pts) noexcept {
        if (!started() || shared_session_now_pts < *origin_session_pts_ ||
            coordinator_audio_limit_pts < 0) return std::nullopt;
        int64_t media_now = shared_session_now_pts - *origin_session_pts_;
        if (paused_at_pts_) media_now = (std::min)(media_now, *paused_at_pts_);
        if (stop_cutoff_pts_) media_now = (std::min)(media_now, *stop_cutoff_pts_);
        const int64_t reordered = (std::max)(int64_t{0}, media_now - reorder_margin_100ns_);
        const int64_t watermark = (std::min)(reordered, coordinator_audio_limit_pts);
        if (last_watermark_pts_ && watermark < *last_watermark_pts_) {
            return last_watermark_pts_;
        }
        last_watermark_pts_ = watermark;
        return watermark;
    }

private:
    int64_t reorder_margin_100ns_ = 0;
    bool valid_ = false;
    bool stopped_ = false;
    std::optional<int64_t> origin_session_pts_;
    std::optional<int64_t> paused_at_pts_;
    std::optional<int64_t> stop_cutoff_pts_;
    std::optional<int64_t> last_watermark_pts_;
};

} // namespace sr
