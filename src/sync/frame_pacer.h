#pragma once
// frame_pacer.h — authoritative fixed-frame-rate output schedule.

#include <cstdint>
#include <algorithm>
#include <limits>

namespace sr {

// Keep the frame that established the media origin until the first output
// slot is scheduled. Once that opening sample is scheduled, queued captures
// can be coalesced normally to keep latency bounded.
inline constexpr bool should_drain_capture_queue(
    bool media_origin_selected,
    bool first_video_slot_scheduled,
    bool opening_frame_pending) noexcept {
    return !media_origin_selected || first_video_slot_scheduled || !opening_frame_pending;
}

// Stop requests end the regular CFR cadence immediately. The controller may
// keep its worker alive to drain admitted work and submit one final pending
// image only when its CFR slot is on or before the stop cutoff. Shutdown work
// must not create a post-cutoff frame deadline.
inline constexpr bool should_advance_cfr_schedule(bool encode_active, bool recording) {
    return encode_active && recording;
}

// A CFR frame whose input was already admitted before Stop can drain normally.
// A pending frame that has not yet been admitted may only start on or before
// the authoritative stop cutoff.
inline bool cfr_slot_within_stop_cutoff(int64_t slot_pts,
                                        int64_t stop_cutoff_pts) noexcept {
    return slot_pts >= 0 && stop_cutoff_pts >= 0 && slot_pts <= stop_cutoff_pts;
}

inline bool cfr_final_pending_can_submit(bool stopping,
                                         bool encoder_has_capacity,
                                         int64_t slot_pts,
                                         int64_t stop_cutoff_pts) noexcept {
    return stopping && encoder_has_capacity &&
           cfr_slot_within_stop_cutoff(slot_pts, stop_cutoff_pts);
}

inline int64_t cfr_final_audio_watermark(int64_t last_video_pts,
                                         uint32_t fps,
                                         int64_t stop_cutoff_pts) noexcept {
    if (last_video_pts < 0) return -1;
    const int64_t frame_duration = 10'000'000LL / (std::max)(1u, fps);
    const int64_t video_end = last_video_pts > (std::numeric_limits<int64_t>::max)() - frame_duration
        ? (std::numeric_limits<int64_t>::max)() : last_video_pts + frame_duration;
    return stop_cutoff_pts >= 0 ? (std::min)(video_end, stop_cutoff_pts) : video_end;
}

inline constexpr bool startup_video_timeout_elapsed(
    bool media_timeline_started, uint64_t elapsed_ms, uint64_t timeout_ms) noexcept {
    return !media_timeline_started && elapsed_ms >= timeout_ms;
}

// Fixed-rate output clock. Capture arrivals only replace the pending image;
// this clock is the sole authority that decides when a video sample is emitted.
class FixedFramePacer {
public:
    struct SkippedSlots {
        uint64_t count = 0;
        int64_t first_deadline_pts = 0;
        int64_t last_deadline_pts = 0;
    };

    explicit FixedFramePacer(uint32_t fps = 30) { set_fps(fps); }

    void set_fps(uint32_t fps) {
        fps_ = (std::max)(1u, fps);
        reset();
        repeats_ = 0;
        skipped_ = 0;
        last_skipped_ = {};
    }

    void begin(int64_t first_pts) {
        started_ = true;
        origin_pts_ = first_pts;
        next_slot_ = 0;
        startup_bootstrap_active_ = false;
        startup_backfilled_slots_ = 0;
        last_skipped_ = {};
    }

    // Initial startup may finish after several CFR deadlines. Backfill those
    // slots with the first usable image so mux timestamps remain evenly spaced.
    // This grace is explicit and is never enabled by pause/resume reanchoring.
    void begin_startup(int64_t first_pts) {
        begin(first_pts);
        startup_bootstrap_active_ = true;
    }

    void reset() {
        started_ = false;
        origin_pts_ = 0;
        next_slot_ = 0;
        startup_bootstrap_active_ = false;
        startup_backfilled_slots_ = 0;
        last_skipped_ = {};
    }

