#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "utils/logging.h"
#include "utils/session_diagnostics.h"

TEST(SessionDiagnosticsTest, PathForOutputReplacesMp4Suffix) {
    EXPECT_EQ(
        sr::SessionDiagnostics::path_for_output(
            L"C:\\Recordings\\ScreenRec_2026-05-25_20-00-00.mp4"),
        L"C:\\Recordings\\_diagnostics\\ScreenRec_2026-05-25_20-00-00.diagnostics.txt");
}

TEST(SessionDiagnosticsTest, PathForOutputAppendsWhenSuffixIsDifferent) {
    EXPECT_EQ(
        sr::SessionDiagnostics::path_for_output(L"C:\\Recordings\\ScreenRec.partial.mp4"),
        L"C:\\Recordings\\_diagnostics\\ScreenRec.partial.diagnostics.txt");
    EXPECT_EQ(
        sr::SessionDiagnostics::path_for_output(L"C:\\Recordings\\ScreenRec"),
        L"C:\\Recordings\\_diagnostics\\ScreenRec.diagnostics.txt");
}

TEST(SessionDiagnosticsTest, StartSummaryIncludesHardwareProfileAndPowerState) {
    sr::SessionDiagnostics::StartInfo info;
    info.build_commit = L"abc123def456";
    info.output_path = L"C:\\Recordings\\ScreenRec.mp4";
    info.adapter_name = L"Intel(R) Iris(R) Xe Graphics";
    info.probed_encoder_name = L"Intel Quick Sync Video H.264 Encoder MFT";
    info.encoder_mode = L"HW";
    info.power_state = L"Battery";
    info.high_quality = true;
    info.width = 1920;
    info.height = 1080;
    info.fps = 60;
    info.bitrate_bps = 10'000'000;

    const std::wstring summary = sr::SessionDiagnostics::format_start_summary(info);

    EXPECT_NE(summary.find(L"output=C:\\Recordings\\ScreenRec.mp4"), std::wstring::npos);
    EXPECT_NE(summary.find(L"build_commit=abc123def456"), std::wstring::npos);
    EXPECT_NE(summary.find(L"adapter=Intel(R) Iris(R) Xe Graphics"), std::wstring::npos);
    EXPECT_NE(summary.find(L"encoder_mode=HW"), std::wstring::npos);
    EXPECT_NE(summary.find(L"power=Battery"), std::wstring::npos);
    EXPECT_NE(summary.find(L"quality=HQ"), std::wstring::npos);
    EXPECT_NE(summary.find(L"profile=1920x1080@60fps 10000000bps"), std::wstring::npos);
}

