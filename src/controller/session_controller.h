#pragma once
// session_controller.h — Wires all engines together; driven by SessionMachine events
// T016: Start initializes all engines, runs capture->preprocess->encode->mux pipeline,
//       Stop finalizes and renames file, Pause/Resume propagates to sync manager.
// T037: TelemetryStore integration for live counter snapshot
// T038: FramePacer for jitter absorption in encode_loop
// T039: Device-lost callback routing
// T042: PowerModeDetector applied at session start

#include <windows.h>
#include <atomic>
#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <functional>
#include <memory>
#include <string>
#include "controller/session_machine.h"
#include "controller/recording_destination.h"
#include "controller/adaptive_encoder_drain_state.h"
#include "controller/recording_outcome.h"
#include "controller/recording_drain_policy.h"
#include "controller/encoder_backpressure_metrics.h"
#include "encoder/encoder_probe.h"
#include "encoder/power_mode.h"      // T042
#include "sync/sync_manager.h"
#include "sync/frame_pacer.h"        // T038
#include "sync/adaptive_frame_pacer.h"
#include "sync/adaptive_sample_coordinator.h"
#include "sync/adaptive_source_retention.h"
#include "audio/adaptive_audio_progression.h"
#include "app/telemetry.h"           // T037
#include "utils/render_frame.h"
#include "utils/bounded_queue.h"
#include "utils/session_diagnostics.h"
#include "utils/latency_histogram.h"
#include "diagnostics/bounded_incident_history.h"
#include "diagnostics/incident_trace.h"
#include "capture/capture_engine.h"  // for FrameQueue typedef
#include "audio/audio_engine.h"     // for AudioQueue typedef
#include "audio/audio_mixer.h"
#include "audio/audio_mixer_loss_policy.h"
#include "streaming/audio_retention_buffer.h"
#include "streaming/mf_aac_encoder.h"
#include "streaming/transcription_job.h"
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
#include "streaming/ffmpeg_flv_sink.h"
#include "streaming/encoded_packet.h"
#include "streaming/audio_retention_buffer.h"
#endif

namespace sr {

// Forward declarations
class CaptureEngine;
class AudioEngine;
class VideoEncoder;
class MuxWriter;
class StorageManager;

// Callback for UI status updates
using StatusCallback = std::function<void(const std::wstring& status)>;
using ErrorCallback  = std::function<void(const std::wstring& error)>;
using WarningCallback = std::function<void(const std::wstring& warning)>;
using StopRequestCallback = std::function<void()>;

class SessionController {
public:
    SessionController();
    ~SessionController();

    // One-time setup; must be called before any Start
    bool initialize(StorageManager* storage,
                    StatusCallback on_status = nullptr,
                    ErrorCallback  on_error  = nullptr,
                    StopRequestCallback on_stop_requested = nullptr,
                    WarningCallback on_warning = nullptr);

    // Start recording — transitions state machine Idle->Recording
    bool start(RecordingDestination destination = RecordingDestination::Local);
    // Non-blocking request used by the UI while cloud transport startup waits
    // for RTMPS. Startup checks the request at stage boundaries and rolls back.
    bool request_startup_cancel() noexcept;

    // Stop recording — transitions Recording/Paused->Stopping->Idle
    bool stop();
    // Last finalized recording result; stop() reports shutdown completion only.
    RecordingOutcome last_recording_outcome() const {
        return last_recording_outcome_.load(std::memory_order_acquire);
    }
    bool wait_for_transcription(std::chrono::milliseconds timeout) const noexcept {
        return transcription_job_.wait_for(timeout);
    }
    void cancel_transcription() noexcept { transcription_job_.cancel(); }
    bool transcription_running() const noexcept { return transcription_job_.is_running(); }
    void set_camera_frame_mailbox(std::shared_ptr<CameraFrameMailbox> mailbox) {
        camera_frame_mailbox_ = std::move(mailbox);
        if (capture_) capture_->set_camera_frame_mailbox(camera_frame_mailbox_);
    }
    ID3D11Device* shared_d3d_device() const noexcept { return probe_.d3d_device.Get(); }
    ID3D11DeviceContext* shared_d3d_context() const noexcept { return probe_.d3d_context.Get(); }
    IMFDXGIDeviceManager* shared_dxgi_device_manager() const noexcept {
        return probe_.dxgi_device_manager.Get();
    }
    bool transcription_retry_available() const noexcept {
        return transcription_job_.retry_available();
    }
    bool retry_transcription() {
        return transcription_job_.retry_last(
            [this](const std::wstring& status) { notify_status(status); });
    }
    void set_automatic_transcription_enabled(bool enabled) noexcept {
        automatic_transcription_setting_.store(enabled, std::memory_order_release);
    }

