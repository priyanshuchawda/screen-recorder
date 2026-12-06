#include <cstdint>

#include <gtest/gtest.h>

#include "diagnostics/bounded_incident_history.h"
#include "diagnostics/incident_trace.h"
#include "diagnostics/incident_trace_time.h"

namespace {

struct TraceEvent {
    uint64_t sequence = 0;
    int64_t qpc_ticks = 0;
    int64_t media_pts_100ns = -1;
    uint64_t missed_slots = 0;
    uint64_t lateness_qpc_ticks = 0;
};

TEST(BoundedIncidentHistory, WraparoundSnapshotIsChronologicalAndCountsOverwrites) {
    sr::BoundedIncidentHistory<TraceEvent, 3> history(true);
    history.record({1, 1001, 101});
    history.record({2, 2002, 202});
    history.record({3, 3003, 303});
    history.record({4, 4004, 404});

    const auto snapshot = history.snapshot();
    ASSERT_EQ(snapshot.count, 3u);
    EXPECT_EQ(snapshot.overwritten, 1u);
    EXPECT_EQ(snapshot.entries[0].sequence, 2u);
    EXPECT_EQ(snapshot.entries[1].sequence, 3u);
    EXPECT_EQ(snapshot.entries[2].sequence, 4u);
    EXPECT_EQ(snapshot.entries[0].qpc_ticks, 2002);
    EXPECT_EQ(snapshot.entries[0].media_pts_100ns, 202);
}

TEST(BoundedIncidentHistory, SnapshotIntoMatchesValueSnapshot) {
    sr::BoundedIncidentHistory<TraceEvent, 3> history(true);
    history.record({1, 1001, 101});
    history.record({2, 2002, 202});
    history.record({3, 3003, 303});
    history.record({4, 4004, 404});

    sr::BoundedIncidentHistory<TraceEvent, 3>::Snapshot output{};
    history.snapshot_into(output);
    const auto value = history.snapshot();

    ASSERT_EQ(output.count, value.count);
    EXPECT_EQ(output.overwritten, value.overwritten);
    EXPECT_EQ(output.discarded_after_incident, value.discarded_after_incident);
    for (std::size_t i = 0; i < output.count; ++i) {
        EXPECT_EQ(output.entries[i].sequence, value.entries[i].sequence);
        EXPECT_EQ(output.entries[i].qpc_ticks, value.entries[i].qpc_ticks);
    }
}

TEST(BoundedIncidentHistory, PreservesTheFirstIncidentAndItsPrecedingHistory) {
    sr::BoundedIncidentHistory<TraceEvent, 4> history(true);
    history.record({10, 10000, 100});
    history.record({11, 11000, 110});

    ASSERT_TRUE(history.capture_first_incident({12, 12000, 120, 3, 95}));
    history.record({13, 13000, 130});
    history.record({14, 14000, 140});
    EXPECT_FALSE(history.capture_first_incident({15, 15000, 150, 2, 40}));

    const auto frozen = history.snapshot();
    ASSERT_EQ(frozen.count, 2u);
    EXPECT_EQ(frozen.discarded_after_incident, 2u);
    EXPECT_EQ(frozen.entries[0].sequence, 10u);
    EXPECT_EQ(frozen.entries[1].sequence, 11u);
    const auto incident = history.first_incident();
    ASSERT_TRUE(incident.captured);
    EXPECT_EQ(incident.event.sequence, 12u);
    EXPECT_EQ(incident.event.missed_slots, 3u);
    EXPECT_EQ(incident.event.lateness_qpc_ticks, 95u);
    ASSERT_EQ(incident.preceding.count, 2u);
    EXPECT_EQ(incident.preceding.entries[0].sequence, 10u);
    EXPECT_EQ(incident.preceding.entries[1].sequence, 11u);
}

TEST(BoundedIncidentHistory, DisabledModeDoesNotRetainEventsOrIncidents) {
    sr::BoundedIncidentHistory<TraceEvent, 2> history(false);
    history.record({1, 101, 11});
    EXPECT_FALSE(history.capture_first_incident({2, 202, 22}));

    const auto snapshot = history.snapshot();
    EXPECT_EQ(snapshot.count, 0u);
    EXPECT_EQ(snapshot.overwritten, 0u);
    EXPECT_FALSE(history.first_incident().captured);
}

TEST(IncidentTraceTime, CorrelatesAudioAndVideoUsingQpcNotMediaPts) {
    const sr::QpcTraceTimestamp video{10'000'000, 10'000'000};
    const sr::QpcTraceTimestamp audio{10'250'000, 10'000'000};

    EXPECT_EQ(sr::qpc_delta_100ns(video, audio), 250'000u);
    EXPECT_EQ(sr::qpc_delta_100ns(audio, video), 250'000u);
    EXPECT_EQ(sr::qpc_delta_100ns({1, 0}, audio), 0u);
    EXPECT_EQ(sr::qpc_delta_100ns({-250'000, 10'000'000}, {0, 10'000'000}), 250'000u);
    EXPECT_EQ(sr::qpc_delta_100ns({1, 1'000}, {2, 10'000'000}), 0u);
}

TEST(IncidentTraceTime, CorrelatesAudioDiscontinuityWithControllerDeadlineIncident) {
    sr::ControllerIncidentEvent deadline{};
    deadline.kind = sr::ControllerIncidentEventKind::MissedDeadline;
    deadline.qpc_ticks = 20'000'000;
    deadline.qpc_frequency = 10'000'000;

    sr::AudioDiscontinuityEvent audio{};
    audio.arrival_qpc_ticks = 20'120'000;
    audio.qpc_frequency = 10'000'000;
    audio.estimated_gap_100ns = 2'000'000;
    audio.source = static_cast<uint32_t>(sr::AudioIncidentSource::Microphone);

    EXPECT_EQ(sr::qpc_delta_100ns(
        {deadline.qpc_ticks, deadline.qpc_frequency},
        {audio.arrival_qpc_ticks, audio.qpc_frequency}), 120'000u);
    EXPECT_EQ(audio.estimated_gap_100ns, 2'000'000);
}

TEST(BoundedIncidentHistory, ClearResetsCountsAndIncidentForNextSession) {
    sr::BoundedIncidentHistory<TraceEvent, 2> history(true);
    history.record({1, 100, 10});
    ASSERT_TRUE(history.capture_first_incident({2, 200, 20}));
    history.clear();
    EXPECT_EQ(history.snapshot().count, 0u);
    EXPECT_EQ(history.snapshot().overwritten, 0u);
    EXPECT_EQ(history.snapshot().discarded_after_incident, 0u);
    EXPECT_FALSE(history.first_incident().captured);
    history.record({3, 300, 30});
    EXPECT_EQ(history.snapshot().entries[0].sequence, 3u);
}

} // namespace
