#include "encoder/power_mode.h"
#include "encoder/power_state_monitor.h"

#include <gtest/gtest.h>

#include <thread>

namespace {

sr::PowerApiSample successful_sample(BYTE ac, BYTE saver, BYTE battery = 61) {
    sr::PowerApiSample sample{};
    sample.status_call_succeeded = true;
    sample.status.ACLineStatus = ac;
    sample.status.SystemStatusFlag = saver;
    sample.status.BatteryFlag = 1;
    sample.status.BatteryLifePercent = battery;
    sample.scheme_call_succeeded = true;
    sample.scheme_guid = L"{11111111-2222-3333-4444-555555555555}";
    return sample;
}

sr::EncoderProfile requested_profile() {
    sr::EncoderProfile profile{};
    profile.fps = 60;
    profile.bitrate_bps = 8'000'000;
    profile.width = 1920;
    profile.height = 1080;
    return profile;
}

} // namespace

TEST(M5PowerSnapshot, MapsAcBatteryUpsAndUnknownWithoutTreatingUnknownAsAc) {
    sr::PowerStateSnapshot snapshot{};
    sr::PowerStateModel::apply_sample(snapshot, successful_sample(1, 0),
        sr::PowerObservationProvenance::Startup, 100);
    EXPECT_EQ(snapshot.source, sr::PowerSource::Ac);
    EXPECT_EQ(snapshot.energy_saver, sr::EnergySaverState::Off);

    sr::PowerStateModel::apply_notification(snapshot, sr::PowerNotificationKind::PowerSource, 2, 110);
    EXPECT_EQ(snapshot.source, sr::PowerSource::UpsShortTerm);
    sr::PowerStateModel::apply_notification(snapshot, sr::PowerNotificationKind::PowerSource, 1, 120);
    EXPECT_EQ(snapshot.source, sr::PowerSource::Battery);

    sr::PowerStateModel::apply_sample(snapshot, successful_sample(255, 1),
        sr::PowerObservationProvenance::Reconciliation, 130);
    EXPECT_EQ(snapshot.source, sr::PowerSource::Unknown);
    EXPECT_EQ(snapshot.energy_saver, sr::EnergySaverState::On);
    EXPECT_STREQ(sr::power_source_name(snapshot.source), L"Unknown");
}

TEST(M5PowerSnapshot, FirstApiFailureStaysUnknownAndLaterFailureKeepsLastValidObservation) {
    sr::PowerStateSnapshot snapshot{};
    sr::PowerApiSample failure{};
    failure.status_error = ERROR_ACCESS_DENIED;
    failure.scheme_error = ERROR_ACCESS_DENIED;
    sr::PowerStateModel::apply_sample(snapshot, failure,
        sr::PowerObservationProvenance::Reconciliation, 50);
    EXPECT_EQ(snapshot.source, sr::PowerSource::Unknown);
    EXPECT_FALSE(snapshot.api_sample_valid);
    EXPECT_EQ(snapshot.api_error, ERROR_ACCESS_DENIED);
    EXPECT_EQ(snapshot.last_valid_observation_qpc, 0);

    sr::PowerStateModel::apply_sample(snapshot, successful_sample(0, 1, 42),
        sr::PowerObservationProvenance::Startup, 100);
    EXPECT_EQ(snapshot.source, sr::PowerSource::Battery);
    EXPECT_EQ(snapshot.energy_saver, sr::EnergySaverState::On);
    EXPECT_TRUE(snapshot.battery_percent_available);
    EXPECT_EQ(snapshot.battery_percent, 42);
    EXPECT_EQ(snapshot.last_valid_observation_qpc, 100);

    sr::PowerStateModel::apply_sample(snapshot, failure,
        sr::PowerObservationProvenance::Reconciliation, 150);
    EXPECT_EQ(snapshot.source, sr::PowerSource::Battery);
    EXPECT_EQ(snapshot.energy_saver, sr::EnergySaverState::On);
    EXPECT_EQ(snapshot.last_valid_observation_qpc, 100);
    EXPECT_EQ(snapshot.provenance, sr::PowerObservationProvenance::ApiFailure);
}