    // Pause — Recording->Paused
    bool pause();

    // Resume — Paused->Recording
    bool resume();

    // Override encoder profile (fps/bitrate/resolution) — must be called before start()
    void set_encoder_profile(const EncoderProfile& profile, bool high_quality = false) {
        pending_profile_ = profile;
        pending_profile_high_quality_ = high_quality;
        has_pending_profile_ = true;
    }

    // Optional source selection for focused probes; production defaults retain
    // both microphone and loopback capture.
    bool set_audio_sources_enabled(bool microphone, bool loopback) {
        if (!machine_.is_idle()) return false;
        microphone_capture_enabled_ = microphone;
        loopback_capture_enabled_ = loopback;
        return true;
    }

    // Experimental adaptive cadence is opt-in and can only change between sessions.
    bool set_adaptive_recording_enabled(bool enabled) {
        if (!machine_.is_idle()) return false;
        adaptive_recording_enabled_ = enabled;
        return true;
    }

    // Mute/Unmute audio
    void set_muted(bool muted);
    bool is_muted() const;

    // Current state
    SessionState state() const { return machine_.state(); }
    bool is_recording()   const { return machine_.is_recording(); }
    bool is_paused()      const { return machine_.is_paused(); }
    bool state_is_idle()  const { return machine_.is_idle(); }

    // Live stats (safe to read from UI thread)
    uint32_t frames_captured()  const;
    uint32_t frames_dropped()   const;
    uint32_t frames_encoded()   const;
    uint32_t audio_packets_written() const;
    uint32_t active_fps() const;
    EncoderProfile active_encoder_profile() const;

    // T037: Rich telemetry snapshot for debug overlay
    TelemetrySnapshot telemetry_snapshot() const;
    AudioRetentionSnapshot retained_audio_snapshot() const {
        return retained_audio_.snapshot();
    }
    PowerStateSnapshot power_state_snapshot() const { return power_state_monitor_.snapshot(); }

    std::wstring output_path() const {
        return cloud_streaming_active_ ? L"YouTube cloud stream (no local video file)"
                                       : current_output_path_;
    }

private:
    struct StageTimingSnapshot {
        uint64_t samples = 0;
        uint64_t total_us = 0;
        uint64_t max_us = 0;
        uint64_t p50_upper_us = 0;
        uint64_t p95_upper_us = 0;
        uint64_t p99_upper_us = 0;
    };

    struct StageTimingCounters {
        void record(uint64_t duration_us) {
            samples.fetch_add(1, std::memory_order_relaxed);
            total_us.fetch_add(duration_us, std::memory_order_relaxed);
            histogram.record(duration_us);
            uint64_t current_max = max_us.load(std::memory_order_relaxed);
            while (duration_us > current_max &&
                   !max_us.compare_exchange_weak(current_max, duration_us,
                                                 std::memory_order_relaxed)) {}
        }
        StageTimingSnapshot snapshot() const {
            const auto percentiles = histogram.snapshot();
            return { samples.load(std::memory_order_relaxed),
                     total_us.load(std::memory_order_relaxed),
                     max_us.load(std::memory_order_relaxed),
                     percentiles.p50_upper_us,
                     percentiles.p95_upper_us,
                     percentiles.p99_upper_us };
        }
        void reset() {
            samples.store(0, std::memory_order_relaxed);
            total_us.store(0, std::memory_order_relaxed);
            max_us.store(0, std::memory_order_relaxed);
            histogram.reset();
        }
        std::atomic<uint64_t> samples{ 0 };
        std::atomic<uint64_t> total_us{ 0 };
        std::atomic<uint64_t> max_us{ 0 };
        LatencyHistogram histogram;
    };