TEST(SessionDiagnosticsTest, StopSummaryMarksIncompleteEncoderDrain) {
    sr::SessionDiagnostics::StopInfo info;
    info.status = L"incomplete";
    info.encoder_mode = L"HW";
    info.encoder_drain_complete = false;
    info.encoder_pending_inputs = 4;
    info.encoder_drain_samples = 2;
    info.encoder_drain_ms = 3000;
    info.finalize_ms = 45;
    info.encoder_inputs_abandoned = 3;
    info.encoder_inputs_offered = 12;
    info.encoder_inputs_accepted = 10;
    info.encoder_outputs_produced = 9;
    info.encoder_inputs_retried = 2;
    info.encoder_input_backpressure_attempts = 4;
    info.encoder_input_backpressure_timeouts = 1;
    info.encoder_input_backpressure_recoveries = 2;
    info.encoder_input_backpressure_cancellations = 1;
    info.encoder_input_backpressure_failures = 3;
    info.encoder_input_backpressure_max_wait_us = 1200;
    info.encoder_input_backpressure_p95_wait_us = 1024;
    info.audio_write_failures = 1;
    info.audio_sample_preparation_failures = 1;
    info.audio_samples_not_written = 7;
    info.video_samples_not_written = 5;
    info.audio_queue_rejections = 3;
    info.video_queue_rejections = 2;
    info.writer_drain_timed_out = true;
    info.terminal_pipeline_failures = 1;
    info.audio_source_start_failures = 2;
    info.diagnostic_log_dropped = 2;

    const std::wstring summary = sr::SessionDiagnostics::format_stop_summary(info);
    EXPECT_NE(summary.find(L"status=incomplete"), std::wstring::npos);
    EXPECT_NE(summary.find(L"encoder_drain_complete=0"), std::wstring::npos);
    EXPECT_NE(summary.find(L"encoder_pending_inputs=4"), std::wstring::npos);
    EXPECT_NE(summary.find(L"encoder_drain_ms=3000"), std::wstring::npos);
    EXPECT_NE(summary.find(L"finalize_ms=45"), std::wstring::npos);
    EXPECT_NE(summary.find(L"encoder_inputs_abandoned=3"), std::wstring::npos);
    EXPECT_NE(summary.find(L"encoder_inputs_offered=12"), std::wstring::npos);
    EXPECT_NE(summary.find(L"encoder_inputs_accepted=10"), std::wstring::npos);
    EXPECT_NE(summary.find(L"encoder_outputs_produced=9"), std::wstring::npos);
    EXPECT_NE(summary.find(L"encoder_inputs_retried=2"), std::wstring::npos);
    EXPECT_NE(summary.find(L"encoder_input_backpressure_attempts=4"), std::wstring::npos);
    EXPECT_NE(summary.find(L"encoder_input_backpressure_timeouts=1"), std::wstring::npos);
    EXPECT_NE(summary.find(L"encoder_input_backpressure_recoveries=2"), std::wstring::npos);
    EXPECT_NE(summary.find(L"encoder_input_backpressure_cancellations=1"), std::wstring::npos);
    EXPECT_NE(summary.find(L"encoder_input_backpressure_failures=3"), std::wstring::npos);
    EXPECT_NE(summary.find(L"encoder_input_backpressure_max_wait_us=1200"), std::wstring::npos);
    EXPECT_NE(summary.find(L"encoder_input_backpressure_p95_wait_us=1024"), std::wstring::npos);
    EXPECT_NE(summary.find(L"audio_write_failures=1"), std::wstring::npos);
    EXPECT_NE(summary.find(L"audio_sample_preparation_failures=1"), std::wstring::npos);
    EXPECT_NE(summary.find(L"audio_samples_not_written=7"), std::wstring::npos);
    EXPECT_NE(summary.find(L"video_samples_not_written=5"), std::wstring::npos);
    EXPECT_NE(summary.find(L"audio_queue_rejections=3"), std::wstring::npos);
    EXPECT_NE(summary.find(L"video_queue_rejections=2"), std::wstring::npos);
    EXPECT_NE(summary.find(L"writer_drain_timed_out=1"), std::wstring::npos);
    EXPECT_NE(summary.find(L"terminal_pipeline_failures=1"), std::wstring::npos);
    EXPECT_NE(summary.find(L"audio_source_start_failures=2"), std::wstring::npos);
    EXPECT_NE(summary.find(L"diagnostic_log_dropped=2"), std::wstring::npos);
}