TEST(M5PowerSnapshot, DuplicateAndRapidNotificationsAreCountedAndLatestStateWins) {
    sr::PowerStateSnapshot snapshot{};
    sr::PowerStateModel::apply_notification(snapshot, sr::PowerNotificationKind::PowerSource, 0, 10);
    sr::PowerStateModel::apply_notification(snapshot, sr::PowerNotificationKind::PowerSource, 0, 20);
    sr::PowerStateModel::apply_notification(snapshot, sr::PowerNotificationKind::PowerSource, 1, 30);
    sr::PowerStateModel::apply_notification(snapshot, sr::PowerNotificationKind::EnergySaver, 1, 40);
    sr::PowerStateModel::apply_notification(snapshot, sr::PowerNotificationKind::EnergySaver, 1, 45);
    sr::PowerStateModel::apply_notification(snapshot, sr::PowerNotificationKind::EnergySaver, 0, 50);
    sr::PowerStateModel::apply_notification(snapshot, sr::PowerNotificationKind::EnergySaver, 5, 60);

    EXPECT_EQ(snapshot.notification_count, 6u);
    EXPECT_EQ(snapshot.duplicate_notification_count, 2u);
    EXPECT_EQ(snapshot.source, sr::PowerSource::Battery);
    EXPECT_EQ(snapshot.energy_saver, sr::EnergySaverState::Off);
}

TEST(M5PowerSnapshot, MissedNotificationIsRecoveredByReconciliation) {
    sr::PowerStateSnapshot snapshot{};
    sr::PowerStateModel::apply_sample(snapshot, successful_sample(1, 0),
        sr::PowerObservationProvenance::Startup, 10);
    sr::PowerStateModel::apply_sample(snapshot, successful_sample(0, 1),
        sr::PowerObservationProvenance::Reconciliation, 20);
    EXPECT_EQ(snapshot.source, sr::PowerSource::Battery);
    EXPECT_EQ(snapshot.energy_saver, sr::EnergySaverState::On);
    EXPECT_EQ(snapshot.provenance, sr::PowerObservationProvenance::Reconciliation);
    EXPECT_EQ(snapshot.notification_count, 0u);
}

TEST(M5PowerSnapshot, ResumeReconciliationRecordsProvenanceAndNotificationLatency) {
    sr::PowerStateSnapshot snapshot{};
    sr::PowerStateModel::apply_notification(snapshot, sr::PowerNotificationKind::PowerSource, 1, 100);
    sr::PowerStateModel::apply_sample(snapshot, successful_sample(0, 1),
        sr::PowerObservationProvenance::SystemResume, 145);
    EXPECT_EQ(snapshot.provenance, sr::PowerObservationProvenance::SystemResume);
    EXPECT_EQ(snapshot.notification_to_observation_qpc, 45);
}

TEST(M5PowerSnapshot, StaleNotificationCannotOverrideANewerApiObservation) {
    sr::PowerStateSnapshot snapshot{};
    sr::PowerStateModel::apply_sample(snapshot, successful_sample(1, 0),
        sr::PowerObservationProvenance::Startup, 200);
    sr::PowerStateModel::apply_notification(snapshot,
        sr::PowerNotificationKind::PowerSource, 1, 190);
    EXPECT_EQ(snapshot.source, sr::PowerSource::Ac);
    EXPECT_EQ(snapshot.stale_notification_count, 1u);
    EXPECT_EQ(snapshot.notification_qpc, 190);
    EXPECT_EQ(snapshot.observed_qpc, 200);
}

TEST(M5PowerSnapshot, NewerApiSampleWinsAndUpsRemainsMoreSpecificThanBatteryApiState) {
    sr::PowerStateSnapshot snapshot{};
    sr::PowerStateModel::apply_sample(snapshot, successful_sample(1, 0),
        sr::PowerObservationProvenance::Startup, 100);
    sr::PowerStateModel::apply_notification(snapshot,
        sr::PowerNotificationKind::PowerSource, 2, 110);
    sr::PowerStateModel::apply_sample(snapshot, successful_sample(0, 0),
        sr::PowerObservationProvenance::Notification, 120);
    EXPECT_EQ(snapshot.source, sr::PowerSource::UpsShortTerm);

    sr::PowerStateModel::apply_notification(snapshot,
        sr::PowerNotificationKind::PowerSource, 1, 130);
    sr::PowerStateModel::apply_sample(snapshot, successful_sample(0, 0),
        sr::PowerObservationProvenance::Notification, 140);
    EXPECT_EQ(snapshot.source, sr::PowerSource::Battery);
}

TEST(M5PowerSnapshot, NotificationLatencyIsHistoricalAndReconciliationTimeAdvances) {
    sr::PowerStateSnapshot snapshot{};
    sr::PowerStateModel::apply_sample(snapshot, successful_sample(1, 0),
        sr::PowerObservationProvenance::Startup, 1000);
    sr::PowerStateModel::apply_notification(snapshot,
        sr::PowerNotificationKind::PowerSource, 1, 1010);
    sr::PowerStateModel::apply_sample(snapshot, successful_sample(0, 0),
        sr::PowerObservationProvenance::Notification, 1050);
    EXPECT_EQ(snapshot.notification_to_observation_qpc, 40);

    sr::PowerStateModel::apply_sample(snapshot, successful_sample(0, 0),
        sr::PowerObservationProvenance::Reconciliation, 9000);
    EXPECT_EQ(snapshot.notification_to_observation_qpc, 40);
    EXPECT_EQ(snapshot.last_reconciliation_qpc, 9000);
}

