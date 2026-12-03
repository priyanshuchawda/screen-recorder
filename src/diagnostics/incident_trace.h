#pragma once

#include <cstdint>

namespace sr {

enum class ControllerIncidentEventKind : uint32_t {
    Iteration = 1,
    Wait = 2,
    MissedDeadline = 3,
    PowerApplied = 4,
    StageBoundary = 5
};

struct ControllerIncidentEvent {
    ControllerIncidentEventKind kind = ControllerIncidentEventKind::Wait;
    int64_t qpc_ticks = 0;
    int64_t qpc_frequency = 0;
    int64_t requested_deadline_qpc = 0;
    int64_t iteration_start_qpc = 0;
    int64_t wait_entry_qpc = 0;
    int64_t wait_return_qpc = 0;
    uint64_t missed_slots = 0;
    uint64_t lateness_qpc_ticks = 0;
    uint64_t encoder_pending_inputs = 0;
    uint64_t power_snapshot_version = 0;
    uint64_t capture_frames_captured = 0;
    uint64_t microphone_packets_observed = 0;
    uint64_t loopback_packets_observed = 0;
    uint64_t capture_notifications = 0;
    uint64_t microphone_audio_notifications = 0;
    uint64_t loopback_audio_notifications = 0;
    uint64_t encoder_output_notifications = 0;
    uint64_t encoder_capacity_notifications = 0;
    uint32_t controller_thread_id = 0;
    uint32_t capture_queue_depth = 0;
    uint32_t microphone_queue_depth = 0;
    uint32_t loopback_queue_depth = 0;
    uint32_t encoder_capacity_available = 0;
    uint32_t wait_result = 0;
    uint32_t wait_error = 0;
    uint32_t wait_flags = 0;
    uint32_t timer_create_error = 0;
    uint32_t notification_event_create_error = 0;
    uint32_t fallback_error = 0;
    uint32_t notification_signal_error = 0;
    uint32_t timer_cancel_error = 0;
    uint32_t stage = 0;
};

enum class AudioIncidentSource : uint32_t {
    Microphone = 1,
    Loopback = 2
};

struct AudioDiscontinuityEvent {
    int64_t arrival_qpc_ticks = 0;
    int64_t qpc_frequency = 0;
    int64_t device_qpc_100ns = 0;
    int64_t mapped_session_pts_100ns = -1;
    int64_t estimated_gap_100ns = 0;
    uint64_t device_position = 0;
    uint32_t source = 0;
    uint32_t flags = 0;
    uint32_t packet_frames = 0;
    uint32_t sample_rate = 0;
    uint32_t timestamp_valid = 0;
    uint32_t timestamp_mapped = 0;
    uint32_t thread_id = 0;
};

} // namespace sr