    bool started() const { return started_; }
    bool startup_bootstrap_active() const { return startup_bootstrap_active_; }
    uint64_t startup_backfilled_slots() const { return startup_backfilled_slots_; }
    uint64_t startup_backfill_limit_slots() const { return fps_; }
    int64_t next_deadline() const {
        return started_ ? deadline_for_slot(next_slot_) : (std::numeric_limits<int64_t>::max)();
    }
    bool output_due(int64_t now_pts) const {
        return started_ && now_pts >= next_deadline();
    }

    // Returns -1 when no output is due. During the explicit initial bootstrap,
    // each elapsed CFR slot is emitted in order using the opening image. After
    // bootstrap, emits only the latest due slot and counts earlier slots.
    int64_t emit_due(int64_t now_pts, bool has_new_frame) {
        last_skipped_ = {};
        if (!output_due(now_pts)) return -1;

        const int64_t elapsed = now_pts - origin_pts_;
        const uint64_t whole_seconds = static_cast<uint64_t>(elapsed / kTicksPerSecond);
        const uint64_t remainder = static_cast<uint64_t>(elapsed % kTicksPerSecond);
        // Deadlines use floor(slot * ticks / fps). Invert that exact rule:
        // the greatest slot whose floored deadline is <= elapsed is
        // floor((((elapsed + 1) * fps) - 1) / ticks). The split form avoids
        // multiplying the full elapsed timestamp and handles 30-FPS rounding.
        const uint64_t due_slot = whole_seconds * fps_ +
            (remainder * fps_ + fps_ - 1) / kTicksPerSecond;

        if (startup_bootstrap_active_) {
            // Startup grace is capped at one second of CFR slots. If the
            // encoder still cannot catch up after that budget, abandon the
            // stale opening slots and resume strict missed-slot accounting.
            if (next_slot_ < startup_backfill_limit_slots()) {
                if (next_slot_ > 0) ++startup_backfilled_slots_;
                const int64_t output_pts = emit_current_slot(has_new_frame);
                startup_bootstrap_active_ = next_slot_ < startup_backfill_limit_slots() &&
                                            output_due(now_pts);
                return output_pts;
            }
            startup_bootstrap_active_ = false;
        }

        if (due_slot > next_slot_) {
            last_skipped_.count = due_slot - next_slot_;
            last_skipped_.first_deadline_pts = deadline_for_slot(next_slot_);
            last_skipped_.last_deadline_pts = deadline_for_slot(due_slot - 1);
            skipped_ += last_skipped_.count;
            next_slot_ = due_slot;
        }

        return emit_current_slot(has_new_frame);
    }

    // Drain one newest captured image during stop if it arrived before its
    // next nominal slot. This prevents it being silently left in the queue.
    int64_t emit_next(bool has_new_frame) {
        last_skipped_ = {};
        const int64_t output_pts = emit_current_slot(has_new_frame);
        startup_bootstrap_active_ = false;
        return output_pts;
    }

    const SkippedSlots& last_skipped_slots() const { return last_skipped_; }

private:
    int64_t emit_current_slot(bool has_new_frame) {
        if (!started_) return -1;
        const int64_t result = deadline_for_slot(next_slot_);
        if (!has_new_frame) ++repeats_;
        ++next_slot_;
        return result;
    }

public:

    uint64_t emitted_repeats() const { return repeats_; }
    uint64_t skipped_slots() const { return skipped_; }
    uint32_t fps() const { return fps_; }

private:
    int64_t deadline_for_slot(uint64_t slot) const {
        return origin_pts_ + static_cast<int64_t>(slot * kTicksPerSecond / fps_);
    }

    static constexpr uint64_t kTicksPerSecond = 10'000'000;
    uint32_t fps_ = 30;
    bool started_ = false;
    int64_t origin_pts_ = 0;
    uint64_t next_slot_ = 0;
    uint64_t repeats_ = 0;
    uint64_t skipped_ = 0;
    bool startup_bootstrap_active_ = false;
    uint64_t startup_backfilled_slots_ = 0;
    SkippedSlots last_skipped_{};
};

} // namespace sr