TEST(M5PowerSnapshot, TransitionHistoryUsesItsOwnNotificationAndCurrentObservationTime) {
    sr::PowerStateSnapshot first_transition{};
    first_transition.notification_qpc = 100;
    first_transition.notification_to_observation_qpc = 7; // stale prior value
    first_transition.battery_percent = 41;

    sr::PowerStateSnapshot observation{};
    observation.observed_qpc = 160;
    observation.last_valid_observation_qpc = 160;
    observation.last_reconciliation_qpc = 160;
    observation.reconciliation_provenance = sr::PowerObservationProvenance::Notification;
    observation.api_sample_valid = true;
    observation.battery_available = true;
    observation.battery_percent_available = true;
    observation.battery_percent = 36;

    sr::PowerStateModel::apply_observation_timing(first_transition, observation);
    EXPECT_EQ(first_transition.notification_to_observation_qpc, 60);
    EXPECT_EQ(first_transition.observed_qpc, 160);
    EXPECT_EQ(first_transition.last_valid_observation_qpc, 160);
    EXPECT_EQ(first_transition.reconciliation_provenance,
        sr::PowerObservationProvenance::Notification);
    EXPECT_TRUE(first_transition.api_sample_valid);
    EXPECT_EQ(first_transition.battery_percent, 36);
}

TEST(M5PowerPolicy, CfrAndAdaptiveSharePreserveAndClampSemantics) {
    const auto requested = requested_profile();
    for (const auto source : {sr::PowerSource::Ac, sr::PowerSource::Unknown,
                              sr::PowerSource::UpsShortTerm}) {
        const auto cfr = sr::RecordingPowerPolicy::apply_startup_profile(requested, source, false);
        const auto adaptive = sr::RecordingPowerPolicy::apply_startup_profile(requested, source, false);
        EXPECT_EQ(cfr.fps, adaptive.fps);
        EXPECT_EQ(cfr.width, adaptive.width);
        EXPECT_EQ(cfr.bitrate_bps, adaptive.bitrate_bps);
        EXPECT_EQ(cfr.fps, requested.fps);
    }
    const auto battery = sr::RecordingPowerPolicy::apply_startup_profile(
        requested, sr::PowerSource::Battery, false);
    EXPECT_EQ(battery.fps, 15u);
    EXPECT_EQ(battery.width, 848u);
    const auto hq = sr::RecordingPowerPolicy::apply_startup_profile(
        requested, sr::PowerSource::Battery, true);
    EXPECT_EQ(hq.fps, requested.fps);
    EXPECT_EQ(hq.width, requested.width);
    EXPECT_EQ(sr::RecordingPowerPolicy::capture_target_fps(60, sr::PowerSource::Unknown, false), 60u);
    EXPECT_EQ(sr::RecordingPowerPolicy::capture_target_fps(60, sr::PowerSource::Battery, false), 15u);
}

TEST(M5PowerMonitor, StartsReconcilesAndStopsRepeatedlyDuringStateObservation) {
    for (int iteration = 0; iteration < 2; ++iteration) {
        sr::PowerStateMonitor monitor;
        ASSERT_TRUE(monitor.start());
        const auto startup = monitor.snapshot();
        EXPECT_GT(startup.version, 0u);
        EXPECT_TRUE(startup.source_notification_registered ||
            startup.source_notification_error != ERROR_SUCCESS);
        EXPECT_TRUE(startup.saver_notification_registered ||
            startup.saver_notification_error != ERROR_SUCCESS);
        EXPECT_TRUE(startup.suspend_resume_notification_registered ||
            startup.suspend_resume_notification_error != ERROR_SUCCESS);
        EXPECT_EQ(monitor.generation(), startup.version);
        const auto initial_changes = monitor.take_changes();
        EXPECT_EQ(initial_changes.current.version, monitor.generation());
        const auto snapshot = monitor.reconcile_now(sr::PowerObservationProvenance::SystemResume);
        EXPECT_GT(snapshot.version, 0u);
        EXPECT_EQ(monitor.generation(), snapshot.version);
        std::atomic<bool> observing{true};
        std::thread observer([&monitor, &observing] {
            while (observing.load(std::memory_order_acquire))
                (void)monitor.reconcile_now(sr::PowerObservationProvenance::Reconciliation);
        });
        std::this_thread::yield();
        monitor.stop();
        observing.store(false, std::memory_order_release);
        observer.join();
    }
}