    enum class DiagnosticsStage : uint32_t {
        Starting,
        WaitingForFrame,
        EncodingVideo,
        MuxingVideo,
        MixingAudio,
        MuxingAudio,
        StoppingDiskMonitor,
        StoppingCapture,
        StoppingMicrophone,
        StoppingLoopback,
        JoiningEncodeThread,
        FlushingEncoder,
        FinalizingMp4,
        Complete
    };

    // Encode/mux pipeline — runs on encode_thread_
    void encode_loop();
    void encode_adaptive_loop();
    static const wchar_t* diagnostics_stage_label(DiagnosticsStage stage);
    void start_diagnostics_monitor();
    void stop_diagnostics_monitor();
    void diagnostics_monitor_loop();
    void rollback_startup(const wchar_t* reason);
    void apply_power_state_change();
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    bool write_encoded_video_destination(IMFSample* sample, int64_t fallback_pts_100ns);
#endif

    // Shared state
    SessionMachine  machine_;
    SyncManager     sync_;
    ProbeResult     probe_;
    FixedFramePacer pacer_;      // M4: one authoritative fixed-FPS output clock
    TelemetryStore  telemetry_;  // T037: live counters
    PowerStateMonitor power_state_monitor_;
    std::atomic<uint64_t> applied_power_snapshot_version_{ 0 };
    PowerStateSnapshot applied_power_snapshot_{};
    PowerStateSnapshot power_snapshot_at_stop_{};
    bool            active_high_quality_ = false;
    bool            mf_initialized_ = false;
    bool            microphone_capture_enabled_ = true;
    bool            loopback_capture_enabled_ = true;
    bool            adaptive_recording_enabled_ = false;
    std::atomic<bool> adaptive_resume_requested_{ false };
    AdaptiveEncoderDrainState adaptive_encoder_drain_state_;
    RecordingStopBoundary recording_stop_boundary_;

    // Engines
    std::unique_ptr<CaptureEngine> capture_;
    std::shared_ptr<CameraFrameMailbox> camera_frame_mailbox_;
    std::unique_ptr<AudioEngine>   audio_;           // microphone
    std::unique_ptr<AudioEngine>   loopback_audio_;  // system/desktop audio
    std::unique_ptr<VideoEncoder>  encoder_;
    std::unique_ptr<MuxWriter>     muxer_;
    bool cloud_streaming_active_ = false;
    bool local_recording_active_ = true;
    bool cloud_output_failed_ = false;
    bool local_output_failed_ = false;
    bool automatic_transcription_enabled_ = false;
    std::atomic<bool> automatic_transcription_setting_{false};
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    std::unique_ptr<FfmpegFlvSink> streaming_sink_;
    std::mutex streaming_startup_mutex_;
    FfmpegFlvSink* streaming_sink_startup_target_ = nullptr;
    EncodedTrackFormat streaming_video_format_{};
    EncodedTrackFormat streaming_audio_format_{};
    std::atomic<uint64_t> streaming_video_sequence_{0};
    std::atomic<uint64_t> streaming_video_packets_{0};
    std::atomic<uint64_t> streaming_audio_packets_{0};
#endif
    // A shared AAC sidecar is retained for post-recording transcription in
    // local and cloud sessions. Retention is byte-bounded and never evicts a
    // prefix silently.
    AudioRetentionBuffer retained_audio_{256U * 1024U * 1024U};
    EncodedTrackFormat retained_audio_format_{};
    TranscriptionJob transcription_job_;
    std::filesystem::path retained_audio_path_;
    std::atomic<bool> startup_in_progress_{false};
    std::atomic<bool> startup_cancel_requested_{false};
    StorageManager*                storage_ = nullptr;

