#include "utils/pipeline_wake_signal.h"

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using sr::PipelineWakeSignal;
using sr::PipelineWakeSource;

int64_t qpc_deadline_after(std::chrono::milliseconds delay) {
    LARGE_INTEGER now{};
    LARGE_INTEGER frequency{};
    if (!QueryPerformanceCounter(&now) || !QueryPerformanceFrequency(&frequency)) return 0;
    return now.QuadPart + static_cast<int64_t>(
        static_cast<long double>(delay.count()) * frequency.QuadPart / 1000.0L);
}

bool wait_until_active(const PipelineWakeSignal& wake) {
    const auto limit = std::chrono::steady_clock::now() + 1s;
    while (std::chrono::steady_clock::now() < limit) {
        if (wake.waiter_active_for_test()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

TEST(PipelineWakeProbe, NotificationBeforeWaitIsImmediate) {
    PipelineWakeSignal wake;
    const auto observed = wake.probe_snapshot();
    wake.notify(PipelineWakeSource::Lifecycle);
    const auto result = wake.wait_for_change_high_resolution_probe(
        observed, qpc_deadline_after(100ms));
    EXPECT_TRUE(result.changed);
    EXPECT_FALSE(result.blocked);
}

TEST(PipelineWakeProbe, NotificationDuringWaitWakesPromptly) {
    PipelineWakeSignal wake;
    const auto observed = wake.probe_snapshot();
    auto waiter = std::async(std::launch::async, [&] {
        return wake.wait_for_change_high_resolution_probe(
            observed, qpc_deadline_after(500ms));
    });
    ASSERT_TRUE(wait_until_active(wake));
    wake.notify(PipelineWakeSource::CaptureFrame);
    ASSERT_EQ(waiter.wait_for(1s), std::future_status::ready);
    const auto result = waiter.get();
    EXPECT_TRUE(result.changed);
    EXPECT_TRUE(result.blocked);
}

TEST(PipelineWakeProbe, DeadlineExpiresWithoutGenerationChange) {
    PipelineWakeSignal wake;
    const auto observed = wake.probe_snapshot();
    const int64_t deadline = qpc_deadline_after(40ms);
    ASSERT_GT(deadline, 0);
    const auto result = wake.wait_for_change_high_resolution_probe(observed, deadline);
    EXPECT_FALSE(result.changed);
    EXPECT_TRUE(result.blocked);
    EXPECT_GE(result.wait_return_qpc, deadline);
}

TEST(PipelineWakeProbe, CreationFailureFallsBackToRemainingDeadline) {
    PipelineWakeSignal wake(true);
    ASSERT_FALSE(wake.high_resolution_probe_wait_available());
    const auto observed = wake.probe_snapshot();
    const int64_t deadline = qpc_deadline_after(40ms);
    const auto result = wake.wait_for_change_high_resolution_probe(observed, deadline);
    EXPECT_FALSE(result.changed);
    EXPECT_FALSE(result.high_resolution_timer_available_at_entry);
    EXPECT_TRUE(result.fallback_used);
    EXPECT_NE(result.fallback_error, ERROR_SUCCESS);
    EXPECT_EQ(result.timer_create_error, ERROR_NOT_SUPPORTED);
    EXPECT_GE(result.wait_return_qpc, deadline);
}

TEST(PipelineWakeProbe, ArmFailureFallsBackWithoutRestartingDeadline) {
    PipelineWakeSignal wake;
    if (!wake.high_resolution_probe_wait_available()) GTEST_SKIP();
    wake.fail_next_timer_arm_for_test();
    const auto observed = wake.probe_snapshot();
    const int64_t deadline = qpc_deadline_after(100ms);
    const auto result = wake.wait_for_change_high_resolution_probe(observed, deadline);
    EXPECT_FALSE(result.changed);
    EXPECT_NE(result.wait_error, ERROR_SUCCESS);
    EXPECT_TRUE(result.fallback_used);
    EXPECT_EQ(result.fallback_error, result.wait_error);
    EXPECT_GE(result.wait_return_qpc, deadline);
}

TEST(PipelineWakeProbe, RepeatedFallbackRetainsRuntimeFailureReason) {
    PipelineWakeSignal wake;
    if (!wake.high_resolution_probe_wait_available()) GTEST_SKIP();
    wake.fail_next_timer_arm_for_test();
    auto observed = wake.probe_snapshot();
    const auto first = wake.wait_for_change_high_resolution_probe(
        observed, qpc_deadline_after(30ms));
    ASSERT_TRUE(first.fallback_used);
    ASSERT_EQ(first.fallback_error, ERROR_INVALID_FUNCTION);
    EXPECT_FALSE(first.high_resolution_timer_available_at_return);

    observed = wake.probe_snapshot();
    const auto second = wake.wait_for_change_high_resolution_probe(
        observed, qpc_deadline_after(30ms));
    EXPECT_TRUE(second.fallback_used);
    EXPECT_EQ(second.fallback_error, ERROR_INVALID_FUNCTION);
    EXPECT_EQ(second.timer_create_error, ERROR_SUCCESS);
    EXPECT_FALSE(second.high_resolution_timer_available_at_entry);
}

TEST(PipelineWakeProbe, WaitFailureFallsBackAndRecomputesDeadline) {
    PipelineWakeSignal wake;
    if (!wake.high_resolution_probe_wait_available()) GTEST_SKIP();
    wake.fail_next_wait_for_test();
    const auto observed = wake.probe_snapshot();
    const int64_t deadline = qpc_deadline_after(100ms);
    const auto result = wake.wait_for_change_high_resolution_probe(observed, deadline);
    EXPECT_FALSE(result.changed);
    EXPECT_NE(result.wait_error, ERROR_SUCCESS);
    EXPECT_TRUE(result.fallback_used);
    EXPECT_EQ(result.fallback_error, result.wait_error);
    EXPECT_GE(result.wait_return_qpc, deadline);
}

TEST(PipelineWakeProbe, StaleNotificationDoesNotMasqueradeAsChange) {
    PipelineWakeSignal wake;
    ASSERT_TRUE(wake.signal_stale_notification_for_test());
    const auto observed = wake.probe_snapshot();
    const int64_t deadline = qpc_deadline_after(40ms);
    const auto result = wake.wait_for_change_high_resolution_probe(observed, deadline);
    EXPECT_FALSE(result.changed);
    EXPECT_GE(result.wait_return_qpc, deadline);
}

TEST(PipelineWakeProbe, StaleTimerSignalIsDrainedBeforeRearming) {
    PipelineWakeSignal wake;
    if (!wake.high_resolution_probe_wait_available()) GTEST_SKIP();
    ASSERT_TRUE(wake.signal_stale_timer_for_test());
    const auto observed = wake.probe_snapshot();
    const int64_t deadline = qpc_deadline_after(40ms);
    const auto result = wake.wait_for_change_high_resolution_probe(observed, deadline);
    EXPECT_FALSE(result.changed);
    EXPECT_GE(result.wait_return_qpc, deadline);
}

TEST(PipelineWakeProbe, MultipleProducersDoNotLoseGenerationChanges) {
    PipelineWakeSignal wake;
    const auto observed = wake.probe_snapshot();
    auto waiter = std::async(std::launch::async, [&] {
        return wake.wait_for_change_high_resolution_probe(
            observed, qpc_deadline_after(500ms));
    });
    std::vector<std::thread> producers;
    for (int i = 0; i < 6; ++i) {
        producers.emplace_back([&wake, i] {
            for (int n = 0; n < 50; ++n) {
                wake.notify(i % 2 ? PipelineWakeSource::LoopbackAudio
                                  : PipelineWakeSource::MicrophoneAudio);
            }
        });
    }
    for (auto& producer : producers) producer.join();
    ASSERT_EQ(waiter.wait_for(1s), std::future_status::ready);
    EXPECT_TRUE(waiter.get().changed);
    EXPECT_EQ(wake.notification_count(PipelineWakeSource::MicrophoneAudio), 150u);
    EXPECT_EQ(wake.notification_count(PipelineWakeSource::LoopbackAudio), 150u);
}

TEST(PipelineWakeProbe, NotificationAfterTimerSelectionIsReconciled) {
    PipelineWakeSignal wake;
    if (!wake.high_resolution_probe_wait_available()) GTEST_SKIP();
    const auto observed = wake.probe_snapshot();
    wake.notify_after_timer_selection_for_test();
    const auto result = wake.wait_for_change_high_resolution_probe(
        observed, qpc_deadline_after(30ms));
    EXPECT_TRUE(result.changed);
    const auto after_notification = wake.probe_snapshot();
    const auto next = wake.wait_for_change_high_resolution_probe(
        after_notification, qpc_deadline_after(30ms));
    EXPECT_FALSE(next.changed);
}

TEST(PipelineWakeProbe, SignalFailureStillReturnsAtFiniteDeadline) {
    PipelineWakeSignal wake;
    if (!wake.high_resolution_probe_wait_available()) GTEST_SKIP();
    const auto observed = wake.probe_snapshot();
    wake.fail_next_notification_signal_for_test();
    auto waiter = std::async(std::launch::async, [&] {
        return wake.wait_for_change_high_resolution_probe(
            observed, qpc_deadline_after(120ms));
    });
    ASSERT_TRUE(wait_until_active(wake));
    wake.notify(PipelineWakeSource::Lifecycle);
    ASSERT_EQ(waiter.wait_for(1s), std::future_status::ready);
    const auto result = waiter.get();
    EXPECT_TRUE(result.changed);
    EXPECT_NE(result.wait_error, ERROR_SUCCESS);
    EXPECT_NE(result.notification_signal_error, ERROR_SUCCESS);
}

TEST(PipelineWakeProbe, ReusedSignalReportsTimerModeAndNotificationsPerWait) {
    PipelineWakeSignal wake;
    auto observed = wake.probe_snapshot();
    const auto first = wake.wait_for_change_high_resolution_probe(
        observed, qpc_deadline_after(20ms));
    EXPECT_FALSE(first.changed);
    EXPECT_EQ(first.used_high_resolution_timer, first.high_resolution_timer_available_at_entry);
    EXPECT_EQ(first.high_resolution_timer_available_at_return,
              wake.high_resolution_probe_wait_available());

    observed = wake.probe_snapshot();
    wake.notify(PipelineWakeSource::EncoderOutput);
    const auto second = wake.wait_for_change_high_resolution_probe(
        observed, qpc_deadline_after(100ms));
    EXPECT_TRUE(second.changed);
    EXPECT_FALSE(second.blocked);
    EXPECT_EQ(second.notifications[static_cast<std::size_t>(PipelineWakeSource::EncoderOutput)], 1u);
}

TEST(PipelineWakeProbe, CancelFailureDisablesTimerButPreservesNotification) {
    PipelineWakeSignal wake;
    if (!wake.high_resolution_probe_wait_available()) GTEST_SKIP();
    const auto observed = wake.probe_snapshot();
    wake.fail_next_timer_cancel_for_test();
    const int64_t deadline = qpc_deadline_after(500ms);
    auto waiter = std::async(std::launch::async, [&] {
        return wake.wait_for_change_high_resolution_probe(observed, deadline);
    });
    ASSERT_TRUE(wait_until_active(wake));
    wake.notify(PipelineWakeSource::Lifecycle);
    ASSERT_EQ(waiter.wait_for(1s), std::future_status::ready);
    const auto result = waiter.get();
    EXPECT_TRUE(result.changed);
    EXPECT_NE(result.timer_cancel_error, ERROR_SUCCESS);
    EXPECT_LT(result.wait_return_qpc, deadline);
}

} // namespace
