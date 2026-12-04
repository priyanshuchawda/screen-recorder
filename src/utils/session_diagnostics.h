#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include "encoder/power_state_monitor.h"

namespace sr {

class SessionDiagnostics {
public:
    struct StartInfo {
        std::wstring output_path;
        std::wstring build_commit;
        std::wstring adapter_name;
        std::wstring probed_encoder_name;
        std::wstring encoder_mode;
        std::wstring power_state;
        PowerStateSnapshot power_snapshot;
        bool high_quality = false;
        uint32_t requested_width = 0;
        uint32_t requested_height = 0;
        uint32_t requested_fps = 0;
        uint32_t requested_bitrate_bps = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t fps = 0;
        uint32_t bitrate_bps = 0;
    };

    struct StopInfo {
        std::wstring status;
        std::wstring encoder_mode;
        uint32_t frames_captured = 0;
        uint32_t frames_encoded = 0;
        uint32_t frames_dropped = 0;
        uint64_t video_scheduled_frame_drops = 0;
        uint64_t video_unsubmitted_frames = 0;
        uint32_t capture_resize_failures = 0;
        uint32_t capture_texture_acquisition_failures = 0;
        uint32_t queue_drops = 0;
        uint32_t video_write_failures = 0;
        uint64_t video_samples_not_written = 0;
        uint64_t video_queue_rejections = 0;
        uint64_t video_sink_write_failures = 0;
        uint32_t audio_queue_drops = 0;
        uint32_t audio_resampler_failures = 0;
        uint32_t audio_write_failures = 0;
        uint64_t audio_sample_preparation_failures = 0;
        uint64_t audio_samples_not_written = 0;
        uint64_t audio_queue_rejections = 0;
        uint64_t audio_sink_write_failures = 0;
        uint64_t writer_discarded_packets = 0;
        uint64_t writer_invalid_sample_rejections = 0;
        uint32_t terminal_pipeline_failures = 0;
        bool writer_drain_timed_out = false;
        uint32_t audio_source_start_failures = 0;
        uint64_t audio_mixer_dropped_packets = 0;
        uint64_t audio_mixer_rejected_packets = 0;
        uint64_t audio_mixer_late_packet_frames = 0;
        uint64_t audio_mixer_high_water_packets = 0;
        uint64_t audio_mixer_high_water_bytes = 0;
        uint64_t audio_mixer_high_water_duration_100ns = 0;
        uint32_t audio_packets = 0;
        bool encoder_drain_complete = true;
        uint64_t encoder_pending_inputs = 0;
        uint64_t encoder_deferred_inputs_pending = 0;
        uint64_t encoder_deferred_inputs_high_watermark = 0;
        uint64_t encoder_inputs_offered = 0;
        uint64_t encoder_inputs_accepted = 0;
        uint64_t encoder_outputs_produced = 0;
        uint64_t encoder_inputs_not_accepted = 0;
        uint64_t encoder_input_backpressure_attempts = 0;
        // Counts episodes ending with the async transform's explicit timeout
        // HRESULT; this is not a controller-side five-second wait deadline.
        uint64_t encoder_input_backpressure_timeouts = 0;
        uint64_t encoder_input_backpressure_recoveries = 0;
        uint64_t encoder_input_backpressure_cancellations = 0;
        uint64_t encoder_input_backpressure_failures = 0;
        uint64_t encoder_input_backpressure_max_wait_us = 0;
        uint64_t encoder_input_backpressure_p95_wait_us = 0;
        uint64_t encoder_input_errors = 0;
        uint64_t encoder_inputs_deferred = 0;
        uint64_t encoder_inputs_abandoned = 0;
        uint64_t encoder_inputs_retried = 0;
        uint64_t encoder_timestamp_errors = 0;
        uint64_t encoder_input_preparation_errors = 0;
        uint64_t encoder_output_errors = 0;
        uint64_t encoder_scheduler_errors = 0;
        uint64_t encoder_input_accounting_errors = 0;
        uint64_t encoder_drain_samples = 0;
        uint64_t encoder_drain_ms = 0;
        uint64_t finalize_ms = 0;
        uint64_t diagnostic_log_dropped = 0;
    };

    struct RecordingTimingInfo {
        int64_t clock_anchor_qpc = -1;
        int64_t clock_qpc_frequency = 0;
        int64_t media_origin_session_pts = -1;
        int64_t media_stop_cutoff_pts = -1;
        std::vector<std::pair<int64_t, int64_t>> pause_intervals_qpc;
        std::wstring build_commit;
        std::wstring build_tree;
        std::wstring build_configuration;
        std::wstring encoder_mode;
        std::wstring power_state_at_end;
        PowerStateSnapshot power_snapshot_at_end;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t max_fps = 0;
        uint32_t bitrate_bps = 0;
        bool microphone_enabled = false;
        bool loopback_enabled = false;
    };

    struct TraceCategoryCount {
        std::string name;
        uint64_t expected = 0;
        uint64_t recorded = 0;
        uint64_t dropped = 0;
    };

    static std::wstring path_for_output(const std::wstring& output_path);
    static std::wstring format_start_summary(const StartInfo& info);
    static std::wstring format_stop_summary(const StopInfo& info);

    bool open_for_output(const std::wstring& output_path);
    void write_start(const StartInfo& info);
    void write_stop(const StopInfo& info);
    void write_failure(const std::wstring& reason);
    void write_event(const std::wstring& event);
    bool write_recording_timing_sidecar(const RecordingTimingInfo& info);
    bool write_audio_path_trace_artifact(
        const std::vector<std::string>& records,
        const std::vector<TraceCategoryCount>& category_counts,
        uint32_t* error_code = nullptr) const;
    bool write_incident_trace_artifact(const std::vector<std::string>& records,
                                       uint64_t expected_records,
                                       uint64_t overwritten_records,
                                       uint64_t discarded_records,
                                       uint64_t microphone_overwritten_records,
                                       uint64_t loopback_overwritten_records,
                                       bool first_incident_captured,
                                       uint32_t* error_code = nullptr) const;

    const std::wstring& path() const { return path_; }

private:
    void append_line(const std::wstring& line) const;

    std::wstring path_;
    std::wstring session_id_;
    std::wstring power_state_at_start_;
    PowerStateSnapshot power_snapshot_at_start_{};
    int64_t qpc_frequency_ = 0;
};

} // namespace sr