    // Queues shared between capture/audio producers and encode consumer
    std::shared_ptr<PipelineWakeSignal> pipeline_wake_ = std::make_shared<PipelineWakeSignal>();
    std::unique_ptr<FrameQueue> frame_queue_;
    std::unique_ptr<AudioQueue> audio_queue_;      // microphone
    std::unique_ptr<AudioQueue> loopback_queue_;   // system audio

    // Encode thread
    std::thread       encode_thread_;
    std::atomic<bool> encode_running_{ false };
    std::atomic<bool> pacer_reset_requested_{ false };
    std::atomic<bool> media_timeline_started_{ false };
    std::atomic<int64_t> recording_request_qpc_{ 0 };
    std::atomic<uint64_t> scheduled_video_frames_{ 0 };
    std::atomic<int64_t> first_scheduled_video_pts_{ -1 };
    std::atomic<int64_t> last_scheduled_video_pts_{ -1 };
    EncoderBackpressureMetrics encoder_backpressure_metrics_;
    std::atomic<uint64_t> video_unsubmitted_frames_{ 0 };

    // Low-frequency independent heartbeat keeps recording/stop diagnostics
    // useful even if the capture or encode thread stalls.
    std::thread diagnostics_thread_;
    std::atomic<bool> diagnostics_monitor_running_{ false };
    std::atomic<DiagnosticsStage> diagnostics_stage_{ DiagnosticsStage::Starting };
    std::mutex diagnostics_wait_mutex_;
    std::condition_variable diagnostics_wait_cv_;
    std::chrono::steady_clock::time_point diagnostics_started_{};

    // Counters (legacy — kept for backwards-compat; TelemetryStore is canonical)
    std::atomic<uint32_t> frames_encoded_{ 0 };
    std::atomic<uint32_t> video_write_failures_{ 0 };
    std::atomic<uint32_t> audio_write_failures_{ 0 };
    std::atomic<uint32_t> audio_source_start_failures_{ 0 };
    AudioMixerStats audio_mixer_stats_{}; // written by encode worker; read after join
    std::array<AudioMixerLossPolicy, 2> audio_mixer_loss_policies_{};
    RecordingDrainPolicy recording_drain_policy_;
    std::atomic<bool> stopping_from_pause_{ false };
    std::atomic<uint32_t> pipeline_stall_events_{ 0 };
    std::atomic<RecordingOutcome> last_recording_outcome_{ RecordingOutcome::NotRun };
    std::atomic<uint32_t> audio_written_ { 0 };
    uint64_t diagnostic_log_dropped_at_start_ = 0;
    StageTimingCounters video_encode_timing_;
    StageTimingCounters video_mux_timing_;
    StageTimingCounters audio_mux_timing_;

    // DXGI process usage/budget snapshots, refreshed by the independent
    // diagnostics monitor so encoder stalls do not stop memory sampling.
    std::atomic<bool> gpu_memory_sample_available_{ false };
    std::atomic<uint64_t> gpu_memory_sample_tick_ms_{ 0 };
    std::atomic<uint64_t> gpu_local_usage_bytes_{ 0 };
    std::atomic<uint64_t> gpu_local_budget_bytes_{ 0 };
    std::atomic<uint64_t> gpu_nonlocal_usage_bytes_{ 0 };
    std::atomic<uint64_t> gpu_nonlocal_budget_bytes_{ 0 };

    // Output path for current recording
    std::wstring current_output_path_;
    std::wstring current_partial_path_;
    SessionDiagnostics diagnostics_;
    BoundedIncidentHistory<ControllerIncidentEvent, 256> incident_history_;

    // Optional encoder profile override (set via set_encoder_profile before start)
    EncoderProfile pending_profile_;
    bool           pending_profile_high_quality_ = false;
    bool           has_pending_profile_ = false;

    // Callbacks
    StatusCallback on_status_;
    ErrorCallback  on_error_;
    StopRequestCallback on_stop_requested_;
    WarningCallback on_warning_;

    void notify_status(const std::wstring& msg);
    void notify_error (const std::wstring& msg);
    void notify_warning(const std::wstring& msg);
    void report_recording_loss(const wchar_t* stage, const std::wstring& detail = {});
};

} // namespace sr
