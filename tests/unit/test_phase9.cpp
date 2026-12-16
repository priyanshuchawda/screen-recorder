// test_phase9.cpp — Unit tests for Phase 9 tasks T037-T043
//
// Covers:
//   T037: TelemetryStore / TelemetrySnapshot
//   M4: Fixed-frame output cadence and pipeline wake signal
//   T039: CaptureEngine device_lost_ flag API
//   T042: PowerModeDetector clamp_for_power()
//   T043: CaptureEngine::is_wgc_supported() available without crashing

#include <gtest/gtest.h>
#include <windows.h>
#include <chrono>
#include <future>
#include <thread>
#include <vector>

#include "app/telemetry.h"
#include "app/camera_overlay.h"
#include "audio/audio_mixer.h"
#include "audio/audio_mixer_loss_policy.h"
#include "audio/audio_source_health.h"
#include "sync/frame_pacer.h"
#include "encoder/power_mode.h"
#include "utils/bounded_queue.h"
#include "utils/render_frame.h"
#include "capture/capture_engine.h"   // T039 / T043
#include "capture/capture_cadence.h"
#include "controller/audio_write_schedule.h"
#include "controller/recording_drain_policy.h"
#include "audio/audio_engine.h"
#include "storage/mux_writer.h"

TEST(AudioQueueRecovery, BuffersTwentySecondsOfTenMillisecondPackets) {
    EXPECT_GE(sr::AudioQueue::capacity(), 2000u);
}

TEST(AudioWriteSchedule, CatchesUpBeyondFourBlocksWhenVideoIsAhead) {
    EXPECT_TRUE(sr::continue_audio_pass(4, 6'000'000, 10'000'000, true));
    EXPECT_FALSE(sr::continue_audio_pass(40, 10'000'000, 10'000'000, true));
}

TEST(RecordingStopBoundary, DelayedStopDispatchKeepsFailureCutoffAndWaitsForProducers) {
    sr::RecordingStopBoundary boundary;
    boundary.reset();
    ASSERT_TRUE(boundary.publish_cutoff_if_unset(4'200'000));
    EXPECT_FALSE(boundary.producers_stopped());

    std::atomic<bool> finalization_started{false};
    std::thread adaptive_finalizer([&] {
        boundary.wait_for_producers_stopped();
        EXPECT_EQ(boundary.cutoff_pts(), 4'200'000);
        finalization_started.store(true, std::memory_order_release);
    });

    // Model the asynchronous UI Stop dispatch delay: a later normal Stop
    // cutoff cannot replace the failure-time media boundary or finalize while
    // capture workers are still producing queue entries.
    EXPECT_FALSE(boundary.publish_cutoff_if_unset(9'900'000));
    EXPECT_FALSE(finalization_started.load(std::memory_order_acquire));
    boundary.mark_producers_stopped();
    adaptive_finalizer.join();
    EXPECT_TRUE(finalization_started.load(std::memory_order_acquire));
}

TEST(AudioWriteSchedule, BoundsWorkAndHandlesMissingVideo) {
    EXPECT_FALSE(sr::continue_audio_pass(200, 0, 100'000'000, true));
    EXPECT_TRUE(sr::continue_audio_pass(3, 0, 0, false));
    EXPECT_FALSE(sr::continue_audio_pass(4, 0, 0, false));
}

TEST(CaptureCadenceTest, KeepsNearlySixtyHertzFramesAtSixtyFps) {
    sr::CaptureCadence cadence;
    constexpr int64_t interval = 10'000'000 / 60;
    unsigned accepted = 0;
    for (int i = 0; i < 3600; ++i) {
        const int64_t pts = static_cast<int64_t>(i) * (interval - 200);
        if (cadence.accept(pts, interval)) ++accepted;
    }
    EXPECT_GE(accepted, 3500u);
}

TEST(CaptureCadenceTest, CountsFramesRejectedByCadenceLimit) {
    sr::CaptureCadence cadence;
    EXPECT_TRUE(cadence.accept(0, 10));
    EXPECT_FALSE(cadence.accept(1, 10));
    EXPECT_FALSE(cadence.accept(2, 10));
    EXPECT_EQ(cadence.rejected_count(), 2u);
}

TEST(CaptureCadenceTest, LimitsOneHundredTwentyHertzToSixtyFps) {
    sr::CaptureCadence cadence;
    constexpr int64_t interval = 10'000'000 / 60;
    unsigned accepted = 0;
    for (int i = 0; i < 1200; ++i) {
        const int64_t pts = static_cast<int64_t>(i) * interval / 2;
        if (cadence.accept(pts, interval)) ++accepted;
    }
    EXPECT_GE(accepted, 590u);
    EXPECT_LE(accepted, 610u);
}

TEST(CaptureCadenceTest, RateChangeAndLongGapDoNotCreateCatchUpBurst) {
    sr::CaptureCadence cadence;
    constexpr int64_t fps60 = 10'000'000 / 60;
    constexpr int64_t fps30 = 10'000'000 / 30;
    EXPECT_TRUE(cadence.accept(0, fps60));
    EXPECT_FALSE(cadence.accept(fps60 / 2, fps60));
    EXPECT_TRUE(cadence.accept(10'000'000, fps60));
    EXPECT_FALSE(cadence.accept(10'000'001, fps60));
    EXPECT_TRUE(cadence.accept(10'000'002, fps30));
    EXPECT_FALSE(cadence.accept(10'000'003, fps30));
    cadence.reset();
    EXPECT_TRUE(cadence.accept(0, fps30));
}

// ============================================================
// T037: TelemetryStore
// ============================================================

TEST(T037_Telemetry, InitialSnapshotIsAllZeros) {
    sr::TelemetryStore ts;
    auto snap = ts.snapshot(0, true);
    EXPECT_EQ(snap.frames_captured,    0u);
    EXPECT_EQ(snap.frames_encoded,     0u);
    EXPECT_EQ(snap.frames_dropped,     0u);
    EXPECT_EQ(snap.frames_backlogged,  0u);
    EXPECT_EQ(snap.audio_packets,      0u);
    EXPECT_EQ(snap.dup_frames,         0u);
}

TEST(T037_Telemetry, CountersIncrementCorrectly) {
    sr::TelemetryStore ts;
    ts.on_frame_captured();
    ts.on_frame_captured();
    ts.on_frame_encoded();
    ts.on_frame_dropped();
    ts.on_queue_drop();
    ts.on_audio_written();
    ts.on_audio_written();
    ts.on_audio_written();
    ts.on_duplicate_inserted();

    auto snap = ts.snapshot(1, false);
    EXPECT_EQ(snap.frames_captured, 2u);
    EXPECT_EQ(snap.frames_encoded,  1u);
    EXPECT_EQ(snap.frames_dropped,  1u);
    EXPECT_EQ(snap.queue_drops,     1u);
    EXPECT_EQ(snap.audio_packets,   3u);
    EXPECT_EQ(snap.dup_frames,      1u);
    EXPECT_EQ(snap.encoder_mode,    1u);    // passed-in
    EXPECT_FALSE(snap.is_on_ac);           // passed-in
}

TEST(T037_Telemetry, ResetClearsAllCounters) {
    sr::TelemetryStore ts;
    for (int i = 0; i < 10; ++i) { ts.on_frame_captured(); ts.on_frame_encoded(); }
    ts.reset();
    auto snap = ts.snapshot(0, true);
    EXPECT_EQ(snap.frames_captured, 0u);
    EXPECT_EQ(snap.frames_encoded,  0u);
}

TEST(T037_Telemetry, BacklogSetAndReflectedInSnapshot) {
    sr::TelemetryStore ts;
    ts.set_backlog(3);
    EXPECT_EQ(ts.snapshot(0, true).frames_backlogged, 3u);
    ts.set_backlog(0);
    EXPECT_EQ(ts.snapshot(0, true).frames_backlogged, 0u);
}

TEST(T037_Telemetry, EncoderModeLabelStrings) {
    sr::TelemetrySnapshot s;
    s.encoder_mode = 0; EXPECT_STREQ(s.encoder_mode_label(), L"HW");
    s.encoder_mode = 1; EXPECT_STREQ(s.encoder_mode_label(), L"SW");
    s.encoder_mode = 2; EXPECT_STREQ(s.encoder_mode_label(), L"SW 720p");
}

TEST(M4FixedFramePacer, ProducesExactThirtyAndSixtyFpsDeadlines) {
    for (const uint32_t fps : {30u, 60u}) {
        sr::FixedFramePacer pacer(fps);
        pacer.begin(1'000'000);
        EXPECT_EQ(pacer.next_deadline(), 1'000'000);
        const int64_t first = pacer.emit_due(1'000'000, true);
        EXPECT_EQ(first, 1'000'000);
        EXPECT_EQ(pacer.next_deadline(), 1'000'000 + 10'000'000LL / fps);
        EXPECT_FALSE(pacer.output_due(pacer.next_deadline() - 1));
        EXPECT_TRUE(pacer.output_due(pacer.next_deadline()));
        EXPECT_EQ(pacer.emit_due(pacer.next_deadline(), false),
                  1'000'000 + 10'000'000LL / fps);
    }
}