TEST(SessionDiagnosticsTest, WritesStructuredRecordingTimingSidecarWithPauseIntervals) {
    const auto root = std::filesystem::temp_directory_path() /
        (L"screen_recorder_timing_sidecar_test_" +
         std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    ASSERT_FALSE(ec);

    sr::SessionDiagnostics diagnostics;
    const auto output = (root / L"sample.mp4").wstring();
    ASSERT_TRUE(diagnostics.open_for_output(output));
    sr::SessionDiagnostics::StartInfo start;
    start.power_state = L"AC";
    start.power_snapshot.source = sr::PowerSource::Ac;
    start.power_snapshot.energy_saver = sr::EnergySaverState::Off;
    start.power_snapshot.api_sample_valid = true;
    start.power_snapshot.last_valid_observation_qpc = 900;
    start.requested_width = 1920;
    start.requested_height = 1080;
    start.requested_fps = 60;
    start.requested_bitrate_bps = 8'000'000;
    start.width = 1280;
    start.height = 720;
    start.fps = 15;
    start.bitrate_bps = 1'500'000;
    diagnostics.write_start(start);
    sr::SessionDiagnostics::RecordingTimingInfo timing;
    timing.clock_anchor_qpc = 1000;
    timing.clock_qpc_frequency = 10'000'000;
    timing.media_origin_session_pts = 50;
    timing.media_stop_cutoff_pts = 60'000'000;
    timing.pause_intervals_qpc = {{20'000'000, 30'000'000}, {40'000'000, -1}};
    timing.build_commit = L"abc123";
    timing.build_tree = L"clean";
    timing.build_configuration = L"Release";
    timing.encoder_mode = L"fixed_fps";
    timing.power_state_at_end = L"AC";
    timing.power_snapshot_at_end.source = sr::PowerSource::Ac;
    timing.power_snapshot_at_end.energy_saver = sr::EnergySaverState::Off;
    timing.power_snapshot_at_end.api_sample_valid = true;
    timing.width = 1280;
    timing.height = 720;
    timing.max_fps = 60;
    timing.bitrate_bps = 5'000'000;
    timing.loopback_enabled = true;
    ASSERT_TRUE(diagnostics.write_recording_timing_sidecar(timing));
    ASSERT_TRUE(sr::flush_persistent_log(std::chrono::seconds(3)));

    std::filesystem::path sidecar(diagnostics.path());
    sidecar.replace_extension(L".timing.json");
    std::ifstream input(sidecar, std::ios::binary);
    ASSERT_TRUE(input.good());
    const std::string json((std::istreambuf_iterator<char>(input)), {});
    EXPECT_NE(json.find("\"clock_anchor_qpc\": 1000"), std::string::npos);
    EXPECT_NE(json.find("\"media_origin_session_pts\": 50"), std::string::npos);
    EXPECT_NE(json.find("\"media_stop_cutoff_pts\": 60000000"), std::string::npos);
    EXPECT_NE(json.find("\"start_qpc\": 40000000, \"end_qpc\": -1"), std::string::npos);
    EXPECT_NE(json.find("\"mode\": \"fixed_fps\""), std::string::npos);
    EXPECT_NE(json.find("\"working_tree\": \"clean\""), std::string::npos);
    EXPECT_NE(json.find("\"power_state_at_start\": \"AC\""), std::string::npos);
    EXPECT_NE(json.find("\"source\": \"AC\""), std::string::npos);
    EXPECT_NE(json.find("\"last_valid_observation_qpc\": 900"), std::string::npos);
    EXPECT_NE(json.find("\"loopback_enabled\": true"), std::string::npos);
    std::filesystem::path diagnostic_path(diagnostics.path());
    std::ifstream diagnostic_input(diagnostic_path, std::ios::binary);
    ASSERT_TRUE(diagnostic_input.good());
    const std::string diagnostic_text((std::istreambuf_iterator<char>(diagnostic_input)), {});
    EXPECT_NE(diagnostic_text.find("requested=1920x1080@60fps/8000000bps effective=1280x720@15fps/1500000bps"), std::string::npos);
    std::filesystem::remove_all(root, ec);
}

TEST(SessionDiagnosticsTest, WritesBoundedAudioPathTraceDirectlyWithCompleteCounts) {
    const auto root = std::filesystem::temp_directory_path() / L"screen_recorder_audio_trace_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    ASSERT_FALSE(ec);

    sr::SessionDiagnostics diagnostics;
    ASSERT_TRUE(diagnostics.open_for_output((root / L"sample.mp4").wstring()));
    const std::vector<std::string> rows{
        R"({"type":"loopback_packet","index":0,"pts_100ns":1234})",
        R"({"type":"mixer_block","index":0,"pts_100ns":1234})"};
    const std::vector<sr::SessionDiagnostics::TraceCategoryCount> counts{
        {"loopback_packets", 1, 1, 0},
        {"mixer_blocks", 1, 1, 0}};
    uint32_t error = 0;
    ASSERT_TRUE(diagnostics.write_audio_path_trace_artifact(rows, counts, &error));
    EXPECT_EQ(error, 0);

    std::filesystem::path artifact(diagnostics.path());
    artifact.replace_extension(L".audio-path-trace.jsonl");
    std::ifstream input(artifact, std::ios::binary);
    ASSERT_TRUE(input.good());
    const std::string jsonl((std::istreambuf_iterator<char>(input)), {});
    EXPECT_NE(jsonl.find(R"("expected_records":2)"), std::string::npos);
    EXPECT_NE(jsonl.find(R"("exported_records":2)"), std::string::npos);
    EXPECT_NE(jsonl.find(R"("complete":true)"), std::string::npos);
    EXPECT_NE(jsonl.find(R"("type":"loopback_packet","index":0,"pts_100ns":1234})"),
              std::string::npos);
    std::filesystem::remove_all(root, ec);
}

TEST(SessionDiagnosticsTest, AudioPathTraceArtifactReportsSourceBufferDrops) {
    const auto root = std::filesystem::temp_directory_path() / L"screen_recorder_audio_trace_drop_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    ASSERT_FALSE(ec);

    sr::SessionDiagnostics diagnostics;
    ASSERT_TRUE(diagnostics.open_for_output((root / L"sample.mp4").wstring()));
    const std::vector<std::string> rows{R"({"type":"loopback_packet","index":0})"};
    const std::vector<sr::SessionDiagnostics::TraceCategoryCount> counts{
        {"loopback_packets", 2, 1, 1}};
    uint32_t error = 0;
    ASSERT_TRUE(diagnostics.write_audio_path_trace_artifact(rows, counts, &error));

    std::filesystem::path artifact(diagnostics.path());
    artifact.replace_extension(L".audio-path-trace.jsonl");
    std::ifstream input(artifact, std::ios::binary);
    ASSERT_TRUE(input.good());
    const std::string jsonl((std::istreambuf_iterator<char>(input)), {});
    EXPECT_NE(jsonl.find(R"("expected_records":2)"), std::string::npos);
    EXPECT_NE(jsonl.find(R"("exported_records":1)"), std::string::npos);
    EXPECT_NE(jsonl.find(R"("dropped_records":1)"), std::string::npos);
    EXPECT_NE(jsonl.find(R"("complete":false)"), std::string::npos);
    std::filesystem::remove_all(root, ec);
}

TEST(SessionDiagnosticsTest, WritesIncidentTraceWithOverwriteAndFirstIncidentCounts) {
    const auto root = std::filesystem::temp_directory_path() / L"screen_recorder_incident_trace_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    ASSERT_FALSE(ec);

    sr::SessionDiagnostics diagnostics;
    ASSERT_TRUE(diagnostics.open_for_output((root / L"sample.mp4").wstring()));
    const std::vector<std::string> records{
        R"({"type":"controller","kind":"missed_deadline","qpc_ticks":123})"};
    uint32_t error = 0;
    ASSERT_TRUE(diagnostics.write_incident_trace_artifact(records, 3, 1, 1, 1, 0, true, &error));
    EXPECT_EQ(error, 0u);

    std::filesystem::path artifact(diagnostics.path());
    artifact.replace_extension(L".incident-trace.jsonl");
    std::ifstream input(artifact, std::ios::binary);
    ASSERT_TRUE(input.good());
    const std::string jsonl((std::istreambuf_iterator<char>(input)), {});
    EXPECT_NE(jsonl.find(R"("expected_records":3)"), std::string::npos);
    EXPECT_NE(jsonl.find(R"("exported_records":1)"), std::string::npos);
    EXPECT_NE(jsonl.find(R"("overwritten_records":1)"), std::string::npos);
    EXPECT_NE(jsonl.find(R"("discarded_records":1)"), std::string::npos);
    EXPECT_NE(jsonl.find(R"("audio_history_policy":"latest_events_per_source")"), std::string::npos);
    EXPECT_NE(jsonl.find(R"("microphone_history_capacity":64)"), std::string::npos);
    EXPECT_NE(jsonl.find(R"("microphone_overwritten_records":1)"), std::string::npos);
    EXPECT_NE(jsonl.find(R"("loopback_overwritten_records":0)"), std::string::npos);
    EXPECT_NE(jsonl.find(R"("first_incident_captured":true)"), std::string::npos);
    EXPECT_NE(jsonl.find(R"("complete":true)"), std::string::npos);

    const std::vector<std::string> malformed{"{\"type\":\"bad\"}\n{"};
    EXPECT_FALSE(diagnostics.write_incident_trace_artifact(malformed, 1, 0, 0, 0, 0, false, &error));
    EXPECT_EQ(error, ERROR_INVALID_DATA);
    std::filesystem::remove_all(root, ec);
}

TEST(SessionDiagnosticsTest, StopSummaryIncludesCaptureSetupFailures) {
    sr::SessionDiagnostics::StopInfo info;
    info.status = L"incomplete";
    info.capture_resize_failures = 2;
    info.capture_texture_acquisition_failures = 3;
    const std::wstring summary = sr::SessionDiagnostics::format_stop_summary(info);
    EXPECT_NE(summary.find(L"capture_resize_failures=2"), std::wstring::npos);
    EXPECT_NE(summary.find(L"capture_texture_acquisition_failures=3"), std::wstring::npos);
}

TEST(SessionDiagnosticsTest, StopSummaryReportsMissedFixedFrameSlots) {
    sr::SessionDiagnostics::StopInfo info;
    info.status = L"incomplete";
    info.video_scheduled_frame_drops = 3;
    const std::wstring summary = sr::SessionDiagnostics::format_stop_summary(info);
    EXPECT_NE(summary.find(L"video_scheduled_frame_drops=3"), std::wstring::npos);
}