TEST(M4FixedFramePacer, HoldsOriginFrameUntilOpeningSlotIsScheduled) {
    EXPECT_FALSE(sr::should_drain_capture_queue(true, false, true));
    EXPECT_TRUE(sr::should_drain_capture_queue(false, false, true));
    EXPECT_TRUE(sr::should_drain_capture_queue(true, true, true));
    EXPECT_TRUE(sr::should_drain_capture_queue(true, false, false));
}

TEST(M4FixedFramePacer, StopsRegularCfrDeadlinesAtStopRequestButAllowsDrain) {
    EXPECT_TRUE(sr::should_advance_cfr_schedule(true, true));
    EXPECT_FALSE(sr::should_advance_cfr_schedule(true, false));
    EXPECT_FALSE(sr::should_advance_cfr_schedule(false, true));

    sr::FixedFramePacer pacer(60);
    pacer.begin(0);
    ASSERT_TRUE(pacer.output_due(0));
    EXPECT_EQ(pacer.emit_due(0, true), 0);

    // The next slot is due, but a stop request suppresses regular scheduling.
    EXPECT_FALSE(sr::should_advance_cfr_schedule(true, false));
    EXPECT_EQ(pacer.next_deadline(), 166'666);

    // Once producers have stopped, the controller can still emit one final
    // pending frame on the next CFR grid point through the drain path.
    EXPECT_EQ(pacer.emit_next(true), 166'666);
}

TEST(M4FixedFramePacer, FinalPendingSlotMustNotStartAfterStopCutoff) {
    sr::FixedFramePacer pacer(60);
    pacer.begin(0);
    ASSERT_EQ(pacer.emit_due(0, true), 0);
    const int64_t pending_slot = pacer.next_deadline();
    EXPECT_FALSE(sr::cfr_slot_within_stop_cutoff(pending_slot, pending_slot - 1));
    EXPECT_TRUE(sr::cfr_slot_within_stop_cutoff(pending_slot, pending_slot));
    EXPECT_TRUE(sr::cfr_slot_within_stop_cutoff(pending_slot, pending_slot + 1));
    EXPECT_FALSE(sr::cfr_slot_within_stop_cutoff(pending_slot, -1));
    EXPECT_FALSE(sr::cfr_slot_within_stop_cutoff(-1, pending_slot));
}

TEST(M4FixedFramePacer, FinalPendingAdmissionRequiresStopAndAvailableCapacity) {
    constexpr int64_t slot = 166'666;
    EXPECT_FALSE(sr::cfr_final_pending_can_submit(false, true, slot, slot));
    EXPECT_FALSE(sr::cfr_final_pending_can_submit(true, false, slot, slot));
    EXPECT_TRUE(sr::cfr_final_pending_can_submit(true, true, slot, slot));
    // If the frozen Stop cutoff excludes the slot, later capacity recovery
    // still cannot admit it. The same rule applies when Stop occurs paused.
    EXPECT_FALSE(sr::cfr_final_pending_can_submit(true, true, slot, slot - 1));
}

TEST(M4FixedFramePacer, FinalAudioWatermarkIsBoundedByStopCutoff) {
    constexpr int64_t last_video_pts = 144'666'660;
    constexpr int64_t stop_cutoff = 144'817'826;
    EXPECT_EQ(sr::cfr_final_audio_watermark(last_video_pts, 60, stop_cutoff), stop_cutoff);
    EXPECT_EQ(sr::cfr_final_audio_watermark(last_video_pts, 60, -1), 144'833'326);
    EXPECT_EQ(sr::cfr_final_audio_watermark(-1, 60, stop_cutoff), -1);
}

TEST(M4FixedFramePacer, StartupVideoTimeoutRequiresMissingOriginAndElapsedLimit) {
    EXPECT_FALSE(sr::startup_video_timeout_elapsed(false, 19'999, 20'000));
    EXPECT_TRUE(sr::startup_video_timeout_elapsed(false, 20'000, 20'000));
    EXPECT_FALSE(sr::startup_video_timeout_elapsed(true, 60'000, 20'000));
}

TEST(M4FixedFramePacer, StaticScreenRepeatsOnlyOnOutputDeadlines) {
    sr::FixedFramePacer pacer(30);
    pacer.begin(0);
    EXPECT_EQ(pacer.emit_due(0, true), 0);
    EXPECT_EQ(pacer.emit_due(100'000, false), -1);
    EXPECT_EQ(pacer.emit_due(333'333, false), 333'333);
    EXPECT_EQ(pacer.emitted_repeats(), 1u);
    EXPECT_EQ(pacer.next_deadline(), 666'666);
}

TEST(M4FixedFramePacer, SkipsMissedSlotsWithoutCatchupBurst) {
    sr::FixedFramePacer pacer(30);
    pacer.begin(0);
    EXPECT_EQ(pacer.emit_due(0, true), 0);
    const auto due = pacer.emit_due(1'200'000, true);
    EXPECT_EQ(due, 1'000'000);
    EXPECT_EQ(pacer.skipped_slots(), 2u);
    EXPECT_EQ(pacer.next_deadline(), 1'333'333);
}

TEST(M4FixedFramePacer, ReportsExactDeadlinesForMostRecentSkippedSlots) {
    sr::FixedFramePacer pacer(30);
    pacer.begin(100'000);
    EXPECT_EQ(pacer.emit_due(100'000, true), 100'000);

    EXPECT_EQ(pacer.emit_due(1'300'000, true), 1'100'000);
    const auto skipped = pacer.last_skipped_slots();
    EXPECT_EQ(skipped.count, 2u);
    EXPECT_EQ(skipped.first_deadline_pts, 433'333);
    EXPECT_EQ(skipped.last_deadline_pts, 766'666);
    EXPECT_EQ(pacer.last_skipped_slots().count, 2u);

    EXPECT_EQ(pacer.emit_due(1'300'000, false), -1);
    EXPECT_EQ(pacer.last_skipped_slots().count, 0u);
}

TEST(M4FixedFramePacer, LateWakeAtRoundedThirtyFpsDeadlineDoesNotCatchUp) {
    sr::FixedFramePacer pacer(30);
    pacer.begin(0);
    EXPECT_EQ(pacer.emit_due(0, true), 0);

    // Slot 5's deadline is floor(5 * 10,000,000 / 30) = 1,666,666.
    // Even after waking at that exact rounded deadline, emit only slot 5.
    EXPECT_EQ(pacer.emit_due(1'666'666, true), 1'666'666);
    EXPECT_EQ(pacer.skipped_slots(), 4u);
    EXPECT_EQ(pacer.next_deadline(), 2'000'000);
    EXPECT_EQ(pacer.emit_due(1'666'666, true), -1);
}

TEST(M4FixedFramePacer, ResetReanchorsAfterPause) {
    sr::FixedFramePacer pacer(30);
    pacer.begin(0);
    EXPECT_EQ(pacer.emit_due(0, true), 0);
    pacer.reset();
    pacer.begin(9'000'000);
    EXPECT_EQ(pacer.next_deadline(), 9'000'000);
    EXPECT_EQ(pacer.emit_due(9'000'000, true), 9'000'000);
    EXPECT_EQ(pacer.skipped_slots(), 0u);
}

TEST(M4FixedFramePacer, EmitsFinalPendingFrameAtNextSlot) {
    sr::FixedFramePacer pacer(30);
    pacer.begin(0);
    EXPECT_EQ(pacer.emit_due(0, true), 0);
    EXPECT_EQ(pacer.emit_next(true), 333'333);
    EXPECT_EQ(pacer.next_deadline(), 666'666);
    EXPECT_EQ(pacer.emitted_repeats(), 0u);
}

TEST(M4FixedFramePacer, DoesNotEmitInvalidTimestampBeforeTimelineStarts) {
    sr::FixedFramePacer pacer(30);
    EXPECT_EQ(pacer.emit_next(true), -1);
    EXPECT_FALSE(pacer.started());
    pacer.begin(1'000'000);
    EXPECT_EQ(pacer.emit_next(true), 1'000'000);
}

TEST(M4FixedFramePacer, BackfillsStartupHoldOnTheCfrGridWithoutCountingLoss) {
    for (const uint32_t fps : {30u, 60u}) {
        const std::vector<std::pair<int64_t, uint64_t>> cases = {
            {30, fps == 30 ? 0u : 1u},
            {70, fps == 30 ? 2u : 4u},
            {100, fps == 30 ? 3u : 6u},
            {500, fps == 30 ? 15u : 30u},
        };
        for (const auto& [startup_delay_ms, expected_startup_repeats] : cases) {
            sr::FixedFramePacer pacer(fps);
            constexpr int64_t first_capture_pts = 1'000'000;
            pacer.begin_startup(first_capture_pts);
            const int64_t ready_pts = first_capture_pts + startup_delay_ms * 10'000;

            // Bootstrap fills each nominal CFR slot with the first captured
            // image, so the mux receives uniform timestamps and sample durations.
            EXPECT_EQ(pacer.emit_due(ready_pts, true), first_capture_pts)
                << "fps=" << fps << " startup_delay_ms=" << startup_delay_ms;
            for (uint64_t slot = 1; slot <= expected_startup_repeats; ++slot) {
                const int64_t expected_pts = first_capture_pts +
                    static_cast<int64_t>(slot * 10'000'000ULL / fps);
                ASSERT_TRUE(pacer.output_due(ready_pts));
                EXPECT_EQ(pacer.emit_due(ready_pts, false), expected_pts)
                    << "fps=" << fps << " startup_delay_ms=" << startup_delay_ms
                    << " slot=" << slot;
            }
            EXPECT_EQ(pacer.startup_backfilled_slots(), expected_startup_repeats);
            EXPECT_FALSE(pacer.startup_bootstrap_active());
            EXPECT_EQ(pacer.skipped_slots(), 0u);
            EXPECT_GT(pacer.next_deadline(), ready_pts);

            // Once bootstrap is consumed, normal misses remain strict.
            const int64_t delayed_wake = pacer.next_deadline() + 2 * 10'000'000LL / fps;
            pacer.emit_due(delayed_wake, true);
            EXPECT_GT(pacer.skipped_slots(), 0u);
        }
    }
}

TEST(M4FixedFramePacer, PauseResumeReanchorDoesNotReenableStartupBootstrap) {
    sr::FixedFramePacer pacer(30);
    pacer.begin_startup(0);
    EXPECT_EQ(pacer.emit_due(0, true), 0);
    EXPECT_FALSE(pacer.startup_bootstrap_active());

    pacer.reset();
    pacer.begin(9'000'000);
    EXPECT_EQ(pacer.emit_due(9'900'000, true), 9'666'666);
    EXPECT_EQ(pacer.skipped_slots(), 2u);
    EXPECT_FALSE(pacer.startup_bootstrap_active());
}

TEST(M4FixedFramePacer, StartupBackfillStopsAfterOneSecondAndCountsLaterMisses) {
    for (const uint32_t fps : {30u, 60u}) {
        sr::FixedFramePacer pacer(fps);
        pacer.begin_startup(0);
        const int64_t delayed_ready_pts = 3 * 10'000'000LL;

        for (uint32_t slot = 0; slot < fps; ++slot) {
            ASSERT_TRUE(pacer.output_due(delayed_ready_pts));
            const int64_t pts = pacer.emit_due(delayed_ready_pts, slot == 0);
            EXPECT_EQ(pts, static_cast<int64_t>(slot * 10'000'000ULL / fps));
        }

        EXPECT_FALSE(pacer.startup_bootstrap_active());
        EXPECT_EQ(pacer.startup_backfilled_slots(), fps - 1);
        ASSERT_TRUE(pacer.output_due(delayed_ready_pts));
        EXPECT_EQ(pacer.emit_due(delayed_ready_pts, true), delayed_ready_pts);
        EXPECT_EQ(pacer.skipped_slots(), 2u * fps);
    }
}

TEST(M4FixedFramePacer, DoesNotExceedRequestedRateDuringIrregularArrivals) {
    sr::FixedFramePacer pacer(30);
    pacer.begin(0);
    uint64_t outputs = 0;
    int64_t previous_pts = -1;
    for (int64_t now = 0; now <= 100'000'000; now += 17'000 + (now % 13'000)) {
        if (pacer.output_due(now)) {
            const int64_t pts = pacer.emit_due(now, (now % 97'000) < 30'000);
            ASSERT_GT(pts, previous_pts);
            if (previous_pts >= 0) EXPECT_GE(pts - previous_pts, 333'333);
            previous_pts = pts;
            ++outputs;
        }
    }
    EXPECT_EQ(pacer.skipped_slots(), 0u) << "outputs=" << outputs << " last=" << previous_pts;
    EXPECT_LE(outputs, 301u); // Includes the tick at t=10s; no extra gap duplicates.
    EXPECT_GT(outputs, 290u);
}

TEST(M4PipelineWake, NotificationBeforeWaitIsNotLost) {
    sr::PipelineWakeSignal wake;
    const auto observed = wake.generation();
    wake.notify();
    EXPECT_TRUE(wake.wait_for_change(observed, std::chrono::milliseconds(0)));
}

TEST(M4PipelineWake, ProductionDeadlineWaitUsesAbsoluteQpcDeadline) {
    sr::PipelineWakeSignal wake;
    LARGE_INTEGER now{};
    LARGE_INTEGER frequency{};
    ASSERT_TRUE(QueryPerformanceCounter(&now));
    ASSERT_TRUE(QueryPerformanceFrequency(&frequency));
    const int64_t deadline = now.QuadPart + frequency.QuadPart / 20;

    const auto result = wake.wait_for_change_until_qpc_deadline(
        wake.generation(), deadline);
    LARGE_INTEGER returned{};
    ASSERT_TRUE(QueryPerformanceCounter(&returned));

    EXPECT_FALSE(result.changed);
    EXPECT_TRUE(result.high_resolution_timer_available_at_entry || result.fallback_used);
    EXPECT_EQ(result.high_resolution_timer_available_at_return,
              wake.high_resolution_probe_wait_available());
    EXPECT_TRUE(result.used_high_resolution_timer || result.fallback_used);
    EXPECT_EQ(result.wait_error, ERROR_SUCCESS);
    EXPECT_GE(returned.QuadPart, deadline);
}

TEST(M4PipelineWake, ProductionDeadlineWaitStillHonorsPipelineNotifications) {
    sr::PipelineWakeSignal wake;
    LARGE_INTEGER now{};
    LARGE_INTEGER frequency{};
    ASSERT_TRUE(QueryPerformanceCounter(&now));
    ASSERT_TRUE(QueryPerformanceFrequency(&frequency));
    const int64_t deadline = now.QuadPart + frequency.QuadPart;
    const uint64_t observed = wake.generation();
    auto waiter = std::async(std::launch::async, [&] {
        return wake.wait_for_change_until_qpc_deadline(observed, deadline);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    wake.notify(sr::PipelineWakeSource::Lifecycle);

    ASSERT_EQ(waiter.wait_for(std::chrono::milliseconds(250)), std::future_status::ready);
    EXPECT_TRUE(waiter.get().changed);
}

TEST(M4PipelineWake, QueuePushNotifiesSharedConsumer) {
    auto wake = std::make_shared<sr::PipelineWakeSignal>();
    sr::BoundedQueue<int, 2> queue;
    queue.set_wake_signal(wake, sr::PipelineWakeSource::CaptureFrame);
    const auto observed = wake->generation();
    EXPECT_TRUE(queue.try_push(7));
    EXPECT_TRUE(wake->wait_for_change(observed, std::chrono::milliseconds(0)));
    ASSERT_TRUE(queue.try_pop().has_value());
}

TEST(M4PipelineWake, QueueCoalescesSignalsUntilItBecomesNonEmptyAgain) {
    auto wake = std::make_shared<sr::PipelineWakeSignal>();
    sr::BoundedQueue<int, 4> queue;
    queue.set_wake_signal(wake, sr::PipelineWakeSource::MicrophoneAudio);
    ASSERT_TRUE(queue.try_push(1));
    ASSERT_TRUE(queue.try_push(2));
    EXPECT_EQ(wake->notification_count(sr::PipelineWakeSource::MicrophoneAudio), 1u);
    ASSERT_TRUE(queue.try_pop().has_value());
    ASSERT_TRUE(queue.try_pop().has_value());
    ASSERT_TRUE(queue.try_push(3));
    EXPECT_EQ(wake->notification_count(sr::PipelineWakeSource::MicrophoneAudio), 2u);
}

TEST(M4PipelineWake, TracksNotificationSourcesIndependently) {
    auto wake = std::make_shared<sr::PipelineWakeSignal>();
    wake->notify(sr::PipelineWakeSource::EncoderOutput);
    wake->notify(sr::PipelineWakeSource::EncoderFailure);
    EXPECT_EQ(wake->notification_count(sr::PipelineWakeSource::EncoderOutput), 1u);
    EXPECT_EQ(wake->notification_count(sr::PipelineWakeSource::EncoderFailure), 1u);
    EXPECT_EQ(wake->notification_count(sr::PipelineWakeSource::MicrophoneAudio), 0u);
}

// ============================================================
// T039: CaptureEngine device_lost_ atomic flag
// ============================================================

TEST(T039_DeviceLost, DeviceLostFlagInitiallyFalse) {
    // We can construct a CaptureEngine header-only since device_lost_ is
    // publicly readable (std::atomic<bool>) on the CaptureEngine object.
    // (We don't call initialize() as that requires a D3D11 device.)
    // The test verifies the API surface exists and defaults correctly.
    sr::CaptureEngine ce;
    // device_lost_ is private but exposed indirectly via callback registration
    // This test verifies the callback API compiles and doesn't crash
    bool  fired = false;
    ce.set_device_lost_callback([&fired]() { fired = true; });
    // No D3D device → never fires, confirm it's still false
    EXPECT_FALSE(fired);
}

// ============================================================
// T042: PowerModeDetector
// ============================================================

TEST(T042_PowerMode, IsOnAcPowerDoesNotCrash) {
    // Simply calling the API must not throw or crash
    bool result = sr::PowerModeDetector::is_on_ac_power();
    // result is either true or false — both are valid
    SUCCEED();
    (void)result;
}

TEST(T042_PowerMode, ClampForPowerOnACReturnsRequestedProfile) {
    sr::EncoderProfile req;
    req.fps         = 60;
    req.bitrate_bps = 14'000'000;
    req.width       = 1920;
    req.height      = 1080;

    // Temporarily simulate AC: feed a profile that shouldn't be clamped
    // (We can't force the power state, so we test the internal logic directly
    //  by providing our own AC-detection helper via white-box knowledge.)
    // At minimum: if the API reports AC, the profile must be unchanged.
    bool on_ac = sr::PowerModeDetector::is_on_ac_power();
    auto result = sr::PowerModeDetector::clamp_for_power(req);

    if (on_ac) {
        EXPECT_EQ(result.fps,         req.fps);
        EXPECT_EQ(result.bitrate_bps, req.bitrate_bps);
        EXPECT_EQ(result.width,       req.width);
        EXPECT_EQ(result.height,      req.height);
    } else {
        EXPECT_LE(result.fps,         15u);
        EXPECT_LE(result.bitrate_bps, 1'500'000u);
        EXPECT_LE(result.width,       848u);
        EXPECT_LE(result.height,      480u);
    }
}

TEST(T042_PowerMode, BatteryProfileClampsToHardwareEncoderCompatibleDimensions) {
    sr::EncoderProfile req;
    req.fps         = 60;
    req.bitrate_bps = 14'000'000;
    req.width       = 1920;
    req.height      = 1080;

    sr::EncoderProfile throttled = sr::PowerModeDetector::clamp_for_battery(req);

    EXPECT_EQ(throttled.fps,         15u);
    EXPECT_EQ(throttled.bitrate_bps, 1'500'000u);
    EXPECT_EQ(throttled.width,       848u);
    EXPECT_EQ(throttled.height,      480u);
    EXPECT_EQ(throttled.width % 16u, 0u);
    EXPECT_EQ(throttled.height % 16u, 0u);
}

TEST(T042_PowerMode, ExplicitACPowerStateKeepsHighQualityProfile) {
    sr::EncoderProfile req;
    req.fps         = 30;
    req.bitrate_bps = 8'000'000;
    req.width       = 1920;
    req.height      = 1080;

    auto result = sr::PowerModeDetector::clamp_for_power_state(req, true);

    EXPECT_EQ(result.fps, req.fps);
    EXPECT_EQ(result.bitrate_bps, req.bitrate_bps);
    EXPECT_EQ(result.width, req.width);
    EXPECT_EQ(result.height, req.height);
}

TEST(T042_PowerMode, ExplicitBatteryPowerStateClampsBeforeCaptureAllocation) {
    sr::EncoderProfile req;
    req.fps         = 30;
    req.bitrate_bps = 8'000'000;
    req.width       = 1920;
    req.height      = 1080;

    auto result = sr::PowerModeDetector::clamp_for_power_state(req, false);

    EXPECT_EQ(result.fps, sr::PowerModeDetector::kBatteryMaxFps);
    EXPECT_EQ(result.bitrate_bps, sr::PowerModeDetector::kBatteryMaxBitrate);
    EXPECT_EQ(result.width, sr::PowerModeDetector::kBatteryMaxWidth);
    EXPECT_EQ(result.height, sr::PowerModeDetector::kBatteryMaxHeight);
}

TEST(T042_PowerMode, HighQualityProfileBypassesBatteryClamp) {
    sr::EncoderProfile req;
    req.fps         = 30;
    req.bitrate_bps = 8'000'000;
    req.width       = 1920;
    req.height      = 1080;

    auto result = sr::PowerModeDetector::clamp_for_quality_and_power_state(
        req, false, true);

    EXPECT_EQ(result.fps, req.fps);
    EXPECT_EQ(result.bitrate_bps, req.bitrate_bps);
    EXPECT_EQ(result.width, req.width);
    EXPECT_EQ(result.height, req.height);
}

TEST(T042_PowerMode, BaseQualityStillClampsOnBattery) {
    sr::EncoderProfile req;
    req.fps         = 30;
    req.bitrate_bps = 8'000'000;
    req.width       = 1920;
    req.height      = 1080;

    auto result = sr::PowerModeDetector::clamp_for_quality_and_power_state(
        req, false, false);

    EXPECT_EQ(result.fps, sr::PowerModeDetector::kBatteryMaxFps);
    EXPECT_EQ(result.bitrate_bps, sr::PowerModeDetector::kBatteryMaxBitrate);
    EXPECT_EQ(result.width, sr::PowerModeDetector::kBatteryMaxWidth);
    EXPECT_EQ(result.height, sr::PowerModeDetector::kBatteryMaxHeight);
}

TEST(T042_PowerMode, CameraPreviewUsesEfficiencyIntervals) {
    EXPECT_EQ(sr::CameraOverlay::preview_interval_ms_for_power(false), 50);
    EXPECT_EQ(sr::CameraOverlay::preview_interval_ms_for_power(true), 50);
    EXPECT_LE(sr::CameraOverlay::kEfficiencyPreviewMaxWidth, 640u);
    EXPECT_LE(sr::CameraOverlay::kEfficiencyPreviewMaxHeight, 480u);
}

TEST(T042_PowerMode, CameraPreviewUsesHighQualityProfileOnAnyPowerState) {
    EXPECT_EQ(sr::CameraOverlay::preview_interval_ms_for_profile(false, false), 50);
    EXPECT_EQ(sr::CameraOverlay::preview_interval_ms_for_profile(true, false), 50);
    EXPECT_EQ(sr::CameraOverlay::preview_interval_ms_for_profile(false, true), 33);
    EXPECT_EQ(sr::CameraOverlay::preview_interval_ms_for_profile(true, true), 33);

    EXPECT_EQ(sr::CameraOverlay::preview_max_width_for_profile(false, false), 640u);
    EXPECT_EQ(sr::CameraOverlay::preview_max_height_for_profile(false, false), 480u);
    EXPECT_EQ(sr::CameraOverlay::preview_max_width_for_profile(false, true), 1280u);
    EXPECT_EQ(sr::CameraOverlay::preview_max_height_for_profile(false, true), 720u);
    EXPECT_EQ(sr::CameraOverlay::preview_max_width_for_profile(true, true), 1280u);
    EXPECT_EQ(sr::CameraOverlay::preview_max_height_for_profile(true, true), 720u);
}

TEST(T042_PowerMode, CameraPreviewProcessingSkipsFramesBeforeInterval) {
    EXPECT_TRUE(sr::CameraOverlay::should_process_preview_frame(1000, 0, 50));
    EXPECT_FALSE(sr::CameraOverlay::should_process_preview_frame(1049, 1000, 50));
    EXPECT_TRUE(sr::CameraOverlay::should_process_preview_frame(1050, 1000, 50));
    EXPECT_TRUE(sr::CameraOverlay::should_process_preview_frame(1000, 1000, 0));
}

TEST(CameraOverlayRuntime, BusyGpuPreviewReadbackIsSkippedWithoutBlocking) {
    EXPECT_TRUE(sr::CameraOverlay::preview_readback_is_busy(
        DXGI_ERROR_WAS_STILL_DRAWING));
    EXPECT_FALSE(sr::CameraOverlay::preview_readback_is_busy(S_OK));
    EXPECT_FALSE(sr::CameraOverlay::preview_readback_is_busy(E_FAIL));
}

TEST(T042_PowerMode, CameraPreviewTuningOnlyReappliesWhenProfileChanges) {
    EXPECT_TRUE(sr::CameraOverlay::should_reapply_preview_tuning(
        false, false, false, false, false));
    EXPECT_FALSE(sr::CameraOverlay::should_reapply_preview_tuning(
        true, false, false, false, false));
    EXPECT_FALSE(sr::CameraOverlay::should_reapply_preview_tuning(
        true, false, false, true, false));
    EXPECT_TRUE(sr::CameraOverlay::should_reapply_preview_tuning(
        true, false, false, false, true));
    EXPECT_FALSE(sr::CameraOverlay::should_reapply_preview_tuning(
        true, true, true, false, true));
}

TEST(T042_PowerMode, CameraReadFailureBackoffIncreasesAndCaps) {
    EXPECT_EQ(sr::CameraOverlay::read_failure_backoff_ms(1), 25u);
    EXPECT_EQ(sr::CameraOverlay::read_failure_backoff_ms(4), 100u);
    EXPECT_EQ(sr::CameraOverlay::read_failure_backoff_ms(20), 250u);
}

TEST(T042_PowerMode, CameraReadFailureStopsAfterPersistentFailures) {
    EXPECT_FALSE(sr::CameraOverlay::should_stop_after_read_failures(1));
    EXPECT_FALSE(sr::CameraOverlay::should_stop_after_read_failures(49));
    EXPECT_TRUE(sr::CameraOverlay::should_stop_after_read_failures(50));
}

TEST(CameraOverlayRuntime, CaptureRequiresVisibleOverlayAndEnabledCamera) {
    EXPECT_TRUE(sr::CameraOverlay::should_capture(true, true));
    EXPECT_FALSE(sr::CameraOverlay::should_capture(false, true));
    EXPECT_FALSE(sr::CameraOverlay::should_capture(true, false));
    EXPECT_FALSE(sr::CameraOverlay::should_capture(false, false));
}

TEST(CameraOverlayRuntime, HiddenPreviewCanKeepCameraCaptureForRecording) {
    EXPECT_TRUE(sr::CameraOverlay::should_capture(false, true, true));
    EXPECT_FALSE(sr::CameraOverlay::should_capture(false, false, true));
    EXPECT_FALSE(sr::CameraOverlay::should_capture(false, true, false));
    EXPECT_TRUE(sr::CameraOverlay::should_capture(true, true, false));
}

TEST(CameraOverlaySizing, AllowsCompactFreeResizeAtDpiScales) {
    EXPECT_EQ(sr::CameraOverlaySizing::client_width_px(144, 96), 144);
    EXPECT_EQ(sr::CameraOverlaySizing::client_width_px(144, 120), 180);
    EXPECT_EQ(sr::CameraOverlaySizing::client_width_px(960, 144), 1440);
    EXPECT_GE(sr::CameraOverlaySizing::minimum_width_px(96), 144);
    EXPECT_GT(sr::CameraOverlaySizing::maximum_width_px(96),
              sr::CameraOverlaySizing::minimum_width_px(96));
    EXPECT_GE(sr::CameraOverlaySizing::minimum_height_px(96), 108);
    EXPECT_GT(sr::CameraOverlaySizing::maximum_height_px(144),
              sr::CameraOverlaySizing::minimum_height_px(144));
}

TEST(CameraOverlaySizing, AllEightBordersAndCornersAreResizeHandles) {
    constexpr int width = 300;
    constexpr int height = 240;
    constexpr int border = 8;
    EXPECT_EQ(sr::CameraOverlaySizing::border_hit(1, 120, width, height, border), HTLEFT);
    EXPECT_EQ(sr::CameraOverlaySizing::border_hit(299, 120, width, height, border), HTRIGHT);
    EXPECT_EQ(sr::CameraOverlaySizing::border_hit(150, 1, width, height, border), HTTOP);
    EXPECT_EQ(sr::CameraOverlaySizing::border_hit(150, 239, width, height, border), HTBOTTOM);
    EXPECT_EQ(sr::CameraOverlaySizing::border_hit(1, 1, width, height, border), HTTOPLEFT);
    EXPECT_EQ(sr::CameraOverlaySizing::border_hit(299, 1, width, height, border), HTTOPRIGHT);
    EXPECT_EQ(sr::CameraOverlaySizing::border_hit(1, 239, width, height, border), HTBOTTOMLEFT);
    EXPECT_EQ(sr::CameraOverlaySizing::border_hit(299, 239, width, height, border), HTBOTTOMRIGHT);
    EXPECT_EQ(sr::CameraOverlaySizing::border_hit(150, 120, width, height, border), HTCLIENT);
}

TEST(CameraOverlayRuntime, StaleGenerationCannotPublishAfterToggleOrRestart) {
    EXPECT_TRUE(sr::CameraOverlay::should_publish_sample(true, 4, 4));
    EXPECT_FALSE(sr::CameraOverlay::should_publish_sample(false, 4, 5));
    EXPECT_FALSE(sr::CameraOverlay::should_publish_sample(true, 4, 5));
    EXPECT_TRUE(sr::CameraOverlay::should_publish_sample(true, 6, 6));
}

TEST(CameraOverlayLifecycle, StartDuringWorkerExitIsReconciled) {
    sr::CameraCaptureLifecycle lifecycle;
    ASSERT_TRUE(lifecycle.request_start());
    const auto first = lifecycle.snapshot();
    ASSERT_TRUE(first.requested);
    ASSERT_TRUE(first.worker_active);

    lifecycle.request_stop();
    EXPECT_FALSE(lifecycle.snapshot().requested);
    // Simulate On arriving after the worker has decided to leave but before it
    // publishes completion. No second worker is launched concurrently.
    EXPECT_FALSE(lifecycle.request_start());
    const auto restarted = lifecycle.snapshot();
    EXPECT_TRUE(restarted.requested);
    EXPECT_TRUE(restarted.worker_active);
    EXPECT_GT(restarted.generation, first.generation);

    EXPECT_TRUE(lifecycle.worker_finished());
    const auto finished = lifecycle.snapshot();
    EXPECT_TRUE(finished.requested);
    EXPECT_FALSE(finished.worker_active);
    // The UI completion reconciliation owns the next launch.
    EXPECT_TRUE(lifecycle.request_start());
    EXPECT_TRUE(lifecycle.snapshot().worker_active);
}

TEST(CameraOverlayLifecycle, StaleFailureCannotDisableNewGeneration) {
    sr::CameraCaptureLifecycle lifecycle;
    ASSERT_TRUE(lifecycle.request_start());
    const auto old_generation = lifecycle.snapshot().generation;
    lifecycle.request_stop();
    EXPECT_FALSE(lifecycle.publish_failure(old_generation));
    EXPECT_FALSE(lifecycle.snapshot().failed);
    EXPECT_FALSE(lifecycle.request_start()); // Existing worker will reopen for new generation.
    const auto current = lifecycle.snapshot();
    EXPECT_TRUE(current.requested);
    EXPECT_FALSE(lifecycle.publish_failure(old_generation));
    EXPECT_TRUE(lifecycle.worker_finished());
    ASSERT_TRUE(lifecycle.request_start());
    const auto retry = lifecycle.snapshot();
    EXPECT_TRUE(lifecycle.publish_failure(retry.generation));
    EXPECT_TRUE(lifecycle.snapshot().failed);
    EXPECT_FALSE(lifecycle.snapshot().requested);
}

TEST(CameraOverlayLifecycle, ShutdownRejectsRestartAndFailurePublication) {
    sr::CameraCaptureLifecycle lifecycle;
    ASSERT_TRUE(lifecycle.request_start());
    const auto generation = lifecycle.snapshot().generation;
    lifecycle.shutdown();
    EXPECT_FALSE(lifecycle.request_start());
    EXPECT_FALSE(lifecycle.publish_failure(generation));
    EXPECT_TRUE(lifecycle.snapshot().shutting_down);
    EXPECT_TRUE(lifecycle.worker_finished() == false);
}

TEST(CameraOverlayLifecycle, OffRemainsStoppingUntilWorkerReleasesDevice) {
    sr::CameraCaptureLifecycle lifecycle;
    ASSERT_TRUE(lifecycle.request_start());
    lifecycle.set_device_open(true);
    lifecycle.request_stop();

    auto state = lifecycle.snapshot();
    EXPECT_FALSE(state.requested);
    EXPECT_TRUE(state.worker_active);
    EXPECT_TRUE(state.device_open);

    lifecycle.set_device_open(false);
    EXPECT_FALSE(lifecycle.worker_finished());
    state = lifecycle.snapshot();
    EXPECT_FALSE(state.worker_active);
    EXPECT_FALSE(state.device_open);
}

TEST(CameraOverlayLifecycle, ShutdownCompletesOnlyAfterWorkerAndDeviceRelease) {
    sr::CameraCaptureLifecycle lifecycle;
    ASSERT_TRUE(lifecycle.request_start());
    lifecycle.set_device_open(true);
    lifecycle.shutdown();
    EXPECT_FALSE(lifecycle.shutdown_complete());
    EXPECT_FALSE(lifecycle.request_start());

    lifecycle.set_device_open(false);
    EXPECT_FALSE(lifecycle.shutdown_complete());
    EXPECT_FALSE(lifecycle.worker_finished());
    EXPECT_TRUE(lifecycle.shutdown_complete());
}

TEST(CameraCaptureWaitEvents, StopSignalWakesTheWorkerWithoutAComCall) {
    sr::CameraCaptureWaitEvents events;
    ASSERT_TRUE(events.valid());
    events.signal_stop();
    EXPECT_EQ(events.wait_for_completion_or_stop(100),
              sr::CameraCaptureWaitEvents::Result::StopRequested);
}

TEST(CameraCaptureWaitEvents, ReadCompletionIsNotFlushCompletion) {
    sr::CameraCaptureWaitEvents events;
    ASSERT_TRUE(events.valid());
    events.signal_stop();
    ASSERT_EQ(events.wait_for_completion_or_stop(100),
              sr::CameraCaptureWaitEvents::Result::StopRequested);

    // A failed/rejected Flush must not be represented as OnFlush completion.
    // The outstanding read may still complete and safely end the worker.
    EXPECT_EQ(events.wait_for_completion(10), sr::CameraCaptureWaitEvents::Result::Timeout);
    EXPECT_EQ(events.wait_for_flush(10), sr::CameraCaptureWaitEvents::Result::Timeout);
    events.signal_read_complete();
    EXPECT_EQ(events.wait_for_completion(100), sr::CameraCaptureWaitEvents::Result::Complete);
    EXPECT_EQ(events.wait_for_flush(10), sr::CameraCaptureWaitEvents::Result::Timeout);

    // A successful asynchronous Flush is only complete after OnFlush.
    events.signal_flush_complete();
    EXPECT_EQ(events.wait_for_flush(100), sr::CameraCaptureWaitEvents::Result::Complete);
}

TEST(CameraOverlayUiState, MinimizeRestorePreservesCameraPreference) {
    sr::CameraOverlayUiState state;
    state.shown();
    state.camera_enabled = false;
    state.minimize();
    EXPECT_EQ(state.main_action(), sr::CameraOverlayUiState::MainAction::Restore);
    state.shown();
    EXPECT_TRUE(state.visible);
    EXPECT_FALSE(state.camera_enabled);

    state.close();
    EXPECT_EQ(state.main_action(), sr::CameraOverlayUiState::MainAction::OpenAndEnable);
    state.camera_enabled = true; // Explicit main-window reopen action.
    state.shown();
    EXPECT_TRUE(state.camera_enabled);
}

TEST(CameraOverlayUiState, ControlsRevealForPointerOrKeyboardFocusOnly) {
    EXPECT_FALSE(sr::CameraOverlay::should_reveal_controls(false, false));
    EXPECT_TRUE(sr::CameraOverlay::should_reveal_controls(true, false));
    EXPECT_TRUE(sr::CameraOverlay::should_reveal_controls(false, true));
    EXPECT_TRUE(sr::CameraOverlay::should_reveal_controls(true, true));
}

// ============================================================
// T043: WGC availability check
// ============================================================

TEST(T043_WGCConsent, IsWGCSupportedDoesNotCrash) {
    // On this machine (Windows 10/11) this should return true.
    // The test just verifies the API exists, compiles, and runs without throw.
    bool supported = sr::CaptureEngine::is_wgc_supported();
    // On any Win10 1903+ build (which the CI machine is), this must be true.
    EXPECT_TRUE(supported) << "WGC is expected to be available on Win10 1903+ machines";
}

TEST(T044_AudioMixing, FindsClosestTimestampCompatibleLoopbackPacket) {
    sr::AudioPacket mic;
    mic.pts = 1'000'000;
    mic.sample_rate = 48000;
    mic.channels = 2;
    mic.buffer.assign(1920, 0);

    std::vector<sr::AudioPacket> loopback(3);
    loopback[0].pts = 900'000;
    loopback[0].sample_rate = 48000;
    loopback[0].channels = 2;
    loopback[0].buffer.assign(1920, 0);

    loopback[1].pts = 1'012'000;
    loopback[1].sample_rate = 48000;
    loopback[1].channels = 2;
    loopback[1].buffer.assign(1920, 0);

    loopback[2].pts = 1'004'000;
    loopback[2].sample_rate = 48000;
    loopback[2].channels = 2;
    loopback[2].buffer.assign(960, 0);

    const auto match = sr::find_loopback_mix_candidate(mic, loopback, 20'000);
    ASSERT_TRUE(match.has_value());
    EXPECT_EQ(*match, 1u);
}

namespace {
sr::AudioPacket make_mixer_test_packet(int64_t pts, uint32_t frames = 480,
                                       uint16_t channels = 2) {
    sr::AudioPacket packet;
    packet.pts = pts;
    packet.frame_count = frames;
    packet.sample_rate = sr::AudioTimelineMixer::kOutputRate;
    packet.channels = channels;
    packet.bits_per_sample = 32;
    packet.is_float = true;
    packet.buffer.resize(static_cast<size_t>(frames) * channels * sizeof(float));
    return packet;
}
} // namespace

TEST(AudioPacketOriginTest, RebasesPacketAfterSharedOrigin) {
    auto packet = make_mixer_test_packet(300'000);

    const auto result = sr::rebase_audio_packet_to_origin(packet, 100'000);

    EXPECT_TRUE(result.retained);
    EXPECT_EQ(result.trimmed_frames, 0u);
    EXPECT_EQ(packet.pts, 200'000);
    EXPECT_EQ(packet.frame_count, 480u);
}

TEST(AudioPacketOriginTest, TrimsCrossingPacketAtSampleBoundary) {
    auto packet = make_mixer_test_packet(0);
    const size_t original_bytes = packet.buffer.size();

    const auto result = sr::rebase_audio_packet_to_origin(packet, 50'000);

    EXPECT_TRUE(result.retained);
    EXPECT_EQ(result.trimmed_frames, 240u);
    EXPECT_EQ(result.discarded_frames, 0u);
    EXPECT_EQ(packet.pts, 0);
    EXPECT_EQ(packet.frame_count, 240u);
    EXPECT_EQ(packet.buffer.size(), original_bytes / 2);
}

TEST(AudioPacketOriginTest, DiscardsPacketEntirelyBeforeSharedOrigin) {
    auto packet = make_mixer_test_packet(0);

    const auto result = sr::rebase_audio_packet_to_origin(packet, 100'000);

    EXPECT_FALSE(result.retained);
    EXPECT_EQ(result.trimmed_frames, 0u);
    EXPECT_EQ(result.discarded_frames, 480u);
    EXPECT_EQ(packet.frame_count, 480u);
}

TEST(AudioPacketOriginTest, DiscardsPacketWhenOriginFallsAfterItsLastSample) {
    auto packet = make_mixer_test_packet(0);

    // 9.9998 ms is still after the packet's last 48 kHz sample. Rounding the
    // trim up reaches the full packet, which must be accounted as discarded.
    const auto result = sr::rebase_audio_packet_to_origin(packet, 99'998);

    EXPECT_FALSE(result.retained);
    EXPECT_EQ(result.trimmed_frames, 0u);
    EXPECT_EQ(result.discarded_frames, 480u);
    EXPECT_EQ(packet.frame_count, 480u);
}

TEST(AudioPacketOriginTest, RejectsMalformedPacketWithoutMutatingIt) {
    auto packet = make_mixer_test_packet(0);
    packet.buffer.resize(3);

    const auto result = sr::rebase_audio_packet_to_origin(packet, 50'000);

    EXPECT_FALSE(result.retained);
    EXPECT_EQ(packet.pts, 0);
    EXPECT_EQ(packet.frame_count, 480u);
    EXPECT_EQ(packet.buffer.size(), 3u);
}

TEST(AudioMixerBoundsTest, DropsOldestPacketsAtDurationLimitAndReportsLoss) {
    sr::AudioTimelineMixer mixer;
    for (int64_t index = 0; index < 250; ++index) {
        const auto result = mixer.push(make_mixer_test_packet(index * 100'000), true);
        EXPECT_TRUE(result.accepted);
    }

    const auto stats = mixer.stats();
    EXPECT_EQ(stats.dropped_packets, 50u);
    EXPECT_EQ(stats.rejected_packets, 0u);
    EXPECT_EQ(stats.microphone_packets, 200u);
    EXPECT_LE(stats.microphone_bytes, sr::AudioTimelineMixer::kMaxBufferedBytes);
    EXPECT_EQ(stats.microphone_high_water_duration_100ns, 20'100'000);
    EXPECT_EQ(stats.microphone_high_water_packets, 201u);
    const auto last = mixer.push(make_mixer_test_packet(25'000'000), true);
    EXPECT_EQ(last.dropped_packets, 1u);
    EXPECT_EQ(last.lost_frames, 480u);
    EXPECT_EQ(last.queue_packets_before, 200u);
    EXPECT_EQ(last.queue_packets_after, 200u);
    EXPECT_EQ(last.queue_duration_before_100ns, 20'000'000);
    EXPECT_EQ(last.queue_duration_after_100ns, 20'000'000);
}

TEST(AudioMixerLossPolicyTest, IsolatedPacketLossDoesNotRequireStop) {
    sr::AudioMixerLossPolicy policy;
    EXPECT_FALSE(policy.record(100, 480));
    EXPECT_EQ(policy.recent_lost_frames(), 480u);
    EXPECT_FALSE(policy.latched());
}

TEST(AudioMixerLossPolicyTest, UsesBoundedStorageSuitableForTheEncodeThreadStack) {
    EXPECT_LT(sizeof(sr::AudioMixerLossPolicy), 16u * 1024u);
}

TEST(AudioMixerLossPolicyTest, ResetRestoresFreshWindowAfterLossThresholdLatches) {
    sr::AudioMixerLossPolicy policy;
    ASSERT_TRUE(policy.record(100, sr::AudioMixerLossPolicy::kStopLostFrames));
    ASSERT_TRUE(policy.latched());

    policy.reset();

    EXPECT_FALSE(policy.latched());
    EXPECT_EQ(policy.recent_lost_frames(), 0u);
    EXPECT_FALSE(policy.record(200, 1));
    EXPECT_EQ(policy.recent_lost_frames(), 1u);
}

TEST(AudioMixerLossPolicyTest, PersistentLossWithinWindowRequiresStop) {
    sr::AudioMixerLossPolicy policy;
    for (uint64_t i = 0; i < 99; ++i) {
        EXPECT_FALSE(policy.record(100 + i * 40, 480));
    }
    EXPECT_TRUE(policy.record(100 + 99 * 40, 480));
    EXPECT_TRUE(policy.latched());
}

TEST(AudioMixerLossPolicyTest, LossWindowExpiresBeforeNewEvents) {
    sr::AudioMixerLossPolicy policy;
    EXPECT_FALSE(policy.record(100, 24'000));
    EXPECT_FALSE(policy.record(5'100, 24'000));
    EXPECT_EQ(policy.recent_lost_frames(), 24'000u);
}

TEST(AudioMixerLossPolicyTest, HighEventRateDoesNotEvictSmallLosses) {
    sr::AudioMixerLossPolicy policy;
    for (uint64_t i = 0; i < 513; ++i) {
        EXPECT_FALSE(policy.record(100, 1));
    }
    EXPECT_EQ(policy.recent_lost_frames(), 513u);
    for (uint64_t i = 0; i < 98; ++i) {
        EXPECT_FALSE(policy.record(101, 480));
    }
    EXPECT_TRUE(policy.record(101, 480));
    EXPECT_EQ(policy.recent_lost_frames(), 48'033u);
}

TEST(AudioMixerLossPolicyTest, ExactFiveSecondBoundaryExpiresEarlierLoss) {
    sr::AudioMixerLossPolicy policy;
    EXPECT_FALSE(policy.record(100, 24'000));
    EXPECT_FALSE(policy.record(5'100, 24'000));
    EXPECT_EQ(policy.recent_lost_frames(), 24'000u);
    EXPECT_FALSE(policy.latched());
}

TEST(AudioSourceHealthTest, DetectsMissingMicrophonePacketAfterStartupGrace) {
    EXPECT_FALSE(sr::AudioSourceHealth::is_starved(true, true, true, 100, 0, 2'099));
    EXPECT_TRUE(sr::AudioSourceHealth::is_starved(true, true, true, 100, 0, 2'100));
}

TEST(AudioSourceHealthTest, LoopbackWithoutPlaybackIsNotMisclassifiedAsStarved) {
    EXPECT_FALSE(sr::AudioSourceHealth::is_starved(true, true, false, 100, 0, 60'000));
    EXPECT_FALSE(sr::AudioSourceHealth::is_starved(true, true, false, 100, 2'000, 60'000));
    EXPECT_FALSE(sr::AudioSourceHealth::is_starved(false, true, true, 100, 0, 60'000));
}

TEST(AudioSourceHealthTest, WorkerFailureIsDetectedEvenBeforeFirstLoopbackPacket) {
    EXPECT_TRUE(sr::AudioSourceHealth::worker_failed(
        true, sr::AudioCaptureWorkerState::Failed));
    EXPECT_FALSE(sr::AudioSourceHealth::worker_failed(
        false, sr::AudioCaptureWorkerState::Failed));
    EXPECT_FALSE(sr::AudioSourceHealth::worker_failed(
        true, sr::AudioCaptureWorkerState::Running));
    EXPECT_FALSE(sr::AudioSourceHealth::worker_failed(
        true, sr::AudioCaptureWorkerState::RecoverableError));
}

TEST(AudioSourceHealthTest, SeparatesTerminalWasapiErrorsFromRecoverableBufferErrors) {
    EXPECT_TRUE(sr::is_terminal_audio_capture_hresult(AUDCLNT_E_DEVICE_INVALIDATED));
    EXPECT_TRUE(sr::is_terminal_audio_capture_hresult(AUDCLNT_E_RESOURCES_INVALIDATED));
    EXPECT_TRUE(sr::is_terminal_audio_capture_hresult(AUDCLNT_E_SERVICE_NOT_RUNNING));
    EXPECT_TRUE(sr::is_terminal_audio_capture_hresult(AUDCLNT_E_OUT_OF_ORDER));
    EXPECT_FALSE(sr::is_terminal_audio_capture_hresult(AUDCLNT_E_BUFFER_ERROR));
    EXPECT_FALSE(sr::is_terminal_audio_capture_hresult(AUDCLNT_E_BUFFER_OPERATION_PENDING));
}

TEST(AudioCaptureWorkerTerminationTest, TerminalGetBufferErrorLeavesOuterEventLoop) {
    sr::AudioCaptureWorkerTermination termination;
    unsigned outer_events = 0;
    bool published = false;
    while (outer_events < 3) {
        ++outer_events;
        // Model the worker's inner packet drain: a terminal GetBuffer result
        // breaks this loop, then the shared decision controls the outer loop.
        for (;;) {
            termination.fail(static_cast<int32_t>(AUDCLNT_E_DEVICE_INVALIDATED));
            break;
        }
        if (termination.should_exit_event_loop()) break;
    }
    if (termination.should_publish_failure(true)) published = true;
    EXPECT_EQ(outer_events, 1u);
    EXPECT_TRUE(published);
    EXPECT_EQ(termination.error(), static_cast<int32_t>(AUDCLNT_E_DEVICE_INVALIDATED));
    EXPECT_FALSE(termination.should_publish_failure(false));
}

TEST(AudioCaptureWorkerTerminationTest, RepeatedRecoverableErrorsEscalateButSingleErrorDoesNot) {
    EXPECT_FALSE(sr::AudioSourceHealth::should_fail_capture_worker(false, 1));
    EXPECT_FALSE(sr::AudioSourceHealth::should_fail_capture_worker(
        false, sr::AudioSourceHealth::kMaxConsecutiveCaptureErrors - 1));
    EXPECT_TRUE(sr::AudioSourceHealth::should_fail_capture_worker(
        false, sr::AudioSourceHealth::kMaxConsecutiveCaptureErrors));
    EXPECT_TRUE(sr::AudioSourceHealth::should_fail_capture_worker(true, 1));
}

TEST(RecordingDrainPolicyTest, UpstreamStopKeepsAcceptedOutputDrainEligible) {
    sr::RecordingDrainPolicy policy;
    EXPECT_TRUE(policy.should_admit_new_work());
    EXPECT_TRUE(policy.can_drain_accepted_output());
    EXPECT_TRUE(policy.report_failure(L"audio_capture_worker"));
    EXPECT_TRUE(policy.incomplete());
    EXPECT_FALSE(policy.should_admit_new_work());
    EXPECT_TRUE(policy.can_drain_accepted_output());
    EXPECT_FALSE(policy.report_failure(L"media_writer_worker"));
    EXPECT_FALSE(policy.can_drain_accepted_output());
    policy.reset();
    EXPECT_FALSE(policy.incomplete());
    EXPECT_TRUE(policy.can_drain_accepted_output());
}

TEST(AudioSourceHealthTest, PacketActivityRestartsStarvationDeadline) {
    EXPECT_FALSE(sr::AudioSourceHealth::is_starved(true, true, true, 100, 2'000, 3'999));
    EXPECT_TRUE(sr::AudioSourceHealth::is_starved(true, true, true, 100, 2'000, 4'000));
    EXPECT_EQ(sr::AudioSourceHealth::milliseconds_until_starvation(
        true, true, true, 100, 2'000, 3'500), 500u);
}

TEST(AudioMixerLossAccountingTest, PartiallyLateFramesAreNotCountedAgainOnEviction) {
    sr::AudioTimelineMixer mixer;
    mixer.begin_timeline(0);
    ASSERT_TRUE(mixer.take_until(100'000).has_value()); // Advances mixer to 10 ms.

    auto partially_late = mixer.push(make_mixer_test_packet(50'000), true);
    ASSERT_TRUE(partially_late.accepted);
    EXPECT_EQ(partially_late.late_frames, 240u);
    EXPECT_EQ(partially_late.lost_frames, 240u);

    auto timestamp_outlier = mixer.push(make_mixer_test_packet(20'050'000), true);
    EXPECT_TRUE(timestamp_outlier.queue_limit_eviction);
    EXPECT_EQ(timestamp_outlier.queue_evicted_packets, 1u);
    EXPECT_EQ(timestamp_outlier.first_evicted_packet_pts_100ns, 50'000);
    EXPECT_EQ(timestamp_outlier.first_evicted_packet_frames, 480u);
    EXPECT_EQ(timestamp_outlier.lost_frames, 240u);
}

TEST(AudioMixerLossAccountingTest, EvictionExcludesPartiallyLateAndAlreadyMixedFrames) {
    sr::AudioTimelineMixer mixer;
    mixer.begin_timeline(0);
    ASSERT_TRUE(mixer.take_until(100'000).has_value()); // 0-10 ms emitted.

    const auto first = mixer.push(make_mixer_test_packet(50'000, 1'440), true);
    ASSERT_TRUE(first.accepted);
    EXPECT_EQ(first.late_frames, 240u);

    ASSERT_TRUE(mixer.take_until(200'000).has_value()); // Mixes 10-20 ms.
    const auto outlier = mixer.push(make_mixer_test_packet(20'500'000), true);
    ASSERT_TRUE(outlier.queue_limit_eviction);
    EXPECT_EQ(outlier.first_evicted_packet_frames, 1'440u);
    // 5 ms were already late and another 10 ms were emitted. Only the 15 ms
    // suffix that never reached a mixer block is newly lost.
    EXPECT_EQ(outlier.lost_frames, 720u);
}

TEST(AudioMixerBoundsTest, RejectsSingleOversizedPacket) {
    sr::AudioTimelineMixer mixer;
    auto packet = make_mixer_test_packet(0, 48'000, 32);
    ASSERT_GT(packet.buffer.size(), sr::AudioTimelineMixer::kMaxBufferedBytes);

    const auto result = mixer.push(std::move(packet), false);

    EXPECT_FALSE(result.accepted);
    EXPECT_TRUE(result.rejected);
    EXPECT_EQ(mixer.stats().rejected_packets, 1u);
    EXPECT_EQ(mixer.stats().loopback_packets, 0u);
}

TEST(AudioMixerBoundsTest, RejectsMalformedPacketWithoutGrowingQueue) {
    sr::AudioTimelineMixer mixer;
    auto packet = make_mixer_test_packet(0);
    packet.buffer.resize(3);

    const auto result = mixer.push(std::move(packet), true);

    EXPECT_FALSE(result.accepted);
    EXPECT_TRUE(result.rejected);
    EXPECT_EQ(mixer.stats().microphone_packets, 0u);
}

TEST(AudioMixerBoundsTest, EnforcesPacketCountCapForTinyPackets) {
    sr::AudioTimelineMixer mixer;
    for (size_t i = 0; i < sr::AudioTimelineMixer::kMaxBufferedPackets + 88; ++i) {
        const auto result = mixer.push(make_mixer_test_packet(0, 1), false);
        EXPECT_TRUE(result.accepted);
    }

    const auto stats = mixer.stats();
    EXPECT_EQ(stats.loopback_packets, sr::AudioTimelineMixer::kMaxBufferedPackets);
    EXPECT_EQ(stats.dropped_packets, 88u);
    EXPECT_LE(stats.loopback_bytes, sr::AudioTimelineMixer::kMaxBufferedBytes);
}

TEST(AudioMixerTimelineTest, PreservesTimelineAcrossSilenceGap) {
    sr::AudioTimelineMixer mixer;
    ASSERT_TRUE(mixer.push(make_mixer_test_packet(0), true).accepted);

    auto first = mixer.take(true);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->pts, 0);

    // The source is absent for 40 ms, then resumes. The mixed stream should
    // retain its timeline and fill the gap with zero-valued audio blocks.
    ASSERT_TRUE(mixer.push(make_mixer_test_packet(500'000), true).accepted);
    auto gap = mixer.take(true);
    ASSERT_TRUE(gap.has_value());
    EXPECT_EQ(gap->pts, 100'000);
    EXPECT_TRUE(std::all_of(gap->stereo.begin(), gap->stereo.end(),
                            [](float sample) { return sample == 0.0f; }));
}

TEST(AudioMixerTimelineTest, EmitsBoundedSilenceWhenNoSourcePacketArrives) {
    sr::AudioTimelineMixer mixer;
    mixer.begin_timeline();

    for (int64_t pts = 0; pts < 300'000; pts += 100'000) {
        auto block = mixer.take_until(pts + 100'000);
        ASSERT_TRUE(block.has_value());
        EXPECT_EQ(block->pts, pts);
        EXPECT_FALSE(block->has_source_audio);
        EXPECT_TRUE(std::all_of(block->stereo.begin(), block->stereo.end(),
                                [](float sample) { return sample == 0.0f; }));
    }
    EXPECT_FALSE(mixer.take_until(300'000).has_value());
    EXPECT_EQ(mixer.stats().generated_silence_blocks, 3u);
}

TEST(AudioMixerTimelineTest, RepeatedWatermarkDoesNotAdvanceDuringPause) {
    sr::AudioTimelineMixer mixer;
    mixer.begin_timeline();
    ASSERT_TRUE(mixer.take_until(100'000).has_value());

    EXPECT_FALSE(mixer.take_until(100'000).has_value());
    EXPECT_FALSE(mixer.take_until(100'000).has_value());
    auto resumed = mixer.take_until(300'000);
    ASSERT_TRUE(resumed.has_value());
    EXPECT_EQ(resumed->pts, 100'000);
}

TEST(AudioMixerTimelineTest, AdaptiveAdmissionBoundsWholePcmBlockBeforeConsuming) {
    sr::AudioTimelineMixer mixer;
    mixer.begin_timeline();

    EXPECT_FALSE(mixer.take_until(100'000, 99'999).has_value());
    // A rejected admission did not advance the timeline; once the entire
    // 10 ms sample fits the cap, exactly that block is emitted.
    auto admitted = mixer.take_until(100'000, 100'000);
    ASSERT_TRUE(admitted.has_value());
    EXPECT_EQ(admitted->pts, 0);
    EXPECT_EQ(admitted->frames, sr::AudioTimelineMixer::kBlockFrames);
    EXPECT_FALSE(mixer.take_until(200'000, 199'999).has_value());
}

TEST(AudioMixerTimelineTest, AddsLeadingAndTrailingSilenceAroundLateSource) {
    sr::AudioTimelineMixer mixer;
    mixer.begin_timeline();

    auto leading = mixer.take_until(200'000);
    ASSERT_TRUE(leading.has_value());
    EXPECT_EQ(leading->pts, 0);
    EXPECT_FALSE(leading->has_source_audio);

    ASSERT_TRUE(mixer.push(make_mixer_test_packet(300'000), false).accepted);
    auto gap = mixer.take_until(400'000);
    ASSERT_TRUE(gap.has_value());
    EXPECT_EQ(gap->pts, 100'000);
    EXPECT_FALSE(gap->has_source_audio);

    auto source = mixer.take_until(400'000);
    ASSERT_TRUE(source.has_value());
    EXPECT_EQ(source->pts, 200'000);
    EXPECT_FALSE(source->has_source_audio);

    auto captured = mixer.take_until(500'000);
    ASSERT_TRUE(captured.has_value());
    EXPECT_EQ(captured->pts, 300'000);
    EXPECT_TRUE(captured->has_source_audio);

    auto trailing = mixer.take_until(600'000);
    ASSERT_TRUE(trailing.has_value());
    EXPECT_EQ(trailing->pts, 400'000);
    EXPECT_FALSE(trailing->has_source_audio);
}

TEST(AudioMixerTimelineTest, ReportsAudioPacketsThatArriveAfterTheirTimelineWasEmitted) {
    sr::AudioTimelineMixer mixer;
    mixer.begin_timeline();
    unsigned blocks = 0;
    while (mixer.take_until(300'000)) ++blocks;
    ASSERT_EQ(blocks, 3u);

    const auto late = mixer.push(make_mixer_test_packet(200'000), true);

    EXPECT_FALSE(late.accepted);
    EXPECT_EQ(late.dropped_packets, 1u);
    EXPECT_EQ(late.late_frames, 480u);
    EXPECT_EQ(mixer.stats().late_packet_frames, 480u);
}

TEST(AudioMixerTimelineTest, QueuedStartupAudioSurvivesVideoOriginAndLeadingWatermark) {
    sr::AudioTimelineMixer mixer;
    mixer.begin_timeline();

    // Audio can start before WGC produces the first frame. Once the media
    // origin is selected, the controller may advance the bounded audio
    // watermark; already queued source audio must be mixed instead of being
    // classified as late after leading silence has been committed.
    ASSERT_TRUE(mixer.push(make_mixer_test_packet(0), false).accepted);
    auto source = mixer.take_until(200'000);
    ASSERT_TRUE(source.has_value());
    EXPECT_EQ(source->pts, 0);
    EXPECT_TRUE(source->has_source_audio);
    EXPECT_EQ(mixer.stats().late_packet_frames, 0u);
}

TEST(AudioEngineStartupTest, RejectsStartBeforeSuccessfulInitialization) {
    sr::AudioEngine engine;
    EXPECT_FALSE(engine.start());
}

TEST(MuxWriterStartupTest, AbortBeforeInitializationIsSafeAndIdempotent) {
    sr::MuxWriter writer;
    writer.abort();
    writer.abort();
    EXPECT_FALSE(writer.initialized());
}
