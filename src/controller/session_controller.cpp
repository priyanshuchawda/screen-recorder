// session_controller.cpp — Wires all engines together into the recording pipeline
// T016: Start -> init engines -> run capture->encode->mux loop -> Stop -> finalize

#include "controller/session_controller.h"
#include "controller/recording_drain_policy.h"
#include "controller/audio_write_schedule.h"
#include "controller/recording_outcome.h"
#include "capture/capture_engine.h"
#include "audio/audio_engine.h"
#include "audio/audio_mixer.h"
#include "audio/audio_mixer_loss_policy.h"
#include "audio/audio_source_health.h"
#include "encoder/video_encoder.h"
#include "storage/mux_writer.h"
#include "storage/storage_manager.h"
#include "utils/logging.h"
#include "utils/hardware_inventory.h"
#include "build_info.h"
#include "utils/qpc_clock.h"
#include "audio/audio_sample_factory.h"
#include "utils/resource_metrics.h"
#include "streaming/mf_aac_encoder.h"
#include "streaming/aac_adts_writer.h"
#include "streaming/transcription_job.h"
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
#include "streaming/mf_h264_packetizer.h"
#endif

#include <mfapi.h>
#include <thread>
#include <chrono>
#include <algorithm>
#include <array>
#include <limits>
#include <system_error>
#include <memory>
#include <dxgi1_4.h>
#include <psapi.h>
#include <cstring>

namespace sr {

namespace {

bool automatic_transcription_requested() {
    wchar_t value[8]{};
    const DWORD length = GetEnvironmentVariableW(L"SR_AUTO_TRANSCRIBE", value,
                                                  static_cast<DWORD>(std::size(value)));
    return length == 1 && value[0] == L'1';
}

#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
std::string consume_stream_url_from_environment(bool& requested) {
    constexpr wchar_t kVariable[] = L"SR_YOUTUBE_RTMPS_URL";
    wchar_t value[4096]{};
    const DWORD length = GetEnvironmentVariableW(kVariable, value,
                                                 static_cast<DWORD>(std::size(value)));
    requested = length != 0;
    if (!requested) return {};
    SetEnvironmentVariableW(kVariable, nullptr);
    if (length >= std::size(value)) return {};
    const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value,
        static_cast<int>(length), nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) {
        SecureZeroMemory(value, sizeof(value));
        return {};
    }
    std::string url(static_cast<size_t>(bytes), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value,
        static_cast<int>(length), url.data(), bytes, nullptr, nullptr) != bytes) {
        SecureZeroMemory(value, sizeof(value));
        SecureZeroMemory(url.data(), url.size());
        return {};
    }
    SecureZeroMemory(value, sizeof(value));
    return url;
}

bool probe_streaming_aac_format(EncodedTrackFormat& format, std::string& error) {
    bool initialized = false;
    try {
        std::thread probe([&] {
            const HRESULT apartment_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (FAILED(apartment_hr)) {
                error = "Could not initialize COM for AAC format validation";
                return;
            }
            {
                MfAacEncoder encoder;
                initialized = encoder.initialize(48'000, 2, 128'000, &error);
                if (initialized) format = encoder.format();
            }
            CoUninitialize();
        });
        probe.join();
    } catch (const std::system_error&) {
        error = "Could not create the AAC format validation thread";
        return false;
    }
    return initialized && format.is_valid();
}
#endif

const wchar_t* encoder_mode_label(EncoderMode mode) {
    switch (mode) {
        case EncoderMode::HardwareMFT: return L"HW";
        case EncoderMode::SoftwareMFT: return L"SW";
        case EncoderMode::SoftwareMFT720p: return L"SW 720p";
        default: return L"?";
    }
}

const wchar_t* capture_stage_label(CaptureEngine::FrameCallbackStage stage) {
    switch (stage) {
        case CaptureEngine::FrameCallbackStage::Idle: return L"idle";
        case CaptureEngine::FrameCallbackStage::GetFrame: return L"get_frame";
        case CaptureEngine::FrameCallbackStage::ReadFrameMetadata: return L"frame_metadata";
        case CaptureEngine::FrameCallbackStage::ReadSurface: return L"frame_surface";
        case CaptureEngine::FrameCallbackStage::ConvertGpu: return L"video_processor_gpu";
        case CaptureEngine::FrameCallbackStage::QueueFrame: return L"queue_frame";
        default: return L"unknown";
    }
}

uint64_t filetime_value_100ns(const FILETIME& value) {
    ULARGE_INTEGER combined{};
    combined.LowPart = value.dwLowDateTime;
    combined.HighPart = value.dwHighDateTime;
    return combined.QuadPart;
}

bool process_cpu_time_100ns(uint64_t& cpu_time) {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
        return false;
    }
    cpu_time = filetime_value_100ns(kernel) + filetime_value_100ns(user);
    return true;
}

const wchar_t* power_source_label(BYTE ac_line_status) {
    if (ac_line_status == 1) return L"AC";
    if (ac_line_status == 0) return L"battery";
    return L"unknown";
}

const wchar_t* battery_state_label(BYTE battery_flag) {
    if (battery_flag == 255) return L"unknown";
    if ((battery_flag & 128) != 0) return L"no_battery";
    if ((battery_flag & 8) != 0) return L"charging";
    return L"discharging";
}

} // namespace

#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
bool SessionController::write_encoded_video_destination(IMFSample* sample,
                                                        int64_t fallback_pts_100ns) {
    bool local_ok = false;
    if (local_recording_active_ && !local_output_failed_) {
        local_ok = muxer_->write_video(sample);
        if (!local_ok) {
            local_output_failed_ = true;
            diagnostics_.write_event(L"event=output_failure destination=local track=video");
            if (cloud_streaming_active_)
                notify_warning(L"Local MP4 output failed. YouTube streaming is continuing.");
        }
    }
    if (!cloud_streaming_active_) return local_ok;
    if (cloud_output_failed_) return local_recording_active_ && local_ok;
    if (!streaming_sink_ || !sample) {
        cloud_output_failed_ = true;
        return local_recording_active_ ? local_ok : false;
    }
    const int64_t fallback_duration = 10'000'000LL /
        static_cast<int64_t>((std::max)(1u, encoder_->output_fps()));
    EncodedPacket packet{};
    std::string error;
    if (!packetize_mf_h264_sample(sample, streaming_video_format_,
            MfH264SampleFraming::AnnexB, fallback_pts_100ns, fallback_duration,
            streaming_video_sequence_.fetch_add(1, std::memory_order_relaxed),
            packet, &error)) {
        SR_LOG_ERROR(L"Could not packetize encoded H.264 sample: %S", error.c_str());
        cloud_output_failed_ = true;
        return local_recording_active_ ? local_ok : false;
    }
    const auto result = streaming_sink_->submit(packet);
    if (result != EncodedSinkResult::Accepted) {
        const std::string sink_error = streaming_sink_->last_error();
        if (!sink_error.empty())
            SR_LOG_ERROR(L"YouTube stream sink failed: %S", sink_error.c_str());
        else
            SR_LOG_ERROR(L"YouTube stream queue reached its bounded backpressure limit");
        cloud_output_failed_ = true;
        if (local_recording_active_) {
            notify_warning(L"YouTube output failed. The local recording is continuing.");
            return local_ok;
        }
        return false;
    }
    streaming_video_packets_.fetch_add(1, std::memory_order_relaxed);
    return true;
}
#endif

SessionController::SessionController()
    : capture_(std::make_unique<CaptureEngine>())
    , audio_  (std::make_unique<AudioEngine>())
    , loopback_audio_(std::make_unique<AudioEngine>())
    , encoder_(std::make_unique<VideoEncoder>())
    , muxer_  (std::make_unique<MuxWriter>())
    , frame_queue_(std::make_unique<FrameQueue>())
    , audio_queue_(std::make_unique<AudioQueue>())
    , loopback_queue_(std::make_unique<AudioQueue>())
{
    frame_queue_->set_wake_signal(pipeline_wake_, PipelineWakeSource::CaptureFrame);
    audio_queue_->set_wake_signal(pipeline_wake_, PipelineWakeSource::MicrophoneAudio);
    loopback_queue_->set_wake_signal(pipeline_wake_, PipelineWakeSource::LoopbackAudio);
    encoder_->set_pipeline_wake_signal(pipeline_wake_);
    const auto wake = pipeline_wake_;
    const auto wake_audio_policy = [wake] { wake->notify(PipelineWakeSource::Lifecycle); };
    audio_->set_device_invalid_callback(wake_audio_policy);
    audio_->set_capture_failure_callback(wake_audio_policy);
    loopback_audio_->set_device_invalid_callback(wake_audio_policy);
    loopback_audio_->set_capture_failure_callback(wake_audio_policy);
}

SessionController::~SessionController() {
    transcription_job_.shutdown();
    stop_diagnostics_monitor();
    if (!machine_.is_idle()) {
        encode_running_.store(false, std::memory_order_release);
        pipeline_wake_->notify(PipelineWakeSource::Lifecycle);
        capture_->stop();
        audio_->shutdown();
        loopback_audio_->shutdown();
        if (encode_thread_.joinable()) encode_thread_.join();
        encoder_->shutdown();
        muxer_->abort();
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
        if (streaming_sink_) streaming_sink_->abort();
#endif
    } else {
        capture_->stop();
        audio_->shutdown();
        loopback_audio_->shutdown();
        encoder_->shutdown();
        muxer_->abort();
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
        if (streaming_sink_) streaming_sink_->abort();
#endif
    }
    const auto surface_pool_after_encoder_shutdown = capture_->nv12_surface_pool_snapshot();
    diagnostics_.write_event(L"event=surface_pool_after_controller_loop_and_encoder_shutdown leased=" +
        std::to_wstring(surface_pool_after_encoder_shutdown.leased) +
        L" high_water=" + std::to_wstring(surface_pool_after_encoder_shutdown.leased_high_water) +
        L" capacity=" + std::to_wstring(surface_pool_after_encoder_shutdown.capacity) +
        L" active=" + std::to_wstring(surface_pool_after_encoder_shutdown.active ? 1 : 0));
    if (mf_initialized_) {
        probe_.dxgi_device_manager.Reset();
        MFShutdown();
        mf_initialized_ = false;
    }
    power_state_monitor_.stop();
}

void SessionController::rollback_startup(const wchar_t* reason) {
    // Claim the stopping transition before touching shared engines. This keeps
    // a concurrent disk-space auto-stop from tearing down the same resources.
    if (machine_.is_recording() || machine_.is_paused()) {
        if (!machine_.transition(SessionEvent::Stop)) return;
    } else if (machine_.is_stopping()) {
        return;
    }

    diagnostics_.write_failure(reason ? reason : L"recording_start_failed");
    diagnostics_.write_event(L"event=startup_rollback state=begin");
    diagnostics_stage_.store(DiagnosticsStage::StoppingCapture, std::memory_order_relaxed);

    if (storage_) storage_->stopDiskSpacePolling();
    capture_->stop();
    audio_->shutdown();
    loopback_audio_->shutdown();
    encode_running_.store(false, std::memory_order_release);
    pipeline_wake_->notify(PipelineWakeSource::Lifecycle);
    if (encode_thread_.joinable()) encode_thread_.join();
    encoder_->shutdown();
    muxer_->abort(); // Keep any partial file; never relabel an unvalidated startup output.
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    {
        std::lock_guard lock(streaming_startup_mutex_);
        streaming_sink_startup_target_ = nullptr;
    }
    if (streaming_sink_) streaming_sink_->abort();
#endif

    while (frame_queue_ && frame_queue_->try_pop()) {}
    while (audio_queue_ && audio_queue_->try_pop()) {}
    while (loopback_queue_ && loopback_queue_->try_pop()) {}

    stop_diagnostics_monitor();
    diagnostics_.write_event(L"event=startup_rollback state=complete");
    flush_persistent_log(std::chrono::seconds(2));
    clear_persistent_log_path();
    last_recording_outcome_.store(RecordingOutcome::FailedPartialKept,
                                  std::memory_order_release);
    if (machine_.is_stopping()) machine_.transition(SessionEvent::Finalized);
    encode_running_.store(false, std::memory_order_release);
    pipeline_wake_->notify(PipelineWakeSource::Lifecycle);
    stopping_from_pause_.store(false, std::memory_order_release);
    notify_status(L"Idle");
}

const wchar_t* SessionController::diagnostics_stage_label(DiagnosticsStage stage) {
    switch (stage) {
        case DiagnosticsStage::Starting: return L"starting";
        case DiagnosticsStage::WaitingForFrame: return L"waiting_for_frame";
        case DiagnosticsStage::EncodingVideo: return L"video_encode";
        case DiagnosticsStage::MuxingVideo: return L"video_mux_write";
        case DiagnosticsStage::MixingAudio: return L"audio_mix";
        case DiagnosticsStage::MuxingAudio: return L"audio_mux_write";
        case DiagnosticsStage::StoppingDiskMonitor: return L"stop_disk_monitor";
        case DiagnosticsStage::StoppingCapture: return L"stop_capture";
        case DiagnosticsStage::StoppingMicrophone: return L"stop_microphone";
        case DiagnosticsStage::StoppingLoopback: return L"stop_loopback";
        case DiagnosticsStage::JoiningEncodeThread: return L"join_encode_thread";
        case DiagnosticsStage::FlushingEncoder: return L"encoder_flush";
        case DiagnosticsStage::FinalizingMp4: return L"finalize_mp4";
        case DiagnosticsStage::Complete: return L"complete";
        default: return L"unknown";
    }
}

bool SessionController::initialize(StorageManager* storage,
                                    StatusCallback on_status,
                                    ErrorCallback  on_error,
                                    StopRequestCallback on_stop_requested,
                                    WarningCallback on_warning)
{
    storage_   = storage;
    on_status_ = std::move(on_status);
    on_error_  = std::move(on_error);
    on_stop_requested_ = std::move(on_stop_requested);
    on_warning_ = std::move(on_warning);

    if (!power_state_monitor_.start([this]() {
            pipeline_wake_->notify(PipelineWakeSource::Lifecycle);
        })) {
        SR_LOG_WARN(L"Power notification monitor unavailable; power state remains unknown until reconciliation");
        (void)power_state_monitor_.reconcile_now(PowerObservationProvenance::Startup);
    }

    // Initialize Media Foundation once per controller lifetime. Balance the
    // startup reference in the destructor, including probe-failure paths.
    if (!mf_initialized_) {
        const HRESULT hr = MFStartup(MF_VERSION);
        if (FAILED(hr)) {
            SR_LOG_ERROR(L"MFStartup failed: 0x%08X", hr);
            return false;
        }
        mf_initialized_ = true;
    }

    // Probe D3D11 + HW encoder
    if (!EncoderProbe::run(probe_)) {
        notify_error(L"D3D11 initialization failed");
        probe_.dxgi_device_manager.Reset();
        MFShutdown();
        mf_initialized_ = false;
        return false;
    }

    SR_LOG_INFO(L"SessionController initialized. Adapter: %s, HW encoder: %s",
        probe_.adapter_name.c_str(),
        probe_.hw_encoder_available ? probe_.encoder_name.c_str() : L"not available"
    );
    return true;
}

bool SessionController::start(RecordingDestination destination) {
    bool expected_not_starting = false;
    if (!startup_in_progress_.compare_exchange_strong(expected_not_starting, true,
                                                       std::memory_order_acq_rel)) {
        return false;
    }
    struct StartupActivityReset {
        std::atomic<bool>& active;
        std::atomic<bool>& cancellation;
        ~StartupActivityReset() {
            active.store(false, std::memory_order_release);
            cancellation.store(false, std::memory_order_release);
        }
    } startup_activity_reset{startup_in_progress_, startup_cancel_requested_};

    // Join any completed prior-session monitor before allowing a new session.
    if (machine_.is_idle()) stop_diagnostics_monitor();
    if (!machine_.transition(SessionEvent::Start)) return false;
    bool startup_committed = false;
    const auto rollback_on_exception = [this, &startup_committed](SessionController*) noexcept {
        if (startup_committed || machine_.is_idle()) return;
        try {
            rollback_startup(L"recording_startup_exception");
        } catch (...) {
            // Preserve the original exception if rollback itself encounters a failure.
        }
    };
    std::unique_ptr<SessionController, decltype(rollback_on_exception)> startup_guard(
        this, rollback_on_exception);
    const auto cancel_startup_if_requested = [this] {
        if (!startup_cancel_requested_.load(std::memory_order_acquire)) return false;
        notify_status(L"Startup cancelled");
        rollback_startup(L"startup_cancelled_by_user");
        return true;
    };
    if (cancel_startup_if_requested()) return false;
    LARGE_INTEGER recording_request{};
    QueryPerformanceCounter(&recording_request);
    recording_request_qpc_.store(recording_request.QuadPart, std::memory_order_release);
    last_recording_outcome_.store(RecordingOutcome::NotRun, std::memory_order_release);
    pipeline_stall_events_.store(0, std::memory_order_relaxed);
    media_timeline_started_.store(false, std::memory_order_release);
    adaptive_resume_requested_.store(false, std::memory_order_release);
    adaptive_encoder_drain_state_.reset();
    recording_stop_boundary_.reset();
    automatic_transcription_enabled_ =
        automatic_transcription_setting_.load(std::memory_order_acquire) ||
        automatic_transcription_requested();
    if (automatic_transcription_enabled_ && adaptive_recording_enabled_) {
        automatic_transcription_enabled_ = false;
        notify_status(L"Automatic transcription is disabled for experimental adaptive recordings.");
    }
    retained_audio_.clear();
    retained_audio_format_ = {};

    diagnostics_stage_.store(DiagnosticsStage::Starting, std::memory_order_relaxed);

    notify_status(L"Starting...");

#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    {
        std::lock_guard lock(streaming_startup_mutex_);
        streaming_sink_startup_target_ = nullptr;
    }
    streaming_sink_.reset();
    cloud_streaming_active_ = false;
    local_recording_active_ = should_start_local_output(destination);
    cloud_output_failed_ = false;
    local_output_failed_ = false;
    streaming_video_format_ = {};
    streaming_audio_format_ = {};
    streaming_video_sequence_.store(0, std::memory_order_relaxed);
    streaming_video_packets_.store(0, std::memory_order_relaxed);
    streaming_audio_packets_.store(0, std::memory_order_relaxed);
    bool stream_configuration_present = false;
    std::string stream_url = consume_stream_url_from_environment(stream_configuration_present);
    cloud_streaming_active_ = should_start_cloud_output(destination,
                                                         stream_configuration_present);
    if ((destination == RecordingDestination::YouTube || destination == RecordingDestination::Both) && !stream_configuration_present) {
        notify_error(L"YouTube destination is selected, but no RTMPS URL is configured. Start the manual test launcher and try again.");
        rollback_startup(L"youtube_configuration_missing");
        return false;
    }
    if (destination == RecordingDestination::Local && !stream_url.empty()) {
        SecureZeroMemory(stream_url.data(), stream_url.size());
        stream_url.clear();
    }
    if (cloud_streaming_active_ && stream_url.empty()) {
        notify_error(L"YouTube stream configuration is invalid. Set SR_YOUTUBE_RTMPS_URL in this process and start again.");
        rollback_startup(L"youtube_stream_url_invalid");
        return false;
    }
    if (cloud_streaming_active_ && stream_url.rfind("rtmps://", 0) != 0) {
        SecureZeroMemory(stream_url.data(), stream_url.size());
        notify_error(L"The manual YouTube destination must use an rtmps:// URL.");
        rollback_startup(L"youtube_rtmps_required");
        return false;
    }
    if (cloud_streaming_active_ && adaptive_recording_enabled_) {
        SecureZeroMemory(stream_url.data(), stream_url.size());
        notify_error(L"YouTube streaming currently requires fixed frame cadence. Disable experimental adaptive cadence and retry.");
        rollback_startup(L"youtube_adaptive_cadence_unsupported");
        return false;
    }
    if (cloud_streaming_active_) {
        streaming_sink_ = std::make_unique<FfmpegFlvSink>(std::move(stream_url));
        std::lock_guard lock(streaming_startup_mutex_);
        streaming_sink_startup_target_ = streaming_sink_.get();
    }
    if (cancel_startup_if_requested()) return false;
#else
    if (destination != RecordingDestination::Local) {
        notify_error(L"YouTube streaming is not available in this build. No recording was started.");
        rollback_startup(L"youtube_streaming_not_built");
        return false;
    }
#endif

    // ---------------------------------------------------------------
    // Determine output paths
    // generateFilename() returns the .partial.mp4 path
    // ---------------------------------------------------------------
    if (local_recording_active_) {
        current_partial_path_ = storage_ ? storage_->generateFilename() : L"ScreenRec.partial.mp4";
        current_output_path_  = StorageManager::partialToFinal(current_partial_path_);
    } else {
        current_partial_path_.clear();
        current_output_path_.clear();
    }
    retained_audio_path_.clear();
    if (automatic_transcription_enabled_ && storage_) {
        std::wstring base_path = local_recording_active_
            ? current_output_path_ : StorageManager::partialToFinal(storage_->generateFilename());
        if (!base_path.empty()) {
            retained_audio_path_ = base_path;
            retained_audio_path_.replace_extension(L".asr.aac");
        }
    }
    diagnostic_log_dropped_at_start_ = persistent_log_dropped_count();
    incident_history_.clear();
    wchar_t incident_trace_setting[8]{};
    const DWORD incident_trace_setting_length = GetEnvironmentVariableW(
        L"SR_RECORDING_INCIDENT_TRACE", incident_trace_setting,
        static_cast<DWORD>(std::size(incident_trace_setting)));
    const bool incident_trace_enabled = incident_trace_setting_length == 1 &&
                                        incident_trace_setting[0] == L'1';
    incident_history_.set_enabled(incident_trace_enabled);
    if (local_recording_active_ && diagnostics_.open_for_output(current_output_path_)) {
        SR_LOG_INFO(L"Diagnostics log -> %s", diagnostics_.path().c_str());
    } else if (local_recording_active_) {
        SR_LOG_WARN(L"Diagnostics log could not be opened for: %s", current_output_path_.c_str());
    }

    const auto power_at_start = power_state_monitor_.reconcile_now(
        PowerObservationProvenance::Startup);
    applied_power_snapshot_version_.store(power_at_start.version, std::memory_order_release);
    applied_power_snapshot_ = power_at_start;
    power_snapshot_at_stop_ = {};
    (void)power_state_monitor_.take_transition_snapshots();

    // ---------------------------------------------------------------
    // Anchor sync clock
    // ---------------------------------------------------------------
    sync_.start();
    capture_->set_sync_manager(&sync_);
    audio_->set_sync_manager(&sync_);
    loopback_audio_->set_sync_manager(&sync_);

    // ---------------------------------------------------------------
    // Resolve requested recording profile before capture initialization.
    // This lets capture allocate only the texture size the active profile needs.
    // ---------------------------------------------------------------
    EncoderProfile enc_prof;
    bool high_quality_profile = false;
    if (has_pending_profile_) {
        enc_prof = pending_profile_;
        high_quality_profile = pending_profile_high_quality_;
        SR_LOG_INFO(L"Using custom encoder profile: %ufps, %u bps, %ux%u, high_quality=%s",
                    enc_prof.fps, enc_prof.bitrate_bps,
                    enc_prof.width, enc_prof.height,
                    high_quality_profile ? L"on" : L"off");
    } else {
        enc_prof.fps         = 30;
        enc_prof.bitrate_bps = 4'000'000;
        enc_prof.width       = kEfficiencyRecordingResolution.width;
        enc_prof.height      = kEfficiencyRecordingResolution.height;
    }

    // Preserve the legacy battery clamp only for a confirmed battery state.
    // Unknown observations are recorded as unknown and preserve user quality.
    const EncoderProfile requested_profile = enc_prof;
    enc_prof = RecordingPowerPolicy::apply_startup_profile(
        enc_prof, power_at_start.source, high_quality_profile);
    active_high_quality_ = high_quality_profile;

    // ---------------------------------------------------------------
    // Initialize CaptureEngine
    // ---------------------------------------------------------------
    capture_->set_camera_frame_mailbox(camera_frame_mailbox_);
    if (!capture_->initialize(probe_.d3d_device.Get(),
                               probe_.d3d_context.Get(),
                               frame_queue_.get(),
                               {enc_prof.width, enc_prof.height},
                               enc_prof.fps))
    {
        notify_error(L"Capture engine initialization failed");
        rollback_startup(L"capture_engine_initialization_failed");
        return false;
    }
    if (cancel_startup_if_requested()) return false;
    capture_->set_sync_anchor_100ns(sync_.anchor_100ns());

    // ---------------------------------------------------------------
    // Initialize AudioEngine (microphone)
    // ---------------------------------------------------------------
    const bool microphone_initialized = !microphone_capture_enabled_ ||
        audio_->initialize(audio_queue_.get(), AudioCaptureMode::Microphone);
    if (!microphone_initialized) {
        notify_error(L"Microphone audio init failed (no microphone?)");
        SR_LOG_WARN(L"Continuing without microphone audio");
    } else if (microphone_capture_enabled_) {
        audio_->set_sync_anchor_100ns(sync_.anchor_100ns());
    }

    // ---------------------------------------------------------------
    // Initialize Loopback AudioEngine (system/desktop audio)
    // ---------------------------------------------------------------
    const bool loopback_initialized = !loopback_capture_enabled_ ||
        loopback_audio_->initialize(loopback_queue_.get(), AudioCaptureMode::Loopback);
    if (!loopback_initialized) {
        notify_error(L"System audio loopback init failed");
        SR_LOG_WARN(L"Continuing without system audio capture");
    } else if (loopback_capture_enabled_) {
        loopback_audio_->set_sync_anchor_100ns(sync_.anchor_100ns());
    }

    // ---------------------------------------------------------------
    // Initialize VideoEncoder with the actual capture output dimensions.
    // ---------------------------------------------------------------
    enc_prof.width  = capture_->width()  ? capture_->width()  : 1920;
    enc_prof.height = capture_->height() ? capture_->height() : 1080;

    VideoEncoderInitOptions encoder_options{};
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    encoder_options.require_hardware = cloud_streaming_active_;
    if (cloud_streaming_active_)
        encoder_options.gop_frames = (std::max)(1u, enc_prof.fps) * 2u;
#endif
    if (!encoder_->initialize(enc_prof,
                               probe_.dxgi_device_manager.Get(),
                               probe_.d3d_device.Get(),
                               probe_.d3d_context.Get(),
                               encoder_options))
    {
        notify_error(L"Video encoder initialization failed");
        rollback_startup(L"video_encoder_initialization_failed");
        return false;
    }
    if (cancel_startup_if_requested()) return false;
    if (adaptive_recording_enabled_ && !encoder_->supports_adaptive_submission()) {
        notify_error(L"Adaptive recording requires the asynchronous hardware encoder; no recording was started.");
        rollback_startup(L"adaptive_encoder_identity_unavailable");
        return false;
    }

#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    if (cloud_streaming_active_) {
        if (encoder_->mode() != EncoderMode::HardwareMFT) {
            notify_error(L"YouTube cloud-only streaming requires the hardware H.264 encoder; software fallback was not started.");
            rollback_startup(L"youtube_hardware_encoder_required");
            return false;
        }
        const auto sequence_header = encoder_->output_h264_sequence_header();
        if (!make_h264_avcc_format(sequence_header, encoder_->output_width(),
                encoder_->output_height(), encoder_->output_fps(), 1,
                streaming_video_format_)) {
            SecureZeroMemory(stream_url.data(), stream_url.size());
            notify_error(L"The hardware encoder did not provide a usable H.264 SPS/PPS sequence header.");
            rollback_startup(L"youtube_h264_configuration_unavailable");
            return false;
        }
        std::string aac_probe_error;
        if (!probe_streaming_aac_format(streaming_audio_format_, aac_probe_error)) {
            notify_error(L"Could not validate the Media Foundation AAC stream format.");
            SR_LOG_ERROR(L"Streaming AAC format validation failed: %S", aac_probe_error.c_str());
            rollback_startup(L"youtube_aac_configuration_invalid");
            return false;
        }
        if (cancel_startup_if_requested()) return false;
        const bool stream_configured =
            streaming_sink_->configure(streaming_video_format_, streaming_audio_format_);
        {
            std::lock_guard lock(streaming_startup_mutex_);
            streaming_sink_startup_target_ = nullptr;
        }
        if (!stream_configured) {
            if (cancel_startup_if_requested()) return false;
            notify_error(L"Could not connect to the YouTube RTMPS ingest endpoint. Check the stream URL/key and try again.");
            rollback_startup(L"youtube_rtmps_startup_failed");
            return false;
        }
        if (cancel_startup_if_requested()) return false;
        SR_LOG_INFO(L"YouTube RTMPS output connected; stream URL and key were omitted from logs.");
    }
#endif

    // ---------------------------------------------------------------
    // Initialize MuxWriter
    // ---------------------------------------------------------------
    MuxConfig mux_cfg;
    mux_cfg.video_width  = encoder_->output_width();
    mux_cfg.video_height = encoder_->output_height();
    mux_cfg.video_fps_num= encoder_->output_fps();
    // Both inputs are aligned/mixed into one canonical 48 kHz float stereo stream.
    mux_cfg.audio_sample_rate      = 48'000;
    mux_cfg.audio_channels         = 2;
    mux_cfg.audio_bits_per_sample  = 32;
    mux_cfg.audio_is_float         = true;

    if (local_recording_active_ &&
        !muxer_->initialize(current_partial_path_, current_output_path_, mux_cfg)) {
        notify_error(L"Mux writer initialization failed");
        rollback_startup(L"mux_writer_initialization_failed");
        return false;
    }
    if (cancel_startup_if_requested()) return false;

    SessionDiagnostics::StartInfo diagnostics_start;
    diagnostics_start.build_commit = SR_BUILD_COMMIT;
    diagnostics_start.output_path = local_recording_active_ && cloud_streaming_active_
        ? current_output_path_ + L" + YouTube RTMPS"
        : (local_recording_active_ ? current_output_path_ : L"YouTube RTMPS (cloud-only)");
    diagnostics_start.adapter_name = probe_.adapter_name;
    diagnostics_start.probed_encoder_name =
        probe_.hw_encoder_available ? probe_.encoder_name : L"not available";
    diagnostics_start.encoder_mode = encoder_mode_label(encoder_->mode());
    diagnostics_start.power_state = power_source_name(power_at_start.source);
    diagnostics_start.power_snapshot = power_at_start;
    diagnostics_start.high_quality = high_quality_profile;
    diagnostics_start.requested_width = requested_profile.width;
    diagnostics_start.requested_height = requested_profile.height;
    diagnostics_start.requested_fps = requested_profile.fps;
    diagnostics_start.requested_bitrate_bps = requested_profile.bitrate_bps;
    diagnostics_start.width = encoder_->output_width();
    diagnostics_start.height = encoder_->output_height();
    diagnostics_start.fps = encoder_->output_fps();
    diagnostics_start.bitrate_bps = encoder_->output_bitrate();
    diagnostics_.write_start(diagnostics_start);
    diagnostics_.write_event(L"event=recording_mode cadence=" +
        std::wstring(adaptive_recording_enabled_ ? L"adaptive_experimental" : L"fixed_fps") +
        L" adaptive_heartbeat_ms=" +
        std::to_wstring(adaptive_recording_enabled_ ? 500 : 0));

    wchar_t build_line[1536]{};
    swprintf_s(build_line,
        L"event=hardware_build commit=%s working_tree=%s compiler=%s configuration=%s windows_sdk=%s target_arch=%s configured_flags=%s",
        SR_BUILD_COMMIT, SR_BUILD_TREE_STATE, SR_BUILD_COMPILER_TOKEN,
        SR_BUILD_CONFIGURATION, SR_WINDOWS_SDK, SR_BUILD_ARCH, SR_BUILD_FLAGS);
    diagnostics_.write_event(build_line);
    LARGE_INTEGER inventory_start{}, inventory_end{}, inventory_frequency{};
    QueryPerformanceFrequency(&inventory_frequency);
    QueryPerformanceCounter(&inventory_start);
    const auto hardware_inventory = HardwareInventory::collect(probe_.d3d_device.Get());
    QueryPerformanceCounter(&inventory_end);
    const uint64_t inventory_duration_us = inventory_frequency.QuadPart > 0
        ? static_cast<uint64_t>((inventory_end.QuadPart - inventory_start.QuadPart) * 1'000'000LL /
                                inventory_frequency.QuadPart) : 0;
    wchar_t inventory_timing_line[192]{};
    swprintf_s(inventory_timing_line,
        L"event=hardware_inventory status=complete collection_duration_us=%llu",
        static_cast<unsigned long long>(inventory_duration_us));
    diagnostics_.write_event(inventory_timing_line);
    for (const auto& capability : hardware_inventory) {
        diagnostics_.write_event(capability);
    }
    diagnostics_.write_event(L"event=hardware_capture_api api=Windows.Graphics.Capture state=initialized");
    const auto write_audio_inventory = [this](const wchar_t* source, const wchar_t* flow, bool enabled,
                                                const AudioEngine::RuntimeInfo& info) {
        wchar_t audio_line[640]{};
        swprintf_s(audio_line,
            L"event=hardware_audio_source source=%s endpoint_flow=%s endpoint_role=eConsole enabled=%u initialization_status=%s mix_format_status=%s native_rate_hz=%u channels=%u bits_per_sample=%u float=%u requested_recording_rate_hz=48000 requested_recording_channels=2 requested_recording_format=float32 engine_period_range_status=%s default_period_frames=%u fundamental_period_frames=%u minimum_period_frames=%u maximum_period_frames=%u initialized_stream_status=%s buffer_frames=%u",
            source, flow, enabled ? 1u : 0u,
            !enabled ? L"disabled" : (info.initialization_succeeded ? L"success" : L"failed"),
            info.mix_format_observed ? L"success" : L"unavailable",
            info.mix_format_observed ? info.native_rate_hz : 0u,
            info.mix_format_observed ? info.channels : 0u,
            info.mix_format_observed ? info.bits_per_sample : 0u,
            info.mix_format_observed && info.is_float ? 1u : 0u,
            info.engine_period_range_available ? L"success" : L"unavailable",
            info.engine_period_range_available ? info.default_period_frames : 0u,
            info.engine_period_range_available ? info.fundamental_period_frames : 0u,
            info.engine_period_range_available ? info.minimum_period_frames : 0u,
            info.engine_period_range_available ? info.maximum_period_frames : 0u,
            info.stream_format_initialized ? L"success" : L"unavailable",
            info.stream_format_initialized ? info.buffer_frames : 0u);
        diagnostics_.write_event(audio_line);
    };
    write_audio_inventory(L"microphone", L"capture", microphone_capture_enabled_, audio_->runtime_info());
    write_audio_inventory(L"loopback", L"render_loopback", loopback_capture_enabled_, loopback_audio_->runtime_info());

    // ---------------------------------------------------------------
    // Start engines
    // ---------------------------------------------------------------
    if (cancel_startup_if_requested()) return false;
    frames_encoded_.store(0, std::memory_order_relaxed);
    video_write_failures_.store(0, std::memory_order_relaxed);
    audio_write_failures_.store(0, std::memory_order_relaxed);
    audio_source_start_failures_.store(0, std::memory_order_relaxed);
    audio_mixer_stats_ = {};
    recording_drain_policy_.reset();
    stopping_from_pause_.store(false, std::memory_order_relaxed);
    audio_written_.store(0,  std::memory_order_relaxed);
    gpu_memory_sample_available_.store(false, std::memory_order_relaxed);
    gpu_memory_sample_tick_ms_.store(0, std::memory_order_relaxed);
    gpu_local_usage_bytes_.store(0, std::memory_order_relaxed);
    gpu_local_budget_bytes_.store(0, std::memory_order_relaxed);
    gpu_nonlocal_usage_bytes_.store(0, std::memory_order_relaxed);
    gpu_nonlocal_budget_bytes_.store(0, std::memory_order_relaxed);
    video_encode_timing_.reset();
    video_mux_timing_.reset();
    audio_mux_timing_.reset();
    scheduled_video_frames_.store(0, std::memory_order_relaxed);
    encoder_backpressure_metrics_.reset();
    video_unsubmitted_frames_.store(0, std::memory_order_relaxed);
    first_scheduled_video_pts_.store(-1, std::memory_order_relaxed);
    last_scheduled_video_pts_.store(-1, std::memory_order_relaxed);
    capture_->reset_counters();
    frame_queue_->reset_high_watermark();
    audio_queue_->reset_high_watermark();
    loopback_queue_->reset_high_watermark();
    telemetry_.reset(); // T037: clear counters for new session

    // T038: initialise frame pacer for this session's fps
    pacer_.set_fps(enc_prof.fps);
    pipeline_wake_->reset_notification_counts();

    // T039: register device-lost callback — fires when D3D device is removed
    capture_->set_device_lost_callback([this]() {
        SR_LOG_ERROR(L"[T039] Device-lost event received — auto-stopping recording");
        diagnostics_.write_event(L"event=device_lost stop_requested=1");
        // Do not tear down WGC from inside its FrameArrived callback. Ask the
        // UI thread to start the normal stop worker after this callback exits.
        report_recording_loss(L"device_lost", L"graphics_device_removed=1");
    });

    encode_running_.store(true, std::memory_order_release);
    try {
        encode_thread_ = std::thread(&SessionController::encode_loop, this);
    } catch (const std::system_error& e) {
        encode_running_.store(false, std::memory_order_release);
        pipeline_wake_->notify(PipelineWakeSource::Lifecycle);
        SR_LOG_ERROR(L"Could not create recording pipeline thread: %S", e.what());
        rollback_startup(L"encode_thread_creation_failed");
        return false;
    }

    // Start audio producers before WGC. The first WGC frame establishes the
    // shared media origin and can reach the CFR pacer almost immediately. If
    // capture starts first, its callbacks may advance the audio watermark and
    // commit leading silence before WASAPI has delivered its first packet.
    // Starting audio first lets the bounded source queues retain packets until
    // the first video frame establishes the origin; pre-origin samples are
    // still trimmed by the normal rebasing policy.
    const bool microphone_started = microphone_capture_enabled_ ? audio_->start() : true;
    const bool loopback_started = loopback_capture_enabled_ ? loopback_audio_->start() : true;
    diagnostics_.write_event(!microphone_capture_enabled_
        ? L"event=hardware_audio_source_start source=microphone start_status=disabled"
        : (microphone_started
            ? L"event=hardware_audio_source_start source=microphone start_status=success"
            : L"event=hardware_audio_source_start source=microphone start_status=failed"));
    diagnostics_.write_event(!loopback_capture_enabled_
        ? L"event=hardware_audio_source_start source=loopback start_status=disabled"
        : (loopback_started
            ? L"event=hardware_audio_source_start source=loopback start_status=success"
            : L"event=hardware_audio_source_start source=loopback start_status=failed"));
    const auto log_audio_engine_state = [this](const wchar_t* source, bool enabled,
                                                const AudioEngine::RuntimeInfo& info) {
        wchar_t line[320]{};
        swprintf_s(line,
            L"event=hardware_audio_engine_state source=%s enabled=%u started=%u current_period_status=%s current_period_frames=%u current_format_rate_hz=%u current_format_channels=%u buffer_frames=%u",
            source, enabled ? 1u : 0u, info.started ? 1u : 0u,
            info.current_engine_period_available ? L"success" : L"unavailable",
            info.current_engine_period_available ? info.current_period_frames : 0u,
            info.current_engine_period_available ? info.current_engine_rate_hz : 0u,
            info.current_engine_period_available ? info.current_engine_channels : 0u,
            info.buffer_frames);
        diagnostics_.write_event(line);
    };
    log_audio_engine_state(L"microphone", microphone_capture_enabled_, audio_->runtime_info());
    log_audio_engine_state(L"loopback", loopback_capture_enabled_, loopback_audio_->runtime_info());
    audio_source_start_failures_.store(
        static_cast<uint32_t>(microphone_capture_enabled_ && !microphone_started) +
        static_cast<uint32_t>(loopback_capture_enabled_ && !loopback_started),
        std::memory_order_relaxed);
    diagnostics_.write_event(!microphone_capture_enabled_
        ? L"event=start_stage stage=microphone state=disabled"
        : (microphone_started
            ? L"event=start_stage stage=microphone state=complete"
            : L"event=start_stage stage=microphone state=unavailable"));
    diagnostics_.write_event(!loopback_capture_enabled_
        ? L"event=start_stage stage=loopback state=disabled"
        : (loopback_started
            ? L"event=start_stage stage=loopback state=complete"
            : L"event=start_stage stage=loopback state=unavailable"));

    if (!capture_->start()) {
        diagnostics_.write_event(L"event=start_stage stage=capture state=failed");
        notify_error(L"Capture start failed");
        rollback_startup(L"capture_start_failed");
        return false;
    }
    if (cancel_startup_if_requested()) return false;
    diagnostics_.write_event(L"event=start_stage stage=capture state=complete");

    try {
        // T031: Start async disk space polling — auto-stop on < 500 MB free
        if (storage_) {
            storage_->startDiskSpacePolling([this]() {
                if (!machine_.is_idle()) {
                    SR_LOG_WARN(L"Auto-stopping: disk space critically low");
                    report_recording_loss(L"disk_space_low", L"free_space_below_500_mb=1");
                }
            });
        }
        start_diagnostics_monitor();
    } catch (const std::system_error& e) {
        SR_LOG_ERROR(L"Could not create recording monitor thread: %S", e.what());
        rollback_startup(L"recording_monitor_thread_creation_failed");
        return false;
    }
    diagnostics_.write_event(L"event=recording_started");
    if (cancel_startup_if_requested()) return false;
    if (incident_trace_enabled)
        diagnostics_.write_event(L"event=incident_trace mode=enabled opt_in=SR_RECORDING_INCIDENT_TRACE");
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    if (cloud_streaming_active_) SR_LOG_INFO(L"YouTube stream started");
    else SR_LOG_INFO(L"Recording started -> %s", current_output_path_.c_str());
#else
    SR_LOG_INFO(L"Recording started -> %s", current_output_path_.empty()
        ? L"YouTube RTMPS" : current_output_path_.c_str());
#endif
    startup_committed = true;
    return true;
}

bool SessionController::request_startup_cancel() noexcept {
    startup_cancel_requested_.store(true, std::memory_order_release);
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    try {
        std::lock_guard lock(streaming_startup_mutex_);
        if (streaming_sink_startup_target_)
            streaming_sink_startup_target_->request_cancel();
    } catch (...) {
        // The atomic request is still observed at the next startup boundary.
    }
#endif
    return true;
}

bool SessionController::stop() {
    const bool was_paused = machine_.is_paused();
    if (was_paused) stopping_from_pause_.store(true, std::memory_order_release);
    bool was_recording = machine_.is_recording() || machine_.is_paused();

    if (!machine_.transition_with_action(SessionEvent::Stop, [this] {
            // The stop cutoff and Stopping state share the admission
            // linearization point in both recording modes; teardown latency
            // cannot extend media or move the verification boundary.
            recording_stop_boundary_.publish_cutoff_if_unset(sync_.now_pts());
            power_snapshot_at_stop_ = power_state_monitor_.snapshot();
            if (adaptive_recording_enabled_) {
                adaptive_resume_requested_.store(false, std::memory_order_release);
            }
            return true;
        })) {
        stopping_from_pause_.store(false, std::memory_order_release);
        return false;
    }
    if (was_paused) {
        // Keep the session clock frozen while producers stop and queued media
        // drains. This prevents a brief post-stop resume window from admitting
        // frames or audio captured while the user had paused the recording.
        diagnostics_.write_event(L"event=stop_requested_while_paused pause_clock_frozen=1");
    }
    notify_status(L"Stopping...");
    diagnostics_.write_event(L"event=stop_requested");
    diagnostics_.write_event(L"event=power_snapshot_stop " +
        format_power_state_snapshot(power_snapshot_at_stop_));
    for (const auto& transition : power_state_monitor_.take_transition_snapshots()) {
        diagnostics_.write_event(L"event=power_state_transition " +
            format_power_state_snapshot(transition));
    }

    // T031: Stop disk space polling (handles re-entrant call from poll thread)
    diagnostics_stage_.store(DiagnosticsStage::StoppingDiskMonitor, std::memory_order_relaxed);
    diagnostics_.write_event(L"event=stop_stage stage=stop_disk_monitor state=begin");
    if (storage_) storage_->stopDiskSpacePolling();
    diagnostics_.write_event(L"event=stop_stage stage=stop_disk_monitor state=complete");

    // Stop producers first
    diagnostics_stage_.store(DiagnosticsStage::StoppingCapture, std::memory_order_relaxed);
    diagnostics_.write_event(L"event=stop_stage stage=stop_capture state=begin");
    capture_->stop();
    diagnostics_.write_event(L"event=stop_stage stage=stop_capture state=complete");
    diagnostics_stage_.store(DiagnosticsStage::StoppingMicrophone, std::memory_order_relaxed);
    diagnostics_.write_event(L"event=stop_stage stage=stop_microphone state=begin");
    if (microphone_capture_enabled_) audio_->stop();
    const auto write_audio_capture_health = [this](const wchar_t* source, AudioEngine& engine) {
        const auto health = engine.runtime_info();
        diagnostics_.write_event(L"event=hardware_audio_source_stop source=" +
            std::wstring(source) + L" packets_observed=" +
            std::to_wstring(health.packets_observed) + L" capture_packets=" +
            std::to_wstring(health.capture_packets) + L" worker_state=" +
            std::to_wstring(static_cast<unsigned>(health.worker_state)) + L" terminal_error=" +
            std::to_wstring(health.terminal_error) + L" event_wait_timeouts=" +
            std::to_wstring(health.event_wait_timeouts) + L" event_wait_errors=" +
            std::to_wstring(health.event_wait_errors) + L" last_event_wait_error=" +
            std::to_wstring(health.last_event_wait_error) + L" get_buffer_errors=" +
            std::to_wstring(health.get_buffer_errors) + L" last_get_buffer_hresult=" +
            std::to_wstring(health.last_get_buffer_hresult) + L" release_buffer_errors=" +
            std::to_wstring(health.release_buffer_errors) + L" last_release_buffer_hresult=" +
            std::to_wstring(health.last_release_buffer_hresult) + L" started_at_tick_ms=" +
            std::to_wstring(health.started_at_tick_ms) + L" last_packet_activity_tick_ms=" +
            std::to_wstring(health.last_packet_activity_tick_ms) + L" last_packet_arrival_qpc_ticks=" +
            std::to_wstring(health.last_packet_arrival_qpc_ticks) + L" last_device_qpc_position_100ns=" +
            std::to_wstring(health.last_device_qpc_position_100ns) + L" last_device_position=" +
            std::to_wstring(health.last_device_position));
    };
    write_audio_capture_health(L"microphone", *audio_);
    diagnostics_.write_event(L"event=stop_stage stage=stop_microphone state=complete");
    diagnostics_stage_.store(DiagnosticsStage::StoppingLoopback, std::memory_order_relaxed);
    diagnostics_.write_event(L"event=stop_stage stage=stop_loopback state=begin");
    if (loopback_capture_enabled_) loopback_audio_->stop();
    write_audio_capture_health(L"loopback", *loopback_audio_);
    diagnostics_.write_event(L"event=stop_stage stage=stop_loopback state=complete");

    // Failure paths can stop controller admission before this asynchronous
    // Stop thread runs. Wake the controller only after every producer has
    // stopped so its final audio watermark and adaptive coordinator snapshot
    // cannot race live queue writes.
    recording_stop_boundary_.mark_producers_stopped();
    pipeline_wake_->notify(PipelineWakeSource::Lifecycle);

    // Stop encode loop (it drains remaining frames)
    diagnostics_stage_.store(DiagnosticsStage::JoiningEncodeThread, std::memory_order_relaxed);
    diagnostics_.write_event(L"event=stop_stage stage=join_encode_thread state=begin");
    encode_running_.store(false, std::memory_order_release);
    pipeline_wake_->notify(PipelineWakeSource::Lifecycle);
    if (encode_thread_.joinable()) encode_thread_.join();
    diagnostics_.write_event(L"event=stop_stage stage=join_encode_thread state=complete");

    // Capture/export runs after the media writer has finalized, so diagnostic
    // serialization cannot delay securing the recording file.
    const auto export_incident_trace = [this]() noexcept {
      try {
        if (!incident_history_.enabled()) return;
        const auto& first_incident = incident_history_.first_incident();
        auto controller_recent = std::make_unique<decltype(incident_history_)::Snapshot>();
        incident_history_.snapshot_into(*controller_recent);
        const auto microphone_incidents = audio_->incident_trace_snapshot();
        const auto loopback_incidents = loopback_audio_->incident_trace_snapshot();
        std::vector<std::string> records;
        records.reserve((first_incident.captured ? first_incident.preceding.count + 1
                                                 : controller_recent->count) +
                        microphone_incidents.count + loopback_incidents.count);
        const auto append_controller = [&records](const ControllerIncidentEvent& event) {
            const char* kind = event.kind == ControllerIncidentEventKind::Iteration ? "iteration" :
                event.kind == ControllerIncidentEventKind::Wait ? "wait" :
                event.kind == ControllerIncidentEventKind::MissedDeadline ? "missed_deadline" :
            event.kind == ControllerIncidentEventKind::PowerApplied ? "power_applied" :
            "stage_boundary";
            records.push_back(std::string("{\"type\":\"controller\",\"kind\":\"") + kind +
                "\",\"qpc_ticks\":" + std::to_string(event.qpc_ticks) +
                ",\"qpc_frequency\":" + std::to_string(event.qpc_frequency) +
                ",\"requested_deadline_qpc\":" + std::to_string(event.requested_deadline_qpc) +
                ",\"iteration_start_qpc\":" + std::to_string(event.iteration_start_qpc) +
                ",\"wait_entry_qpc\":" + std::to_string(event.wait_entry_qpc) +
                ",\"wait_return_qpc\":" + std::to_string(event.wait_return_qpc) +
                ",\"missed_slots\":" + std::to_string(event.missed_slots) +
                ",\"lateness_qpc_ticks\":" + std::to_string(event.lateness_qpc_ticks) +
                ",\"encoder_pending_inputs\":" + std::to_string(event.encoder_pending_inputs) +
                ",\"capture_frames_captured\":" + std::to_string(event.capture_frames_captured) +
                ",\"microphone_packets_observed\":" + std::to_string(event.microphone_packets_observed) +
                ",\"loopback_packets_observed\":" + std::to_string(event.loopback_packets_observed) +
                ",\"capture_notifications\":" + std::to_string(event.capture_notifications) +
                ",\"microphone_audio_notifications\":" + std::to_string(event.microphone_audio_notifications) +
                ",\"loopback_audio_notifications\":" + std::to_string(event.loopback_audio_notifications) +
                ",\"encoder_output_notifications\":" + std::to_string(event.encoder_output_notifications) +
                ",\"encoder_capacity_notifications\":" + std::to_string(event.encoder_capacity_notifications) +
                ",\"encoder_capacity_available\":" + std::to_string(event.encoder_capacity_available) +
                ",\"capture_queue_depth\":" + std::to_string(event.capture_queue_depth) +
                ",\"microphone_queue_depth\":" + std::to_string(event.microphone_queue_depth) +
                ",\"loopback_queue_depth\":" + std::to_string(event.loopback_queue_depth) +
                ",\"power_snapshot_version\":" + std::to_string(event.power_snapshot_version) +
                ",\"thread_id\":" + std::to_string(event.controller_thread_id) +
                ",\"wait_result\":" + std::to_string(event.wait_result) +
                ",\"wait_error\":" + std::to_string(event.wait_error) +
                ",\"wait_flags\":" + std::to_string(event.wait_flags) +
                ",\"timer_create_error\":" + std::to_string(event.timer_create_error) +
                ",\"notification_event_create_error\":" + std::to_string(event.notification_event_create_error) +
                ",\"fallback_error\":" + std::to_string(event.fallback_error) +
                ",\"notification_signal_error\":" + std::to_string(event.notification_signal_error) +
                ",\"timer_cancel_error\":" + std::to_string(event.timer_cancel_error) +
                ",\"stage\":" + std::to_string(event.stage) + "}");
        };
        if (first_incident.captured) {
            for (size_t i = 0; i < first_incident.preceding.count; ++i)
                append_controller(first_incident.preceding.entries[i]);
            append_controller(first_incident.event);
        } else {
            for (size_t i = 0; i < controller_recent->count; ++i)
                append_controller(controller_recent->entries[i]);
        }
        const auto append_audio = [&records](const AudioDiscontinuityEvent& event) {
            records.push_back(std::string("{\"type\":\"audio_discontinuity\",\"source\":\"") +
                (event.source == static_cast<uint32_t>(AudioIncidentSource::Loopback)
                    ? "loopback" : "microphone") +
                "\",\"arrival_qpc_ticks\":" + std::to_string(event.arrival_qpc_ticks) +
                ",\"qpc_frequency\":" + std::to_string(event.qpc_frequency) +
                ",\"device_qpc_100ns\":" + std::to_string(event.device_qpc_100ns) +
                ",\"device_position\":" + std::to_string(event.device_position) +
                ",\"mapped_session_pts_100ns\":" + std::to_string(event.mapped_session_pts_100ns) +
                ",\"estimated_gap_100ns\":" + std::to_string(event.estimated_gap_100ns) +
                ",\"flags\":" + std::to_string(event.flags) +
                ",\"packet_frames\":" + std::to_string(event.packet_frames) +
                ",\"sample_rate\":" + std::to_string(event.sample_rate) +
                ",\"timestamp_valid\":" + std::to_string(event.timestamp_valid) +
                ",\"timestamp_mapped\":" + std::to_string(event.timestamp_mapped) +
                ",\"thread_id\":" + std::to_string(event.thread_id) + "}");
        };
        for (size_t i = 0; i < microphone_incidents.count; ++i)
            append_audio(microphone_incidents.entries[i]);
        for (size_t i = 0; i < loopback_incidents.count; ++i)
            append_audio(loopback_incidents.entries[i]);

        const uint64_t exported_history_overwrites = first_incident.captured
            ? first_incident.preceding.overwritten
            : controller_recent->overwritten;
        const uint64_t overwritten = exported_history_overwrites +
            microphone_incidents.overwritten + loopback_incidents.overwritten;
        const uint64_t discarded = controller_recent->discarded_after_incident +
            first_incident.preceding.discarded_after_incident +
            microphone_incidents.discarded_after_incident +
            loopback_incidents.discarded_after_incident;
        const uint64_t expected = records.size() + overwritten + discarded;
        uint32_t export_error = ERROR_SUCCESS;
        const bool exported = diagnostics_.write_incident_trace_artifact(
            records, expected, overwritten, discarded, microphone_incidents.overwritten,
            loopback_incidents.overwritten, first_incident.captured, &export_error);
        diagnostics_.write_event(L"event=incident_trace_export enabled=1 first_incident=" +
            std::to_wstring(first_incident.captured ? 1 : 0) +
            L" exported_records=" + std::to_wstring(records.size()) +
            L" overwritten_records=" + std::to_wstring(overwritten) +
            L" discarded_records=" + std::to_wstring(discarded) +
            L" complete=" + std::to_wstring(exported ? 1 : 0) +
            L" error=" + std::to_wstring(export_error));
      } catch (...) {
        // Trace export is best-effort and happens only after finalization.
        try {
            diagnostics_.write_event(L"event=incident_trace_export enabled=1 complete=0 error=exception");
        } catch (...) {}
      }
    };

    // Flush encoder and write remaining samples
    bool encoder_drain_ok = true;
    uint64_t encoder_drain_ms = 0;
    uint64_t encoder_pending_inputs = 0;
    VideoEncoder::DiagnosticsSnapshot encoder_final_state{};
    size_t encoder_drain_samples = 0;
    if (was_recording) {
        diagnostics_stage_.store(DiagnosticsStage::FlushingEncoder, std::memory_order_relaxed);
        diagnostics_.write_event(L"event=stop_stage stage=encoder_flush state=begin");
        std::vector<VideoEncoder::AsyncEncodedOutput> leftover;
        const auto drain_started = std::chrono::steady_clock::now();
        if (adaptive_recording_enabled_) {
            const auto drain_status = adaptive_encoder_drain_state_.status();
            encoder_drain_ok = drain_status == AdaptiveEncoderDrainStatus::Complete;
            if (!encoder_drain_ok) {
                const bool attempted = drain_status != AdaptiveEncoderDrainStatus::NotAttempted;
                diagnostics_.write_event(L"event=adaptive_encoder_drain state=" +
                    std::wstring(drain_status == AdaptiveEncoderDrainStatus::NotAttempted
                        ? L"not_attempted" : drain_status == AdaptiveEncoderDrainStatus::Failed
                        ? L"failed" : L"incomplete") +
                    L" attempted=" + std::to_wstring(attempted ? 1 : 0) +
                    L" completed=0");
                report_recording_loss(L"adaptive_encoder_drain_not_coordinated");
            }
        } else {
            encoder_drain_ok = encoder_->flush(leftover);
        }
        encoder_drain_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - drain_started).count());
        encoder_final_state = encoder_->diagnostics_snapshot();
        encoder_pending_inputs = encoder_final_state.pending_inputs;
        encoder_drain_samples = leftover.size();
        const auto event_wait = encoder_final_state.async_event_wait_us;
        const auto queue_residence = encoder_final_state.async_input_queue_residence_us;
        const auto process_input = encoder_final_state.async_process_input_us;
        const auto process_output = encoder_final_state.async_process_output_us;
        const auto output_latency = encoder_final_state.async_accept_to_output_us;
        diagnostics_.write_event(
            L"event=encoder_async_final need_input_events=" +
            std::to_wstring(encoder_final_state.async_need_input_events) +
            L" have_output_events=" + std::to_wstring(encoder_final_state.async_have_output_events) +
            L" worker_wakeups=" + std::to_wstring(encoder_final_state.async_worker_wakeups) +
            L" input_queue_high_watermark=" +
            std::to_wstring(encoder_final_state.deferred_inputs_high_watermark) +
            L" output_queue_high_watermark=" +
            std::to_wstring(encoder_final_state.async_output_queue_high_watermark) +
            L" output_buffer_capacity_high_watermark=" +
            std::to_wstring(encoder_final_state.async_output_buffer_capacity_high_watermark) +
            L" input_credit_high_watermark=" +
            std::to_wstring(encoder_final_state.async_input_credit_high_watermark) +
            L" event_wait_p95_us=" + std::to_wstring(event_wait.p95_upper_us) +
            L" queue_residence_p95_us=" + std::to_wstring(queue_residence.p95_upper_us) +
            L" process_input_p95_us=" + std::to_wstring(process_input.p95_upper_us) +
            L" process_output_p95_us=" + std::to_wstring(process_output.p95_upper_us) +
            L" accepted_to_output_p95_us=" + std::to_wstring(output_latency.p95_upper_us));
        diagnostics_.write_event(L"event=stop_stage stage=encoder_flush state=" +
                                 std::wstring(encoder_drain_ok ? L"complete" : L"incomplete") +
                                 L" samples=" + std::to_wstring(leftover.size()) +
                                 L" pending_inputs=" + std::to_wstring(encoder_pending_inputs) +
                                 L" elapsed_ms=" + std::to_wstring(encoder_drain_ms));
        SR_LOG_INFO(L"Encoder flush produced %zu samples", leftover.size());
        for (auto& output : leftover) {
            if (adaptive_recording_enabled_) {
                // Adaptive output identity and duration must be finalized by
                // encode_adaptive_loop; the CFR fallback cannot route it safely.
                report_recording_loss(L"adaptive_output_bypassed_coordinator");
                continue;
            }
            if (!recording_drain_policy_.can_drain_accepted_output()) {
                video_unsubmitted_frames_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const auto mux_write_started = std::chrono::steady_clock::now();
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
            const bool output_written = cloud_streaming_active_
                ? write_encoded_video_destination(output.sample.Get(), output.pts)
                : muxer_->write_video(output.sample.Get());
#else
            const bool output_written = muxer_->write_video(output.sample.Get());
#endif
            if (output_written) {
                frames_encoded_.fetch_add(1, std::memory_order_relaxed);
                telemetry_.on_frame_encoded();
                if (output.synthetic) telemetry_.on_duplicate_inserted();
            } else {
                const uint32_t failures = video_write_failures_.fetch_add(1, std::memory_order_relaxed) + 1;
                if (failures == 1 || (failures % 120) == 0) {
                    SR_LOG_ERROR(L"Muxer rejected drained encoded video sample (frame_id=%llu total failures=%u)",
                                 static_cast<unsigned long long>(output.frame_id), failures);
                }
                diagnostics_.write_event(L"event=encoded_video_write_failed frame_id=" +
                                         std::to_wstring(output.frame_id) +
                                         L" synthetic=" + std::to_wstring(output.synthetic ? 1 : 0) +
                                         L" drain=1");
                report_recording_loss(L"video_mux");
            }
            const auto mux_write_us = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - mux_write_started).count();
            video_mux_timing_.record(static_cast<uint64_t>((std::max)(0LL, mux_write_us)));
        }
        encoder_->shutdown();
        encoder_final_state = encoder_->diagnostics_snapshot();
        encoder_pending_inputs = encoder_final_state.pending_inputs;
        const auto surface_pool_after_encoder_shutdown = capture_->nv12_surface_pool_snapshot();
        diagnostics_.write_event(L"event=surface_pool_after_controller_loop_and_encoder_shutdown leased=" +
            std::to_wstring(surface_pool_after_encoder_shutdown.leased) +
            L" high_water=" + std::to_wstring(surface_pool_after_encoder_shutdown.leased_high_water) +
            L" capacity=" + std::to_wstring(surface_pool_after_encoder_shutdown.capacity) +
            L" active=" + std::to_wstring(surface_pool_after_encoder_shutdown.active ? 1 : 0));
        const auto drain_mux_timing = video_mux_timing_.snapshot();
        diagnostics_.write_event(L"event=encoder_drain_enqueue_timing samples=" +
            std::to_wstring(drain_mux_timing.samples) + L" total_us=" +
            std::to_wstring(drain_mux_timing.total_us) + L" max_us=" +
            std::to_wstring(drain_mux_timing.max_us));
    }

    // Finalize mux (rename .partial.mp4 -> .mp4)
    diagnostics_stage_.store(DiagnosticsStage::FinalizingMp4, std::memory_order_relaxed);
    diagnostics_.write_event(L"event=stop_stage stage=finalize_mp4 state=begin");
    const auto finalize_started = std::chrono::steady_clock::now();
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    const bool local_sink_finalized = !local_recording_active_ || muxer_->finalize();
    const bool local_finalized = local_sink_finalized && !local_output_failed_;
    const bool cloud_finalized = !cloud_streaming_active_ ||
        (streaming_sink_ && streaming_sink_->finalize());
    bool finalized = local_recording_active_ ? local_finalized : cloud_finalized;
    EncodedSinkSnapshot cloud_sink_final{};
    bool cloud_packet_accounting_valid = true;
    if (cloud_streaming_active_ && streaming_sink_) {
        cloud_sink_final = streaming_sink_->snapshot();
        cloud_packet_accounting_valid = cloud_sink_final.reconciles() &&
            cloud_sink_final.transport_finalized_cleanly() &&
            cloud_sink_final.video.accepted ==
                streaming_video_packets_.load(std::memory_order_relaxed) &&
            cloud_sink_final.audio.accepted ==
                streaming_audio_packets_.load(std::memory_order_relaxed);
        if (!cloud_packet_accounting_valid) {
            if (!local_recording_active_) finalized = false;
            diagnostics_.write_event(L"event=youtube_packet_accounting state=incomplete");
        }
    }
    if (cloud_streaming_active_ && (!cloud_finalized || cloud_output_failed_)) {
        const auto stream_error = streaming_sink_ ? streaming_sink_->last_error() : std::string{};
        if (!stream_error.empty())
            SR_LOG_ERROR(L"YouTube stream finalization failed: %S", stream_error.c_str());
        if (local_recording_active_ && local_finalized) {
            notify_warning(L"The local recording was saved, but YouTube output was incomplete.");
            diagnostics_.write_event(L"event=output_result local=complete youtube=incomplete");
        }
    }
    if (local_recording_active_ && local_output_failed_ && cloud_finalized &&
        !cloud_output_failed_) {
        notify_warning(L"YouTube transport finalized, but the local MP4 is incomplete. Archive availability is not verified.");
        diagnostics_.write_event(L"event=output_result local=incomplete youtube=transport_finalized_archive_unverified");
    }
#else
    const bool finalized = muxer_->finalize();
#endif
    const uint64_t finalize_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - finalize_started).count());
    const auto surface_pool_after_writer_finalize = capture_->nv12_surface_pool_snapshot();
    diagnostics_.write_event(L"event=surface_pool_after_writer_finalize leased=" +
        std::to_wstring(surface_pool_after_writer_finalize.leased) +
        L" high_water=" + std::to_wstring(surface_pool_after_writer_finalize.leased_high_water) +
        L" capacity=" + std::to_wstring(surface_pool_after_writer_finalize.capacity) +
        L" active=" + std::to_wstring(surface_pool_after_writer_finalize.active ? 1 : 0));
    diagnostics_.write_event(finalized
        ? (cloud_streaming_active_ ? L"event=stop_stage stage=finalize_rtmps state=complete"
                                   : L"event=stop_stage stage=finalize_mp4 state=complete")
        : (cloud_streaming_active_ ? L"event=stop_stage stage=finalize_rtmps state=failed"
                                   : L"event=stop_stage stage=finalize_mp4 state=failed"));
    const auto writer_final = muxer_->snapshot();
    export_incident_trace();
    if (!adaptive_recording_enabled_) {
        const int64_t first_video_pts = first_scheduled_video_pts_.load(std::memory_order_relaxed);
        const int64_t last_video_pts = last_scheduled_video_pts_.load(std::memory_order_relaxed);
        const uint64_t scheduled_duration_100ns =
            first_video_pts >= 0 && last_video_pts >= first_video_pts
                ? static_cast<uint64_t>(last_video_pts - first_video_pts +
                    10'000'000LL / (std::max)(1u, encoder_->output_fps())) : 0;
        const uint64_t written_output_fps_milli = scheduled_duration_100ns > 0
            ? writer_final.video_samples_written * 10'000'000'000ULL / scheduled_duration_100ns : 0;
        diagnostics_.write_event(
            L"event=fixed_fps_final requested_fps=" + std::to_wstring(encoder_->output_fps()) +
            L" scheduled_frames=" +
                std::to_wstring(scheduled_video_frames_.load(std::memory_order_relaxed)) +
            L" written_frames=" + std::to_wstring(writer_final.video_samples_written) +
            L" video_duration_100ns=" + std::to_wstring(scheduled_duration_100ns) +
            L" actual_written_fps_milli=" + std::to_wstring(written_output_fps_milli));
    }
    diagnostics_.write_event(
        L"event=writer_final accepted=" + std::to_wstring(writer_final.samples_enqueued) +
        L" written=" + std::to_wstring(writer_final.samples_written) +
        L" video_accepted=" + std::to_wstring(writer_final.video_samples_enqueued) +
        L" video_written=" + std::to_wstring(writer_final.video_samples_written) +
        L" audio_accepted=" + std::to_wstring(writer_final.audio_samples_enqueued) +
        L" audio_written=" + std::to_wstring(writer_final.audio_samples_written) +
        L" queue_high_packets=" + std::to_wstring(writer_final.queue.packet_high_watermark) +
        L" queue_high_bytes=" + std::to_wstring(writer_final.queue.queued_bytes_high_watermark) +
        L" queue_high_allocated_bytes=" +
            std::to_wstring(writer_final.queue.queued_allocated_bytes_high_watermark) +
        L" total_allocated_bytes_high_watermark=" +
            std::to_wstring(writer_final.queue.total_allocated_bytes_high_watermark) +
        L" active_sample_payload_bytes=" +
            std::to_wstring(writer_final.queue.active_payload_bytes) +
        L" active_sample_allocated_bytes=" +
            std::to_wstring(writer_final.queue.active_allocated_bytes) +
        L" queue_max_stream_span_100ns=" +
        std::to_wstring(writer_final.queue.stream_span_high_watermark_100ns) +
        L" rejected=" + std::to_wstring(writer_final.queue.rejected_packets) +
        L" discarded=" + std::to_wstring(writer_final.queue.discarded_packets) +
        L" video_discarded=" + std::to_wstring(writer_final.queue.video_discarded_packets) +
        L" audio_discarded=" + std::to_wstring(writer_final.queue.audio_discarded_packets) +
        L" video_queue_rejections=" + std::to_wstring(writer_final.video_queue_rejections) +
        L" audio_queue_rejections=" + std::to_wstring(writer_final.audio_queue_rejections) +
        L" video_sink_write_failures=" + std::to_wstring(writer_final.video_sink_write_failures) +
        L" audio_sink_write_failures=" + std::to_wstring(writer_final.audio_sink_write_failures) +
        L" drain_timed_out=" + std::to_wstring(writer_final.writer_drain_timed_out ? 1 : 0) +
        L" write_failures=" + std::to_wstring(writer_final.write_failures) +
        L" invalid_samples=" + std::to_wstring(writer_final.invalid_sample_rejections) +
        L" write_total_us=" + std::to_wstring(writer_final.write_total_us) +
        L" write_max_us=" + std::to_wstring(writer_final.write_max_us) +
        L" writer_drain_ms=" + std::to_wstring(writer_final.writer_drain_ms) +
        L" sink_finalize_ms=" + std::to_wstring(writer_final.sink_finalize_ms) +
        L" write_p50_us=" + std::to_wstring(writer_final.write_latency.p50_upper_us) +
        L" write_p95_us=" + std::to_wstring(writer_final.write_latency.p95_upper_us) +
        L" write_p99_us=" + std::to_wstring(writer_final.write_latency.p99_upper_us) +
        L" sink_payload_bytes_written=" + std::to_wstring(writer_final.bytes_written) +
        L" final_file_bytes=" + std::to_wstring(writer_final.final_file_bytes) +
        L" last_error_hr=" + std::to_wstring(static_cast<uint32_t>(writer_final.last_error)));
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    if (cloud_streaming_active_) {
        diagnostics_.write_event(L"event=youtube_stream_transport_final accepted_video=" +
            std::to_wstring(cloud_sink_final.video.accepted) +
            L" queued_video=" + std::to_wstring(cloud_sink_final.video.queued) +
            L" in_flight_video=" + std::to_wstring(cloud_sink_final.video.in_flight) +
            L" muxed_video=" + std::to_wstring(cloud_sink_final.video.muxed) +
            L" abandoned_video=" + std::to_wstring(cloud_sink_final.video.abandoned) +
            L" accepted_audio=" + std::to_wstring(cloud_sink_final.audio.accepted) +
            L" queued_audio=" + std::to_wstring(cloud_sink_final.audio.queued) +
            L" in_flight_audio=" + std::to_wstring(cloud_sink_final.audio.in_flight) +
            L" muxed_audio=" + std::to_wstring(cloud_sink_final.audio.muxed) +
            L" abandoned_audio=" + std::to_wstring(cloud_sink_final.audio.abandoned) +
            L" pending_bytes=" + std::to_wstring(cloud_sink_final.pending_bytes) +
            L" pending_bytes_high_water=" +
                std::to_wstring(cloud_sink_final.pending_bytes_high_watermark) +
            L" pending_packets_high_water=" +
                std::to_wstring(cloud_sink_final.pending_packets_high_watermark) +
            L" reconnect_attempts=" +
                std::to_wstring(cloud_sink_final.reconnect_attempts) +
            L" reconnect_successes=" +
                std::to_wstring(cloud_sink_final.reconnect_successes) +
            L" accounting_valid=" + std::to_wstring(cloud_packet_accounting_valid ? 1 : 0) +
            L" finalized=" + std::to_wstring(finalized ? 1 : 0) +
            L" archive_verified=0 local_video_file=" +
                std::to_wstring(local_recording_active_ ? 1 : 0) +
            L" cloud_output_failed=" + std::to_wstring(cloud_output_failed_ ? 1 : 0));
    }
#endif
    diagnostics_.write_event(
        L"event=capture_timing system_relative_frames=" +
        std::to_wstring(capture_->system_relative_timestamp_frames()) +
        L" callback_qpc_fallback_frames=" +
        std::to_wstring(capture_->qpc_timestamp_fallback_frames()) +
        L" system_relative_pause_rejections=" +
        std::to_wstring(capture_->system_relative_pause_rejections()) +
        L" system_relative_pre_session_rejections=" +
        std::to_wstring(capture_->system_relative_pre_session_rejections()) +
        L" wgc_min_update_supported=" +
        std::to_wstring(capture_->wgc_min_update_interval_supported() ? 1 : 0) +
        L" wgc_min_update_applied=" +
        std::to_wstring(capture_->wgc_min_update_interval_applied() ? 1 : 0) +
        L" cadence_rejections=" + std::to_wstring(capture_->cadence_rejections()));
    diagnostics_.write_event(
        L"event=audio_discontinuities microphone_count=" +
        std::to_wstring(audio_->discontinuities()) + L" microphone_estimated_missing_100ns=" +
        std::to_wstring(audio_->estimated_missing_duration_100ns()) +
        L" loopback_count=" + std::to_wstring(loopback_audio_->discontinuities()) +
        L" loopback_estimated_missing_100ns=" +
        std::to_wstring(loopback_audio_->estimated_missing_duration_100ns()));
    diagnostics_.write_event(
        L"event=pipeline_wake_sources capture_notifications=" +
        std::to_wstring(pipeline_wake_->notification_count(PipelineWakeSource::CaptureFrame)) +
        L" microphone_audio_notifications=" +
        std::to_wstring(pipeline_wake_->notification_count(PipelineWakeSource::MicrophoneAudio)) +
        L" loopback_audio_notifications=" +
        std::to_wstring(pipeline_wake_->notification_count(PipelineWakeSource::LoopbackAudio)) +
        L" encoder_output_notifications=" +
        std::to_wstring(pipeline_wake_->notification_count(PipelineWakeSource::EncoderOutput)) +
        L" encoder_input_capacity_notifications=" +
        std::to_wstring(pipeline_wake_->notification_count(PipelineWakeSource::EncoderInputCapacity)) +
        L" encoder_failure_notifications=" +
        std::to_wstring(pipeline_wake_->notification_count(PipelineWakeSource::EncoderFailure)) +
        L" lifecycle_notifications=" +
        std::to_wstring(pipeline_wake_->notification_count(PipelineWakeSource::Lifecycle)));

    // Stop/join diagnostics before publishing Idle; a new session must not
    // overlap the prior session's sampler or persistent log path.
    diagnostics_stage_.store(DiagnosticsStage::Complete, std::memory_order_relaxed);
    diagnostics_.write_event(L"event=stop_complete");
    stop_diagnostics_monitor();

    SessionDiagnostics::StopInfo diagnostics_stop;
    diagnostics_stop.encoder_mode = encoder_mode_label(encoder_->mode());
    diagnostics_stop.frames_captured = capture_->frames_captured();
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    diagnostics_stop.frames_encoded = static_cast<uint32_t>((std::min<uint64_t>)(
        local_recording_active_ ? writer_final.video_samples_written
                                : streaming_video_packets_.load(std::memory_order_relaxed),
        (std::numeric_limits<uint32_t>::max)()));
#else
    diagnostics_stop.frames_encoded = static_cast<uint32_t>((std::min<uint64_t>)(
        writer_final.video_samples_written, (std::numeric_limits<uint32_t>::max)()));
#endif
    diagnostics_stop.frames_dropped = capture_->frames_dropped();
    diagnostics_stop.video_scheduled_frame_drops = pacer_.skipped_slots();
    diagnostics_stop.video_unsubmitted_frames = video_unsubmitted_frames_.load(std::memory_order_relaxed);
    diagnostics_stop.capture_resize_failures = capture_->resize_failures();
    diagnostics_stop.capture_texture_acquisition_failures = capture_->texture_acquisition_failures();
    diagnostics_stop.queue_drops = capture_->queue_drops();
    const uint64_t video_not_written =
        writer_final.video_samples_enqueued > writer_final.video_samples_written
            ? writer_final.video_samples_enqueued - writer_final.video_samples_written : 0;
    diagnostics_stop.video_samples_not_written = video_not_written;
    const auto saturating_failure_count = [](uint32_t base, uint64_t additional) {
        return static_cast<uint32_t>((std::min<uint64_t>)(
            static_cast<uint64_t>(base) + additional,
            (std::numeric_limits<uint32_t>::max)()));
    };
    diagnostics_stop.video_queue_rejections = writer_final.video_queue_rejections;
    diagnostics_stop.video_sink_write_failures = writer_final.video_sink_write_failures;
    const uint64_t non_queue_video_rejections =
        video_write_failures_.load() > writer_final.video_queue_rejections
            ? video_write_failures_.load() - writer_final.video_queue_rejections : 0;
    diagnostics_stop.video_write_failures = saturating_failure_count(
        static_cast<uint32_t>((std::min<uint64_t>)(non_queue_video_rejections,
            (std::numeric_limits<uint32_t>::max)())), video_not_written);
    diagnostics_stop.audio_queue_drops = audio_->queue_drops() + loopback_audio_->queue_drops();
    diagnostics_stop.audio_resampler_failures =
        audio_->resampler_failures() + loopback_audio_->resampler_failures();
    const uint64_t audio_not_written =
        writer_final.audio_samples_enqueued > writer_final.audio_samples_written
            ? writer_final.audio_samples_enqueued - writer_final.audio_samples_written : 0;
    diagnostics_stop.audio_samples_not_written = audio_not_written;
    diagnostics_stop.audio_write_failures =
        saturating_failure_count(audio_write_failures_.load(), audio_not_written);
    diagnostics_stop.audio_sample_preparation_failures = audio_write_failures_.load();
    diagnostics_stop.audio_queue_rejections = writer_final.audio_queue_rejections;
    diagnostics_stop.audio_sink_write_failures = writer_final.audio_sink_write_failures;
    diagnostics_stop.writer_discarded_packets = writer_final.queue.discarded_packets;
    diagnostics_stop.writer_invalid_sample_rejections = writer_final.invalid_sample_rejections;
    diagnostics_stop.writer_drain_timed_out = writer_final.writer_drain_timed_out;
    diagnostics_stop.terminal_pipeline_failures =
        recording_drain_policy_.incomplete() ? 1u : 0u;
    diagnostics_stop.audio_source_start_failures = audio_source_start_failures_.load();
    diagnostics_stop.audio_mixer_dropped_packets = audio_mixer_stats_.dropped_packets;
    diagnostics_stop.audio_mixer_rejected_packets = audio_mixer_stats_.rejected_packets;
    diagnostics_stop.audio_mixer_late_packet_frames = audio_mixer_stats_.late_packet_frames;
    diagnostics_stop.audio_mixer_high_water_packets = (std::max)(
        audio_mixer_stats_.microphone_high_water_packets,
        audio_mixer_stats_.loopback_high_water_packets);
    diagnostics_stop.audio_mixer_high_water_bytes = (std::max)(
        audio_mixer_stats_.microphone_high_water_bytes,
        audio_mixer_stats_.loopback_high_water_bytes);
    diagnostics_stop.audio_mixer_high_water_duration_100ns = (std::max)(
        audio_mixer_stats_.microphone_high_water_duration_100ns,
        audio_mixer_stats_.loopback_high_water_duration_100ns);
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    diagnostics_stop.audio_packets = static_cast<uint32_t>((std::min<uint64_t>)(
        cloud_streaming_active_ ? streaming_audio_packets_.load(std::memory_order_relaxed)
                                : writer_final.audio_samples_written,
        (std::numeric_limits<uint32_t>::max)()));
#else
    diagnostics_stop.audio_packets = static_cast<uint32_t>((std::min<uint64_t>)(
        writer_final.audio_samples_written, (std::numeric_limits<uint32_t>::max)()));
#endif
    diagnostics_stop.encoder_drain_complete = encoder_drain_ok;
    diagnostics_stop.encoder_pending_inputs = encoder_pending_inputs;
    diagnostics_stop.encoder_deferred_inputs_pending = encoder_final_state.deferred_inputs_pending;
    diagnostics_stop.encoder_deferred_inputs_high_watermark = encoder_final_state.deferred_inputs_high_watermark;
    diagnostics_stop.encoder_inputs_offered = encoder_final_state.input_samples_offered;
    diagnostics_stop.encoder_inputs_accepted = encoder_final_state.input_samples_accepted;
    diagnostics_stop.encoder_outputs_produced = encoder_final_state.output_samples_produced;
    diagnostics_stop.encoder_inputs_not_accepted = encoder_final_state.input_samples_not_accepted;
    const auto backpressure = encoder_backpressure_metrics_.snapshot();
    diagnostics_stop.encoder_input_backpressure_attempts = backpressure.attempts;
    diagnostics_stop.encoder_input_backpressure_timeouts = backpressure.timeouts;
    diagnostics_stop.encoder_input_backpressure_recoveries = backpressure.recoveries;
    diagnostics_stop.encoder_input_backpressure_cancellations = backpressure.cancellations;
    diagnostics_stop.encoder_input_backpressure_failures = backpressure.failures;
    diagnostics_stop.encoder_input_backpressure_max_wait_us = backpressure.max_wait_us;
    diagnostics_stop.encoder_input_backpressure_p95_wait_us = backpressure.wait_us.p95_upper_us;
    diagnostics_stop.encoder_input_errors = encoder_final_state.input_errors;
    diagnostics_stop.encoder_inputs_deferred = encoder_final_state.input_samples_deferred_without_event;
    diagnostics_stop.encoder_inputs_abandoned = encoder_final_state.pending_inputs_abandoned;
    diagnostics_stop.encoder_inputs_retried = encoder_final_state.input_samples_retried;
    diagnostics_stop.encoder_timestamp_errors = encoder_final_state.output_timestamp_errors;
    diagnostics_stop.encoder_input_preparation_errors = encoder_final_state.input_preparation_errors;
    diagnostics_stop.encoder_output_errors = encoder_final_state.output_errors;
    diagnostics_stop.encoder_scheduler_errors = encoder_final_state.scheduler_errors;
    diagnostics_stop.encoder_input_accounting_errors = encoder_final_state.input_accounting_errors;
    diagnostics_stop.encoder_drain_samples = encoder_drain_samples;
    diagnostics_stop.encoder_drain_ms = encoder_drain_ms;
    diagnostics_stop.finalize_ms = finalize_ms;

    // Drop idle capture, audio endpoint and encoder state after their final
    // counters have been captured. A later session initializes them afresh.
    audio_->shutdown();
    loopback_audio_->shutdown();

    // Wait for queued session events so logger failures are reflected in the
    // outcome. The diagnostic writer itself is bounded and this wait is bounded.
    if (!flush_persistent_log(std::chrono::seconds(2))) {
        diagnostics_stop.diagnostic_log_dropped = 1;
    } else {
        const uint64_t dropped_now = persistent_log_dropped_count();
        diagnostics_stop.diagnostic_log_dropped = dropped_now >= diagnostic_log_dropped_at_start_
            ? dropped_now - diagnostic_log_dropped_at_start_ : dropped_now;
    }

    RecordingOutcomeInputs outcome_input;
    outcome_input.finalized = finalized;
    outcome_input.encoder_drain_complete = encoder_drain_ok;
    outcome_input.frame_drops = diagnostics_stop.frames_dropped;
    outcome_input.video_scheduled_frame_drops = diagnostics_stop.video_scheduled_frame_drops;
    outcome_input.video_unsubmitted_frames = diagnostics_stop.video_unsubmitted_frames;
    outcome_input.capture_resize_failures = diagnostics_stop.capture_resize_failures;
    outcome_input.capture_texture_acquisition_failures = diagnostics_stop.capture_texture_acquisition_failures;
    outcome_input.video_write_failures = diagnostics_stop.video_write_failures;
    outcome_input.video_queue_rejections = diagnostics_stop.video_queue_rejections;
    outcome_input.audio_queue_drops = diagnostics_stop.audio_queue_drops;
    outcome_input.audio_resampler_failures = diagnostics_stop.audio_resampler_failures;
    outcome_input.audio_write_failures = diagnostics_stop.audio_write_failures;
    outcome_input.audio_queue_rejections = diagnostics_stop.audio_queue_rejections;
    outcome_input.writer_invalid_sample_rejections = diagnostics_stop.writer_invalid_sample_rejections;
    outcome_input.terminal_pipeline_failures = diagnostics_stop.terminal_pipeline_failures;
    outcome_input.audio_source_start_failures = diagnostics_stop.audio_source_start_failures;
    outcome_input.audio_mixer_dropped_packets = diagnostics_stop.audio_mixer_dropped_packets;
    outcome_input.audio_mixer_rejected_packets = diagnostics_stop.audio_mixer_rejected_packets;
    outcome_input.audio_mixer_late_packet_frames = diagnostics_stop.audio_mixer_late_packet_frames;
    outcome_input.encoder_inputs_not_accepted = diagnostics_stop.encoder_inputs_not_accepted;
    outcome_input.encoder_input_errors = diagnostics_stop.encoder_input_errors;
    outcome_input.encoder_inputs_deferred = diagnostics_stop.encoder_inputs_deferred;
    outcome_input.encoder_inputs_abandoned = diagnostics_stop.encoder_inputs_abandoned;
    outcome_input.encoder_timestamp_errors = diagnostics_stop.encoder_timestamp_errors;
    outcome_input.encoder_input_preparation_errors = diagnostics_stop.encoder_input_preparation_errors;
    outcome_input.encoder_output_errors = diagnostics_stop.encoder_output_errors;
    outcome_input.encoder_scheduler_errors = diagnostics_stop.encoder_scheduler_errors;
    outcome_input.encoder_input_accounting_errors = diagnostics_stop.encoder_input_accounting_errors;
    outcome_input.encoder_pending_inputs = diagnostics_stop.encoder_pending_inputs;
    outcome_input.warnings = diagnostics_stop.diagnostic_log_dropped +
        pipeline_stall_events_.load(std::memory_order_relaxed);
    const RecordingOutcome outcome = classify_recording_outcome(outcome_input);
    last_recording_outcome_.store(outcome, std::memory_order_release);
    diagnostics_stop.status = recording_outcome_name(outcome);
    if (outcome == RecordingOutcome::Incomplete) {
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
        if (local_recording_active_ && local_output_failed_ &&
            cloud_streaming_active_ && cloud_finalized && !cloud_output_failed_) {
            // The per-destination result was already reported above.
        } else if (cloud_streaming_active_ && !local_recording_active_) {
            notify_warning(finalized
                ? L"YouTube received a stream with media loss. Review the live archive before relying on it."
                : L"The YouTube stream stopped with an error; check YouTube Studio for any recoverable archive.");
        } else if (cloud_streaming_active_ && local_recording_active_) {
            notify_warning(L"One or more outputs are incomplete. Review the local file and YouTube Studio; remote archive completeness is unverified.");
        } else
#endif
        {
        if (finalized && has_only_scheduled_video_deadline_misses(outcome_input)) {
            const uint64_t missed = diagnostics_stop.video_scheduled_frame_drops;
            notify_warning(L"The MP4 was saved, but " + std::to_wstring(missed) +
                (missed == 1 ? L" scheduled video frame deadline was missed. "
                             : L" scheduled video frame deadlines were missed. ") +
                L"File: " + current_output_path_ + L" Diagnostics: " + diagnostics_.path());
        }
        else if (finalized && (diagnostics_stop.audio_mixer_dropped_packets != 0 ||
                               diagnostics_stop.audio_mixer_rejected_packets != 0 ||
                               diagnostics_stop.audio_mixer_late_packet_frames != 0)) {
            notify_warning(L"Recording saved with audio packet loss; video recording continued. File: " +
                current_output_path_ + L" Diagnostics: " + diagnostics_.path());
        }
        else if (finalized) {
            notify_warning(L"Recording saved with media loss; review before relying on it. File: " +
                current_output_path_ + L" Diagnostics: " + diagnostics_.path());
        }
        }
    } else if (outcome == RecordingOutcome::FailedPartialKept) {
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
        if (cloud_streaming_active_ && local_recording_active_ &&
            cloud_finalized && !cloud_output_failed_) {
            // The local partial-file condition was already reported above.
        } else if (cloud_streaming_active_ && !local_recording_active_) {
            notify_error(L"The YouTube stream did not finalize. Check YouTube Studio for a recoverable archive.");
        } else if (cloud_streaming_active_ && local_recording_active_) {
            notify_error(L"The local MP4 is incomplete. Check YouTube Studio separately; remote archive availability is not verified.");
        } else
#endif
        {
        notify_error(L"Recording could not be fully finalized. Partial file retained for inspection; it may be empty or unplayable: " +
            current_partial_path_ + L" Diagnostics: " + diagnostics_.path());
        }
    }

    diagnostics_.write_stop(diagnostics_stop);
    SR_LOG_INFO(L"Recording stopped. Encoded: %u frames, audio pkts: %u",
                frames_encoded_.load(), audio_written_.load());
    if (!flush_persistent_log(std::chrono::seconds(2))) {
        OutputDebugStringW(L"[SR][WARN] Persistent diagnostics did not flush within 2 seconds.\n");
    }

    clear_persistent_log_path();
    machine_.transition(SessionEvent::Finalized);
    stopping_from_pause_.store(false, std::memory_order_release);
    bool transcription_started = false;
    if (automatic_transcription_enabled_ && finalized && !retained_audio_path_.empty()) {
        const auto retained = retained_audio_.snapshot();
        std::string retention_error;
        if (!write_aac_adts(retained_audio_path_, retained, retained_audio_format_,
                            &retention_error)) {
            notify_status(L"Transcription unavailable: retained AAC is incomplete or could not be written.");
            SR_LOG_WARN(L"ASR audio sidecar not created: %S", retention_error.c_str());
        } else {
            transcription_started = transcription_job_.start(retained_audio_path_,
                [this](const std::wstring& status) { notify_status(status); });
            if (!transcription_started)
                notify_status(L"Transcription is already running; retained AAC is ready for retry.");
        }
    }
    if (!transcription_started && !automatic_transcription_enabled_)
        notify_status(L"Idle");
    return true;
}

void SessionController::start_diagnostics_monitor() {
    diagnostics_started_ = std::chrono::steady_clock::now();
    diagnostics_monitor_running_.store(true, std::memory_order_release);
    diagnostics_thread_ = std::thread(&SessionController::diagnostics_monitor_loop, this);
}

void SessionController::stop_diagnostics_monitor() {
    diagnostics_monitor_running_.store(false, std::memory_order_release);
    diagnostics_wait_cv_.notify_all();
    if (diagnostics_thread_.joinable() &&
        diagnostics_thread_.get_id() != std::this_thread::get_id()) {
        diagnostics_thread_.join();
    }
}

void SessionController::diagnostics_monitor_loop() {
    std::unique_lock<std::mutex> wait_lock(diagnostics_wait_mutex_);
    constexpr auto kMonitorInterval = std::chrono::seconds(5);
    constexpr auto kHeartbeatInterval = std::chrono::seconds(30);
    auto last_heartbeat = diagnostics_started_;
    bool write_stall_reported = false;
    uint32_t last_encoded = 0;
    uint32_t last_audio_drops = 0;
    ULONGLONG last_video_progress_ms = GetTickCount64();
    const ULONGLONG diagnostics_start_ms = last_video_progress_ms;
    ULONGLONG last_resource_sample_ms = last_video_progress_ms;
    uint64_t last_process_cpu_100ns = 0;
    const bool have_initial_cpu_sample = process_cpu_time_100ns(last_process_cpu_100ns);
    bool have_previous_cpu_sample = have_initial_cpu_sample;
    SYSTEM_INFO system_info{};
    GetSystemInfo(&system_info);
    const uint32_t logical_processors = (std::max)(1u,
        static_cast<uint32_t>(system_info.dwNumberOfProcessors));
    uint32_t last_captured_frames = 0;
    uint32_t last_written_frames = 0;
    uint32_t last_duplicate_frames = 0;
    uint32_t last_dropped_frames = 0;
    uint32_t last_capture_queue_drops = 0;

    ComPtr<IDXGIAdapter3> perf_adapter3;
    if (probe_.d3d_device) {
        ComPtr<IDXGIDevice> dxgi_device;
        if (SUCCEEDED(probe_.d3d_device.As(&dxgi_device)) && dxgi_device) {
            ComPtr<IDXGIAdapter> adapter;
            if (SUCCEEDED(dxgi_device->GetAdapter(&adapter)) && adapter) {
                adapter.As(&perf_adapter3);
            }
        }
    }

    while (diagnostics_monitor_running_.load(std::memory_order_acquire)) {
        if (diagnostics_wait_cv_.wait_for(wait_lock, kMonitorInterval, [this]() {
                return !diagnostics_monitor_running_.load(std::memory_order_acquire);
            })) {
            break;
        }

        wait_lock.unlock();
        const uint64_t write_started = muxer_ ? muxer_->active_write_started_ms() : 0;
        const uint64_t now_ms = GetTickCount64();
        if (perf_adapter3) {
            DXGI_QUERY_VIDEO_MEMORY_INFO local_info{};
            DXGI_QUERY_VIDEO_MEMORY_INFO nonlocal_info{};
            const HRESULT local_hr = perf_adapter3->QueryVideoMemoryInfo(
                0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local_info);
            const HRESULT nonlocal_hr = perf_adapter3->QueryVideoMemoryInfo(
                0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonlocal_info);
            if (SUCCEEDED(local_hr) && SUCCEEDED(nonlocal_hr)) {
                gpu_local_usage_bytes_.store(local_info.CurrentUsage, std::memory_order_relaxed);
                gpu_local_budget_bytes_.store(local_info.Budget, std::memory_order_relaxed);
                gpu_nonlocal_usage_bytes_.store(nonlocal_info.CurrentUsage, std::memory_order_relaxed);
                gpu_nonlocal_budget_bytes_.store(nonlocal_info.Budget, std::memory_order_relaxed);
                gpu_memory_sample_tick_ms_.store(now_ms, std::memory_order_relaxed);
                gpu_memory_sample_available_.store(true, std::memory_order_relaxed);
            }
        }
        const uint64_t resource_interval_ms = now_ms >= last_resource_sample_ms
            ? now_ms - last_resource_sample_ms : 0;
        uint64_t process_cpu_pct_milli = 0;
        bool process_cpu_sample_available = false;
        uint64_t current_process_cpu_100ns = 0;
        if (process_cpu_time_100ns(current_process_cpu_100ns)) {
            const uint64_t elapsed_ms = now_ms - last_resource_sample_ms;
            if (have_previous_cpu_sample && elapsed_ms > 0 &&
                current_process_cpu_100ns >= last_process_cpu_100ns) {
                const uint64_t cpu_delta_100ns = current_process_cpu_100ns - last_process_cpu_100ns;
                const double denominator = static_cast<double>(elapsed_ms) * 10'000.0 * logical_processors;
                process_cpu_pct_milli = static_cast<uint64_t>(
                    (static_cast<double>(cpu_delta_100ns) * 100'000.0 / denominator) + 0.5);
                process_cpu_sample_available = true;
            }
            last_process_cpu_100ns = current_process_cpu_100ns;
            have_previous_cpu_sample = true;
        } else {
            have_previous_cpu_sample = false;
        }
        last_resource_sample_ms = now_ms;

        PROCESS_MEMORY_COUNTERS_EX process_memory{};
        process_memory.cb = sizeof(process_memory);
        const bool process_memory_available = GetProcessMemoryInfo(
            GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&process_memory),
            sizeof(process_memory)) != FALSE;
        MEMORYSTATUSEX system_memory{};
        system_memory.dwLength = sizeof(system_memory);
        const bool system_memory_available = GlobalMemoryStatusEx(&system_memory) != FALSE;
        SYSTEM_POWER_STATUS power_status{};
        const bool power_status_available = GetSystemPowerStatus(&power_status) != FALSE;

        const uint64_t mb = 1024ull * 1024ull;
        const bool gpu_memory_available = gpu_memory_sample_available_.load(std::memory_order_relaxed);
        const uint64_t gpu_local_usage = gpu_local_usage_bytes_.load(std::memory_order_relaxed);
        const uint64_t gpu_local_budget = gpu_local_budget_bytes_.load(std::memory_order_relaxed);
        const uint64_t gpu_nonlocal_usage = gpu_nonlocal_usage_bytes_.load(std::memory_order_relaxed);
        const uint64_t gpu_nonlocal_budget = gpu_nonlocal_budget_bytes_.load(std::memory_order_relaxed);
        const uint64_t gpu_sample_tick_ms = gpu_memory_sample_tick_ms_.load(std::memory_order_relaxed);
        const uint64_t gpu_sample_age_ms = gpu_memory_available && now_ms >= gpu_sample_tick_ms
            ? now_ms - gpu_sample_tick_ms : 0;
        const std::wstring gpu_fields = format_dxgi_memory_fields(
            gpu_memory_available, gpu_sample_age_ms, gpu_local_usage, gpu_local_budget,
            gpu_nonlocal_usage, gpu_nonlocal_budget);
        const uint32_t captured_frames = capture_ ? capture_->frames_captured() : 0;
        const auto writer_live = muxer_ ? muxer_->snapshot() : MuxWriter::StatsSnapshot{};
        const uint32_t written_frames = static_cast<uint32_t>((std::min<uint64_t>)(
            writer_live.video_samples_written, (std::numeric_limits<uint32_t>::max)()));
        const uint32_t dropped_frames = capture_ ? capture_->frames_dropped() : 0;
        const uint32_t capture_queue_drops = capture_ ? capture_->queue_drops() : 0;
        const uint32_t cadence_rejections = capture_ ? capture_->cadence_rejections() : 0;
        const uint64_t conversion_samples = capture_ ? capture_->conversion_submission_samples() : 0;
        const uint64_t conversion_total_us = capture_ ? capture_->conversion_submission_total_us() : 0;
        const uint64_t conversion_max_us = capture_ ? capture_->conversion_submission_max_us() : 0;
        const auto conversion_latency = capture_ ? capture_->conversion_submission_latency()
                                                 : LatencyHistogram::Snapshot{};
        const size_t video_queue_size = frame_queue_ ? frame_queue_->size() : 0;
        const size_t video_queue_high = frame_queue_ ? frame_queue_->high_watermark() : 0;
        const size_t mic_queue_size = audio_queue_ ? audio_queue_->size() : 0;
        const size_t mic_queue_high = audio_queue_ ? audio_queue_->high_watermark() : 0;
        const size_t loopback_queue_size = loopback_queue_ ? loopback_queue_->size() : 0;
        const size_t loopback_queue_high = loopback_queue_ ? loopback_queue_->high_watermark() : 0;
        const auto live_telemetry = telemetry_.snapshot(
            0, power_state_monitor_.snapshot().source);
        const uint32_t capture_fps_milli = resource_interval_ms > 0
            ? static_cast<uint32_t>((static_cast<uint64_t>(captured_frames - last_captured_frames) * 1'000'000ull) / resource_interval_ms)
            : 0;
        const uint32_t written_fps_milli = resource_interval_ms > 0
            ? static_cast<uint32_t>((static_cast<uint64_t>(written_frames - last_written_frames) * 1'000'000ull) / resource_interval_ms)
            : 0;
        const uint32_t capture_drop_delta = dropped_frames - last_dropped_frames;
        const uint32_t capture_queue_drop_delta = capture_queue_drops - last_capture_queue_drops;
        const uint32_t duplicate_video_delta = live_telemetry.dup_frames - last_duplicate_frames;
        const auto encoder_metrics = encoder_ ? encoder_->diagnostics_snapshot()
                                              : VideoEncoder::DiagnosticsSnapshot{};
        const auto encode_timing = video_encode_timing_.snapshot();
        const auto video_mux_timing = video_mux_timing_.snapshot();
        const auto audio_mux_timing = audio_mux_timing_.snapshot();
        wchar_t resource_event[4096]{};
        _snwprintf_s(resource_event, _countof(resource_event), _TRUNCATE,
            L"event=resource_sample elapsed_s=%llu "
            L"process_cpu_available=%u process_cpu_pct_milli=%llu cpu_scope=process_normalized_to_logical_processors "
            L"process_memory_available=%u process_private_mb=%llu process_working_set_mb=%llu "
            L"system_memory_available=%u system_memory_load_pct=%lu system_physical_total_mb=%llu system_physical_available_mb=%llu "
            L"power_status_available=%u power_source=%s battery_percent=%d battery_state=%s "
            L"%s "
            L"capture_frames=%u capture_fps_milli=%u capture_drop_delta=%u capture_queue_drop_delta=%u "
            L"capture_cadence_rejections=%u conversion_submit_samples=%llu conversion_submit_avg_us=%llu conversion_submit_max_us=%llu conversion_submit_p50_us=%llu conversion_submit_p95_us=%llu conversion_submit_p99_us=%llu "
            L"video_queue_depth=%llu video_queue_high_watermark=%llu mic_queue_depth=%llu mic_queue_high_watermark=%llu "
            L"loopback_queue_depth=%llu loopback_queue_high_watermark=%llu "
            L"video_samples_written=%u video_write_fps_milli=%u duplicate_video_delta=%u "
            L"mft_input_offered=%llu mft_input_accepted=%llu mft_input_not_accepted=%llu "
            L"mft_input_deferred_no_event=%llu mft_input_errors=%llu mft_output_samples=%llu mft_output_waits=%llu "
            L"mft_input_pending=%llu mft_input_pending_high_watermark=%llu "
            L"mft_deferred_pending=%llu mft_deferred_high_watermark=%llu "
            L"mft_input_retried=%llu mft_output_timestamp_errors=%llu "
            L"encode_timing_samples=%llu encode_avg_us=%llu encode_max_us=%llu encode_p50_us=%llu encode_p95_us=%llu encode_p99_us=%llu "
            L"video_enqueue_samples=%llu video_enqueue_avg_us=%llu video_enqueue_max_us=%llu video_enqueue_p50_us=%llu video_enqueue_p95_us=%llu video_enqueue_p99_us=%llu "
            L"audio_enqueue_samples=%llu audio_enqueue_avg_us=%llu audio_enqueue_max_us=%llu audio_enqueue_p50_us=%llu audio_enqueue_p95_us=%llu audio_enqueue_p99_us=%llu "
            L"diagnostic_log_dropped=%llu",
            static_cast<unsigned long long>((now_ms - diagnostics_start_ms) / 1000),
            process_cpu_sample_available ? 1u : 0u,
            static_cast<unsigned long long>(process_cpu_pct_milli),
            process_memory_available ? 1u : 0u,
            static_cast<unsigned long long>(process_memory_available ? process_memory.PrivateUsage / mb : 0),
            static_cast<unsigned long long>(process_memory_available ? process_memory.WorkingSetSize / mb : 0),
            system_memory_available ? 1u : 0u,
            system_memory_available ? system_memory.dwMemoryLoad : 0,
            static_cast<unsigned long long>(system_memory_available ? system_memory.ullTotalPhys / mb : 0),
            static_cast<unsigned long long>(system_memory_available ? system_memory.ullAvailPhys / mb : 0),
            power_status_available ? 1u : 0u,
            power_status_available ? power_source_label(power_status.ACLineStatus) : L"unknown",
            power_status_available && power_status.BatteryLifePercent != 255
                ? static_cast<int>(power_status.BatteryLifePercent) : -1,
            power_status_available ? battery_state_label(power_status.BatteryFlag) : L"unknown",
            gpu_fields.c_str(),
            captured_frames, capture_fps_milli, capture_drop_delta, capture_queue_drop_delta,
            cadence_rejections,
            static_cast<unsigned long long>(conversion_samples),
            static_cast<unsigned long long>(conversion_samples ? conversion_total_us / conversion_samples : 0),
            static_cast<unsigned long long>(conversion_max_us),
            static_cast<unsigned long long>(conversion_latency.p50_upper_us),
            static_cast<unsigned long long>(conversion_latency.p95_upper_us),
            static_cast<unsigned long long>(conversion_latency.p99_upper_us),
            static_cast<unsigned long long>(video_queue_size),
            static_cast<unsigned long long>(video_queue_high),
            static_cast<unsigned long long>(mic_queue_size),
            static_cast<unsigned long long>(mic_queue_high),
            static_cast<unsigned long long>(loopback_queue_size),
            static_cast<unsigned long long>(loopback_queue_high),
            written_frames, written_fps_milli, duplicate_video_delta,
            static_cast<unsigned long long>(encoder_metrics.input_samples_offered),
            static_cast<unsigned long long>(encoder_metrics.input_samples_accepted),
            static_cast<unsigned long long>(encoder_metrics.input_samples_not_accepted),
            static_cast<unsigned long long>(encoder_metrics.input_samples_deferred_without_event),
            static_cast<unsigned long long>(encoder_metrics.input_errors),
            static_cast<unsigned long long>(encoder_metrics.output_samples_produced),
            static_cast<unsigned long long>(encoder_metrics.output_waits_for_input),
            static_cast<unsigned long long>(encoder_metrics.pending_inputs),
            static_cast<unsigned long long>(encoder_metrics.pending_inputs_high_watermark),
            static_cast<unsigned long long>(encoder_metrics.deferred_inputs_pending),
            static_cast<unsigned long long>(encoder_metrics.deferred_inputs_high_watermark),
            static_cast<unsigned long long>(encoder_metrics.input_samples_retried),
            static_cast<unsigned long long>(encoder_metrics.output_timestamp_errors),
            static_cast<unsigned long long>(encode_timing.samples),
            static_cast<unsigned long long>(encode_timing.samples ? encode_timing.total_us / encode_timing.samples : 0),
            static_cast<unsigned long long>(encode_timing.max_us),
            static_cast<unsigned long long>(encode_timing.p50_upper_us),
            static_cast<unsigned long long>(encode_timing.p95_upper_us),
            static_cast<unsigned long long>(encode_timing.p99_upper_us),
            static_cast<unsigned long long>(video_mux_timing.samples),
            static_cast<unsigned long long>(video_mux_timing.samples ? video_mux_timing.total_us / video_mux_timing.samples : 0),
            static_cast<unsigned long long>(video_mux_timing.max_us),
            static_cast<unsigned long long>(video_mux_timing.p50_upper_us),
            static_cast<unsigned long long>(video_mux_timing.p95_upper_us),
            static_cast<unsigned long long>(video_mux_timing.p99_upper_us),
            static_cast<unsigned long long>(audio_mux_timing.samples),
            static_cast<unsigned long long>(audio_mux_timing.samples ? audio_mux_timing.total_us / audio_mux_timing.samples : 0),
            static_cast<unsigned long long>(audio_mux_timing.max_us),
            static_cast<unsigned long long>(audio_mux_timing.p50_upper_us),
            static_cast<unsigned long long>(audio_mux_timing.p95_upper_us),
            static_cast<unsigned long long>(audio_mux_timing.p99_upper_us),
            static_cast<unsigned long long>(persistent_log_dropped_count()));
        diagnostics_.write_event(resource_event);
        if (muxer_) {
            const auto& writer = writer_live;
            const uint64_t active_write_age_ms =
                writer.active_write_started_ms != 0 && now_ms >= writer.active_write_started_ms
                    ? now_ms - writer.active_write_started_ms : 0;
            diagnostics_.write_event(
                L"event=writer_sample elapsed_s=" +
                std::to_wstring((now_ms - diagnostics_start_ms) / 1000) +
                L" queue_packets=" + std::to_wstring(writer.queue.packet_count) +
                L" queue_high_packets=" + std::to_wstring(writer.queue.packet_high_watermark) +
                L" queue_bytes=" + std::to_wstring(writer.queue.queued_bytes) +
                L" queue_high_bytes=" + std::to_wstring(writer.queue.queued_bytes_high_watermark) +
                L" queue_allocated_bytes=" + std::to_wstring(writer.queue.queued_allocated_bytes) +
                L" queue_high_allocated_bytes=" +
                    std::to_wstring(writer.queue.queued_allocated_bytes_high_watermark) +
                L" total_allocated_bytes_high_watermark=" +
                    std::to_wstring(writer.queue.total_allocated_bytes_high_watermark) +
                L" video_span_100ns=" + std::to_wstring(writer.queue.video_span_100ns) +
                L" audio_span_100ns=" + std::to_wstring(writer.queue.audio_span_100ns) +
                L" stream_span_high_watermark_100ns=" +
                    std::to_wstring(writer.queue.stream_span_high_watermark_100ns) +
                L" accepted=" + std::to_wstring(writer.samples_enqueued) +
                L" written=" + std::to_wstring(writer.samples_written) +
                L" video_written=" + std::to_wstring(writer.video_samples_written) +
                L" audio_written=" + std::to_wstring(writer.audio_samples_written) +
                L" rejected=" + std::to_wstring(writer.queue.rejected_packets) +
                L" discarded=" + std::to_wstring(writer.queue.discarded_packets) +
                L" failures=" + std::to_wstring(writer.write_failures) +
                L" active_write_age_ms=" + std::to_wstring(active_write_age_ms) +
                L" active_sample_bytes=" + std::to_wstring(writer.active_sample_bytes) +
                L" active_sample_allocated_bytes=" +
                    std::to_wstring(writer.active_sample_allocated_bytes) +
                L" write_avg_us=" + std::to_wstring(writer.samples_written
                    ? writer.write_total_us / writer.samples_written : 0) +
                L" write_max_us=" + std::to_wstring(writer.write_max_us) +
                L" write_p50_us=" + std::to_wstring(writer.write_latency.p50_upper_us) +
                L" write_p95_us=" + std::to_wstring(writer.write_latency.p95_upper_us) +
                L" write_p99_us=" + std::to_wstring(writer.write_latency.p99_upper_us) +
                L" healthy=" + std::to_wstring(writer.failed ? 0 : 1));
        }
        const auto async_wait = encoder_metrics.async_event_wait_us;
        const auto async_queue_wait = encoder_metrics.async_input_queue_residence_us;
        const auto async_input_time = encoder_metrics.async_process_input_us;
        const auto async_output_time = encoder_metrics.async_process_output_us;
        const auto async_output_latency = encoder_metrics.async_accept_to_output_us;
        diagnostics_.write_event(
            L"event=encoder_async_sample elapsed_s=" + std::to_wstring((now_ms - diagnostics_start_ms) / 1000) +
            L" need_input_events=" + std::to_wstring(encoder_metrics.async_need_input_events) +
            L" have_output_events=" + std::to_wstring(encoder_metrics.async_have_output_events) +
            L" worker_wakeups=" + std::to_wstring(encoder_metrics.async_worker_wakeups) +
            L" input_queue_depth=" + std::to_wstring(encoder_metrics.deferred_inputs_pending) +
            L" input_queue_high_watermark=" + std::to_wstring(encoder_metrics.deferred_inputs_high_watermark) +
            L" output_queue_high_watermark=" + std::to_wstring(encoder_metrics.async_output_queue_high_watermark) +
            L" output_buffer_capacity_high_watermark=" +
            std::to_wstring(encoder_metrics.async_output_buffer_capacity_high_watermark) +
            L" input_credit_high_watermark=" + std::to_wstring(encoder_metrics.async_input_credit_high_watermark) +
            L" event_wait_p95_us=" + std::to_wstring(async_wait.p95_upper_us) +
            L" input_queue_residence_p95_us=" + std::to_wstring(async_queue_wait.p95_upper_us) +
            L" process_input_p95_us=" + std::to_wstring(async_input_time.p95_upper_us) +
            L" process_output_p95_us=" + std::to_wstring(async_output_time.p95_upper_us) +
            L" accepted_to_output_p95_us=" + std::to_wstring(async_output_latency.p95_upper_us));
        last_captured_frames = captured_frames;
        last_written_frames = written_frames;
        last_duplicate_frames = live_telemetry.dup_frames;
        last_dropped_frames = dropped_frames;
        last_capture_queue_drops = capture_queue_drops;

        const uint32_t encoded_now = frames_encoded_.load(std::memory_order_relaxed);
        const bool recording = machine_.is_recording();
        if (!recording || encoded_now != last_encoded) {
            last_encoded = encoded_now;
            last_video_progress_ms = now_ms;
        }
        const bool write_blocked = write_started != 0 && now_ms >= write_started &&
                                   now_ms - write_started >= 10'000;
        const bool video_stalled = now_ms >= last_video_progress_ms &&
                                   now_ms - last_video_progress_ms >= 20'000 &&
                                   (audio_written_.load(std::memory_order_relaxed) > 0 ||
                                    (capture_ && capture_->frames_captured() > 0));
        const uint64_t active_session_elapsed_ms = static_cast<uint64_t>(
            (std::max)(int64_t{0}, sync_.now_pts()) / 10'000);
        const bool startup_video_stalled = recording && startup_video_timeout_elapsed(
            media_timeline_started_.load(std::memory_order_acquire),
            active_session_elapsed_ms, 20'000);
        const auto callback_stage = capture_ ? capture_->frame_callback_stage()
                                             : CaptureEngine::FrameCallbackStage::Idle;
        const uint64_t callback_age = capture_ ? capture_->frame_callback_age_ms() : 0;
        const bool callback_stalled = callback_stage != CaptureEngine::FrameCallbackStage::Idle &&
                                      callback_age >= 20'000;
        const uint32_t current_audio_drops = (audio_ ? audio_->queue_drops() : 0) +
                                             (loopback_audio_ ? loopback_audio_->queue_drops() : 0);
        const uint32_t audio_drop_delta = current_audio_drops > last_audio_drops
            ? current_audio_drops - last_audio_drops : 0;
        const bool audio_lost = recording && audio_drop_delta != 0;
        last_audio_drops = current_audio_drops;
        if (!write_stall_reported && recording &&
            (write_blocked || video_stalled || startup_video_stalled || callback_stalled || audio_lost)) {
            write_stall_reported = true;
            pipeline_stall_events_.fetch_add(1, std::memory_order_relaxed);
            const wchar_t* failure_stage = L"watchdog_video_stall";
            std::wstring failure_detail;
            if (audio_lost) {
                failure_stage = L"watchdog_audio_queue_loss";
                failure_detail = L"audio_drops=" + std::to_wstring(current_audio_drops) +
                    L" audio_drop_delta=" + std::to_wstring(audio_drop_delta);
            } else if (startup_video_stalled) {
                LARGE_INTEGER watchdog_qpc{}, qpc_frequency{};
                QueryPerformanceCounter(&watchdog_qpc);
                QueryPerformanceFrequency(&qpc_frequency);
                const int64_t request_qpc = recording_request_qpc_.load(std::memory_order_acquire);
                const uint64_t request_to_watchdog_ms = request_qpc > 0 &&
                    watchdog_qpc.QuadPart >= request_qpc && qpc_frequency.QuadPart > 0
                    ? static_cast<uint64_t>(static_cast<long double>(watchdog_qpc.QuadPart - request_qpc) *
                                            1'000.0L / qpc_frequency.QuadPart)
                    : 0;
                failure_stage = L"watchdog_initial_video_timeout";
                failure_detail = L"media_origin_unavailable request_to_watchdog_ms=" +
                    std::to_wstring(request_to_watchdog_ms) + L" monitor_elapsed_ms=" +
                    std::to_wstring(now_ms - diagnostics_start_ms) + L" active_session_elapsed_ms=" +
                    std::to_wstring(active_session_elapsed_ms) + L" timeout_active_ms=20000";
            } else if (write_blocked) {
                failure_stage = L"watchdog_mux_write_stall";
                failure_detail = L"active_write_elapsed_ms=" +
                    std::to_wstring(now_ms - write_started);
            } else if (callback_stalled) {
                failure_stage = L"watchdog_capture_callback_stall";
                failure_detail = L"capture_stage=" +
                    std::wstring(capture_stage_label(callback_stage)) + L" elapsed_ms=" +
                    std::to_wstring(callback_age);
            } else {
                failure_stage = L"watchdog_video_output_stall";
                failure_detail = L"no_video_progress_ms=" +
                    std::to_wstring(now_ms - last_video_progress_ms);
            }
            report_recording_loss(failure_stage, failure_detail);
        }
        const auto monitor_now = std::chrono::steady_clock::now();
        if (monitor_now - last_heartbeat < kHeartbeatInterval) {
            wait_lock.lock();
            continue;
        }
        last_heartbeat = monitor_now;
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            monitor_now - diagnostics_started_).count();
        const auto stage = diagnostics_stage_.load(std::memory_order_relaxed);
        const uint32_t captured = capture_ ? capture_->frames_captured() : 0;
        const uint32_t encoded = frames_encoded_.load(std::memory_order_relaxed);
        const uint32_t dropped = capture_ ? capture_->frames_dropped() : 0;
        const uint32_t queue_drops = capture_ ? capture_->queue_drops() : 0;
        const size_t video_queue = frame_queue_ ? frame_queue_->size() : 0;
        const size_t mic_queue = audio_queue_ ? audio_queue_->size() : 0;
        const size_t loopback_queue = loopback_queue_ ? loopback_queue_->size() : 0;
        const uint32_t audio_drops = (audio_ ? audio_->queue_drops() : 0) +
                                     (loopback_audio_ ? loopback_audio_->queue_drops() : 0);
        const uint32_t audio_packets = audio_written_.load(std::memory_order_relaxed);
        const auto capture_stage = capture_
            ? capture_->frame_callback_stage()
            : CaptureEngine::FrameCallbackStage::Idle;
        const uint64_t capture_stage_age_ms = capture_ ? capture_->frame_callback_age_ms() : 0;
        uint64_t partial_bytes = 0;
        WIN32_FILE_ATTRIBUTE_DATA file_data{};
        if (GetFileAttributesExW(current_partial_path_.c_str(), GetFileExInfoStandard, &file_data)) {
            ULARGE_INTEGER size{};
            size.HighPart = file_data.nFileSizeHigh;
            size.LowPart = file_data.nFileSizeLow;
            partial_bytes = size.QuadPart;
        }

        wchar_t event[1024]{};
        _snwprintf_s(event, _countof(event), _TRUNCATE,
                     L"event=heartbeat elapsed_s=%lld stage=%s "
                     L"captured=%u encoded=%u dropped=%u queue_drops=%u "
                     L"video_queue=%llu mic_queue=%llu loopback_queue=%llu "
                     L"audio_drops=%u audio_packets=%u partial_bytes=%llu "
                     L"video_pts_100ns=%lld audio_pts_100ns=%lld "
                     L"capture_callback=%s capture_callback_age_ms=%llu",
                     static_cast<long long>(elapsed), diagnostics_stage_label(stage),
                     captured, encoded, dropped, queue_drops,
                     static_cast<unsigned long long>(video_queue),
                     static_cast<unsigned long long>(mic_queue),
                     static_cast<unsigned long long>(loopback_queue),
                     audio_drops, audio_packets,
                     static_cast<unsigned long long>(partial_bytes),
                     static_cast<long long>(muxer_ ? muxer_->last_video_pts() : -1),
                     static_cast<long long>(muxer_ ? muxer_->last_audio_pts() : -1),
                     capture_stage_label(capture_stage),
                     static_cast<unsigned long long>(capture_stage_age_ms));
        diagnostics_.write_event(event);
        wait_lock.lock();
    }
}

bool SessionController::pause() {
    if (!machine_.transition_with_action(SessionEvent::Pause, [this] {
            // The state is not visible as Paused until the shared clock has
            // frozen at this operation's QPC boundary.
            sync_.pause();
            adaptive_resume_requested_.store(false, std::memory_order_release);
            return true;
        })) return false;
    pacer_reset_requested_.store(true, std::memory_order_release);
    pipeline_wake_->notify(PipelineWakeSource::Lifecycle);
    notify_status(L"Paused");
    return true;
}

bool SessionController::resume() {
    if (adaptive_recording_enabled_) {
        const bool queued = machine_.with_state_action(SessionState::Paused, [this] {
            bool expected = false;
            return adaptive_resume_requested_.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel);
        });
        if (!queued) return false;
        // The adaptive encode thread resumes the shared clock and scheduler
        // together after encoder capacity is available.
        pipeline_wake_->notify(PipelineWakeSource::Lifecycle);
        notify_status(L"Resuming...");
        return true;
    }
    if (!machine_.transition_with_action(SessionEvent::Resume, [this] {
            sync_.resume();
            return true;
        })) return false;
    pacer_reset_requested_.store(true, std::memory_order_release);
    pipeline_wake_->notify(PipelineWakeSource::Lifecycle);
    // Force an IDR keyframe on the next encoded frame so the resumed segment
    // is independently decodable and seeks work correctly after pause gaps.
    encoder_->request_keyframe();
    notify_status(media_timeline_started_.load(std::memory_order_acquire)
        ? L"Recording..." : L"Starting video...");
    return true;
}

void SessionController::set_muted(bool muted) {
    audio_->set_muted(muted);
}

bool SessionController::is_muted() const {
    return audio_->is_muted();
}

uint32_t SessionController::frames_captured()       const { return capture_->frames_captured(); }
uint32_t SessionController::frames_dropped()        const { return capture_->frames_dropped(); }
uint32_t SessionController::frames_encoded()        const { return frames_encoded_.load(); }
uint32_t SessionController::audio_packets_written() const { return audio_written_.load(); }
uint32_t SessionController::active_fps() const {
    return capture_ ? capture_->target_fps()
                    : (encoder_ ? encoder_->output_fps() : 0);
}

EncoderProfile SessionController::active_encoder_profile() const {
    EncoderProfile profile{};
    if (encoder_) {
        profile.width = encoder_->output_width();
        profile.height = encoder_->output_height();
        profile.bitrate_bps = encoder_->output_bitrate();
        profile.fps = active_fps();
    }
    return profile;
}

// T037: Build a full telemetry snapshot for the debug overlay
TelemetrySnapshot SessionController::telemetry_snapshot() const {
    uint32_t enc_mode = 0;
    if (encoder_) {
        switch (encoder_->mode()) {
            case EncoderMode::HardwareMFT:   enc_mode = 0; break;
            case EncoderMode::SoftwareMFT:   enc_mode = 1; break;
            case EncoderMode::SoftwareMFT720p: enc_mode = 2; break;
        }
    }
    // Update backlog counter from the live queue depth
    uint32_t backlog = frame_queue_ ? static_cast<uint32_t>(frame_queue_->size()) : 0;
    const_cast<TelemetryStore&>(telemetry_).set_backlog(backlog);
    const auto power = power_state_monitor_.snapshot();
    auto snapshot = telemetry_.snapshot(enc_mode, power.source);
    if (capture_) {
        snapshot.frames_captured = capture_->frames_captured();
        snapshot.frames_dropped += capture_->frames_dropped();
        snapshot.queue_drops = capture_->queue_drops();
    }
    return snapshot;
}

void SessionController::apply_power_state_change() {
    // Normal recording iterations only read the published generation. Snapshot
    // copies, mutexes, and transition-history work run solely after a change.
    (void)power_state_monitor_.poll_fallback_if_due();
    if (power_state_monitor_.generation() ==
        applied_power_snapshot_version_.load(std::memory_order_acquire)) return;

    auto changes = power_state_monitor_.take_changes();
    for (const auto& transition : changes.transitions) {
        diagnostics_.write_event(L"event=power_state_transition " +
            format_power_state_snapshot(transition));
    }
    const auto& power = changes.current;

    const auto previous = applied_power_snapshot_;
    applied_power_snapshot_ = power;
    applied_power_snapshot_version_.store(power.version, std::memory_order_release);

    const bool source_changed = previous.source != power.source;
    uint32_t target_fps = encoder_ ? encoder_->output_fps() : 0;
    if (source_changed && capture_ && encoder_) {
        target_fps = RecordingPowerPolicy::capture_target_fps(
            encoder_->output_fps(), power.source, active_high_quality_);
        capture_->set_target_fps(target_fps);
    }
    const bool current_already_logged = !changes.transitions.empty() &&
        changes.transitions.back().source == power.source &&
        changes.transitions.back().energy_saver == power.energy_saver &&
        changes.transitions.back().active_scheme_guid == power.active_scheme_guid &&
        changes.transitions.back().api_sample_valid == power.api_sample_valid &&
        changes.transitions.back().api_error == power.api_error;
    if (!current_already_logged && (source_changed || previous.energy_saver != power.energy_saver ||
        previous.active_scheme_guid != power.active_scheme_guid ||
        (!power.api_sample_valid && previous.api_error != power.api_error))) {
        diagnostics_.write_event(L"event=power_state_observation " +
            format_power_state_snapshot(power) + L" capture_target_fps=" +
            std::to_wstring(target_fps));
    }
    if (incident_history_.enabled()) {
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        ControllerIncidentEvent event{};
        event.kind = ControllerIncidentEventKind::PowerApplied;
        event.qpc_ticks = qpc.QuadPart;
        event.qpc_frequency = QPCClock::instance().frequency();
        event.power_snapshot_version = power.version;
        event.controller_thread_id = GetCurrentThreadId();
        event.stage = static_cast<uint32_t>(diagnostics_stage_.load(std::memory_order_relaxed));
        incident_history_.record(event);
    }
}

// ---------------------------------------------------------------------------
// Encode loop — runs on encode_thread_
// Drains both frame_queue_ and audio_queue_, feeds encoder + muxer
// T038: FramePacer normalises jittery WGC timestamps
// ---------------------------------------------------------------------------
void SessionController::encode_loop() {
    for (auto& loss_policy : audio_mixer_loss_policies_) loss_policy.reset();
    if (adaptive_recording_enabled_) {
        encode_adaptive_loop();
        return;
    }
    // Register this thread with MMCSS for higher priority
    // (same priority class as capture)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    struct ComApartmentGuard {
        HRESULT result = E_FAIL;
        ~ComApartmentGuard() { if (SUCCEEDED(result)) CoUninitialize(); }
    } com_apartment;
    MfAacEncoder streaming_aac;
    MfAacEncoder transcription_aac;
    bool transcription_aac_ready = false;
    const bool needs_aac_encoder = automatic_transcription_enabled_
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
        || cloud_streaming_active_
#endif
        ;
    if (needs_aac_encoder) {
        com_apartment.result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(com_apartment.result)) {
            SR_LOG_WARN(L"Post-recording AAC retention is unavailable: COM initialization failed.");
            automatic_transcription_enabled_ = false;
        }
    }
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    if (cloud_streaming_active_) {
        std::string aac_error;
        if (!streaming_aac.initialize(48'000, 2, 128'000, &aac_error)) {
            notify_error(L"Could not initialize the Media Foundation AAC stream encoder.");
            SR_LOG_ERROR(L"Streaming AAC encoder initialization failed: %S", aac_error.c_str());
            report_recording_loss(L"youtube_aac_initialization");
            return;
        }
        retained_audio_format_ = streaming_aac.format();
        const auto& actual_audio_format = streaming_aac.format();
        if (!actual_audio_format.codec_data || !streaming_audio_format_.codec_data ||
            *actual_audio_format.codec_data != *streaming_audio_format_.codec_data) {
            notify_error(L"Media Foundation AAC format differs from the configured YouTube stream format.");
            report_recording_loss(L"youtube_aac_format_mismatch");
            return;
        }
    }
#endif
    if (automatic_transcription_enabled_ &&
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
        !cloud_streaming_active_
#else
        true
#endif
       ) {
        std::string aac_error;
        transcription_aac_ready = transcription_aac.initialize(48'000, 2, 128'000, &aac_error);
        if (transcription_aac_ready) retained_audio_format_ = transcription_aac.format();
        else {
            automatic_transcription_enabled_ = false;
            SR_LOG_WARN(L"Automatic transcription audio retention unavailable: %S", aac_error.c_str());
        }
    }
    // T038: keep a copy of the last encoded frame's texture for duplicate insertion.
    // RenderFrame is move-only; store the texture ComPtr separately (AddRef on copy).
    ComPtr<ID3D11Texture2D> last_texture;
    std::shared_ptr<TextureSurfaceLease> last_surface_lease;
    bool        have_last_frame  = false;
    int64_t     last_paced_pts   = 0;
    std::optional<RenderFrame> pending_video_frame;
    uint64_t stop_boundary_video_discards = 0;
    uint64_t coalesced_capture_frames = 0;
    uint64_t controller_wakeups = 0;
    uint64_t controller_video_deadline_wakeups = 0;
    const bool high_resolution_timer_available_at_start =
        pipeline_wake_->high_resolution_probe_wait_available();
    const uint64_t notification_signal_failures_at_start =
        pipeline_wake_->notification_signal_failure_count();
    uint64_t qpc_deadline_waits = 0;
    uint64_t high_resolution_timer_waits = 0;
    uint64_t deadline_wait_fallbacks = 0;
    uint64_t deadline_wait_error_count = 0;
    uint64_t notification_signal_error_count = 0;
    uint64_t timer_cancel_error_count = 0;
    DWORD last_deadline_fallback_error = ERROR_SUCCESS;
    DWORD last_deadline_wait_error = ERROR_SUCCESS;
    DWORD last_notification_signal_error = ERROR_SUCCESS;
    DWORD last_timer_cancel_error = ERROR_SUCCESS;
    const int64_t qpc_ticks_per_second = QPCClock::instance().frequency();
#if defined(SR_LOCAL_RECORDING_PROBE)
    uint64_t deadline_wait_arms = 0;
    uint64_t deadline_wait_late_returns = 0;
    uint64_t deadline_wait_early_returns = 0;
    uint64_t pipeline_wait_notifications = 0;
    uint64_t pipeline_wait_timeouts = 0;
    uint64_t immediate_generation_changes = 0;
    uint64_t deadline_notification_early = 0;
    uint64_t deadline_notification_late = 0;
    uint64_t deadline_timeout_early = 0;
    uint64_t deadline_timeout_late = 0;
    uint64_t deadline_immediate_early = 0;
    uint64_t deadline_immediate_late = 0;
    wchar_t high_resolution_wait_env[2]{};
    const bool high_resolution_wait_requested =
        GetEnvironmentVariableW(L"SR_PROBE_HIGH_RES_WAIT", high_resolution_wait_env,
                                static_cast<DWORD>(std::size(high_resolution_wait_env))) == 1 &&
        high_resolution_wait_env[0] == L'1';
    const bool high_resolution_wait_enabled = high_resolution_wait_requested &&
        pipeline_wake_->high_resolution_probe_wait_available();
    int64_t last_video_encode_call_qpc = 0;
    int64_t last_wait_return_qpc = 0;
    int64_t last_wait_return_for_observation_qpc = 0;
    StageTimingCounters controller_wait_timing;
    StageTimingCounters controller_wait_to_loop_timing;
    StageTimingCounters deadline_wake_lateness_timing;
    StageTimingCounters deadline_notification_lateness_timing;
    StageTimingCounters deadline_timeout_lateness_timing;
    StageTimingCounters deadline_immediate_lateness_timing;
    StageTimingCounters wait_plan_to_entry_timing;
    StageTimingCounters wait_return_to_deadline_observation_timing;
    StageTimingCounters controller_pre_deadline_work_timing;
    StageTimingCounters capture_queue_drain_timing;
    StageTimingCounters deadline_observation_lateness_timing;
    struct WaitHistoryEntry {
        int64_t requested_deadline_qpc = 0;
        int64_t plan_qpc = 0;
        int64_t entry_qpc = 0;
        int64_t return_qpc = 0;
        DWORD controller_thread_id = 0;
        uint64_t generation_at_return = 0;
        bool blocked = false;
        bool changed = false;
        bool deadline_armed = false;
        std::array<uint64_t, static_cast<std::size_t>(PipelineWakeSource::Count)> source_deltas{};
    };
    constexpr std::size_t kWaitHistoryCapacity = 8;
    std::array<WaitHistoryEntry, kWaitHistoryCapacity> wait_history{};
    std::size_t wait_history_next = 0;
    std::size_t wait_history_count = 0;
    WaitHistoryEntry last_preceding_wait{};
    bool have_preceding_wait = false;
    const auto qpc_delta_us = [qpc_ticks_per_second](int64_t begin, int64_t end) -> uint64_t {
        if (qpc_ticks_per_second <= 0 || end <= begin) return 0;
        return static_cast<uint64_t>(static_cast<long double>(end - begin) * 1'000'000.0L /
                                     static_cast<long double>(qpc_ticks_per_second));
    };
    if (high_resolution_wait_requested) {
        diagnostics_.write_event(std::wstring(L"event=probe_wait_mechanism mechanism=") +
            (high_resolution_wait_enabled ? L"high_resolution_timer_plus_pipeline_event"
                                          : L"condition_variable_fallback") +
            L" timer_available=" +
            (pipeline_wake_->high_resolution_probe_wait_available() ? L"true" : L"false"));
    }
#endif
    bool encoder_capacity_blocked_since_last_output = false;
    uint64_t scheduled_output_frames = 0;
    int64_t first_scheduled_pts = -1;
    int64_t last_scheduled_pts = -1;
    int64_t media_origin_session_pts = -1;
    bool initial_video_timeline_started = false;
    int64_t initial_video_capture_pts = -1;
    int64_t initial_video_ready_pts = -1;
    int64_t request_to_first_video_ready_100ns = -1;
    uint64_t audio_preroll_trimmed_frames = 0;
    uint64_t audio_preroll_discarded_frames = 0;
    constexpr uint32_t kAudioOutputRate = 48'000;

    AudioTimelineMixer audio_mixer;
    auto& microphone_mixer_loss_policy = audio_mixer_loss_policies_[0];
    auto& loopback_mixer_loss_policy = audio_mixer_loss_policies_[1];
    bool audio_loss_status_reported = false;
    bool microphone_mixer_event_reported = false;
    bool loopback_mixer_event_reported = false;
    // write_mixed_audio synchronously copies PCM into its own MF buffer.
    MixedAudioBlock mixed_audio_storage;
    audio_mixer.begin_timeline(0);
    const auto handle_mixer_packet_result = [this, &audio_loss_status_reported](
        const wchar_t* source, int64_t packet_pts, uint32_t packet_frames,
        const AudioMixerPushResult& result, AudioMixerLossPolicy& policy,
        bool& first_event_reported) {
        if (result.accepted && result.dropped_packets == 0 && result.late_frames == 0 &&
            !result.rejected) return true;

        // Preserve recent WASAPI packet history from both sources when the
        // downstream mixer identifies the first actual loss.
        audio_->freeze_audio_path_trace_on_incident();
        loopback_audio_->freeze_audio_path_trace_on_incident();

        const uint64_t lost_frames = result.lost_frames != 0 ? result.lost_frames
            : (packet_frames != 0 ? packet_frames : 1u);
        const bool persistent_loss = policy.record(GetTickCount64(), lost_frames);
        if (!first_event_reported || persistent_loss) {
            LARGE_INTEGER loss_qpc{};
            QueryPerformanceCounter(&loss_qpc);
            diagnostics_.write_event(L"event=audio_mixer_degraded source=" + std::wstring(source) +
                L" loss_qpc_ticks=" + std::to_wstring(loss_qpc.QuadPart) +
                L" loss_qpc_frequency=" +
                    std::to_wstring(QPCClock::instance().frequency()) +
                L" packet_pts_100ns=" + std::to_wstring(packet_pts) +
                L" packet_frames=" + std::to_wstring(packet_frames) +
                L" accepted=" + std::to_wstring(result.accepted ? 1 : 0) +
                L" dropped_packets=" + std::to_wstring(result.dropped_packets) +
                L" rejected=" + std::to_wstring(result.rejected ? 1 : 0) +
                L" fully_late_packet=" + std::to_wstring(result.fully_late_packet ? 1 : 0) +
                L" queue_limit_eviction=" + std::to_wstring(result.queue_limit_eviction ? 1 : 0) +
                L" queue_evicted_packets=" + std::to_wstring(result.queue_evicted_packets) +
                L" first_evicted_pts_100ns=" + std::to_wstring(result.first_evicted_packet_pts_100ns) +
                L" first_evicted_frames=" + std::to_wstring(result.first_evicted_packet_frames) +
                L" late_frames=" + std::to_wstring(result.late_frames) +
                L" lost_frames=" + std::to_wstring(lost_frames) +
                L" recent_lost_frames_5s=" + std::to_wstring(policy.recent_lost_frames()) +
                L" queue_before_packets=" + std::to_wstring(result.queue_packets_before) +
                L" queue_before_bytes=" + std::to_wstring(result.queue_bytes_before) +
                L" queue_before_span_100ns=" + std::to_wstring(result.queue_duration_before_100ns) +
                L" queue_after_packets=" + std::to_wstring(result.queue_packets_after) +
                L" queue_after_bytes=" + std::to_wstring(result.queue_bytes_after) +
                L" queue_after_span_100ns=" + std::to_wstring(result.queue_duration_after_100ns) +
                L" capture_arrival_qpc_ticks=" + std::to_wstring(result.capture_arrival_qpc_ticks) +
                L" wasapi_qpc_position_100ns=" + std::to_wstring(result.wasapi_qpc_position_100ns) +
                L" wasapi_device_position=" + std::to_wstring(result.wasapi_device_position) +
                L" wasapi_buffer_flags=" + std::to_wstring(result.wasapi_buffer_flags));
            first_event_reported = true;
        }
        if (!audio_loss_status_reported) {
            notify_status(L"Audio packet loss detected; recording continues with degraded audio.");
            audio_loss_status_reported = true;
        }
        if (persistent_loss) {
            report_recording_loss(L"audio_mixer_queue",
                L"persistent_lost_frames_5s=" + std::to_wstring(policy.recent_lost_frames()));
            return false;
        }
        return true;
    };

    bool microphone_starvation_reported = false;
    bool loopback_starvation_reported = false;
    const auto check_audio_source_health = [this, &microphone_starvation_reported,
                                             &loopback_starvation_reported]() {
        const uint64_t now_ms = GetTickCount64();
        const auto check_source = [this, now_ms](AudioEngine& engine, bool enabled,
            bool monitor_packet_progress, bool& reported, const wchar_t* source) {
            if (reported || !enabled) return true;
            const auto health = engine.runtime_info();
            if (AudioSourceHealth::worker_failed(enabled, health.worker_state)) {
                diagnostics_.write_event(L"event=audio_capture_worker_failed source=" +
                    std::wstring(source) + L" worker_state=failed terminal_error=" +
                    std::to_wstring(health.terminal_error) + L" event_wait_errors=" +
                    std::to_wstring(health.event_wait_errors) + L" get_buffer_errors=" +
                    std::to_wstring(health.get_buffer_errors) + L" release_buffer_errors=" +
                    std::to_wstring(health.release_buffer_errors) + L" last_release_buffer_hresult=" +
                    std::to_wstring(health.last_release_buffer_hresult) + L" capture_packets=" +
                    std::to_wstring(health.capture_packets));
                reported = true;
                report_recording_loss(L"audio_capture_worker", source);
                return false;
            }
            if (!AudioSourceHealth::is_starved(enabled, health.started, monitor_packet_progress,
                    health.started_at_tick_ms,
                    health.last_packet_activity_tick_ms, now_ms)) return true;
            diagnostics_.write_event(L"event=audio_source_starvation source=" +
                std::wstring(source) + L" timeout_ms=" +
                std::to_wstring(AudioSourceHealth::kStarvationTimeoutMs) +
                L" capture_packets=" + std::to_wstring(health.capture_packets) +
                L" packets_enqueued=" + std::to_wstring(health.packets_observed) +
                L" last_activity_tick_ms=" + std::to_wstring(health.last_packet_activity_tick_ms) +
                L" event_wait_timeouts=" + std::to_wstring(health.event_wait_timeouts) +
                L" event_wait_errors=" + std::to_wstring(health.event_wait_errors) +
                L" last_event_wait_error=" + std::to_wstring(health.last_event_wait_error) +
                L" get_buffer_errors=" + std::to_wstring(health.get_buffer_errors) +
                L" last_get_buffer_hresult=" + std::to_wstring(health.last_get_buffer_hresult) +
                L" worker_state=" + std::to_wstring(static_cast<unsigned>(health.worker_state)) +
                L" terminal_error=" + std::to_wstring(health.terminal_error));
            reported = true;
            report_recording_loss(L"audio_source_starvation", source);
            return false;
        };
        const bool microphone_ok = check_source(*audio_, microphone_capture_enabled_, true,
            microphone_starvation_reported, L"microphone");
        const bool loopback_ok = check_source(*loopback_audio_, loopback_capture_enabled_, false,
            loopback_starvation_reported, L"loopback");
        return microphone_ok && loopback_ok;
    };

    auto encode_frame_timed = [this
#if defined(SR_LOCAL_RECORDING_PROBE)
                               , &last_video_encode_call_qpc
#endif
                              ](ID3D11Texture2D* texture, int64_t pts,
                                     std::shared_ptr<TextureSurfaceLease> surface_lease,
                                     ComPtr<IMFSample>& output, bool synthetic) {
        const auto before = encoder_->diagnostics_snapshot();
        const auto started = std::chrono::steady_clock::now();
        const bool produced = encoder_->encode_frame(
            texture, pts, output, std::move(surface_lease), synthetic);
#if defined(SR_LOCAL_RECORDING_PROBE)
        LARGE_INTEGER encode_call_qpc{};
        QueryPerformanceCounter(&encode_call_qpc);
        if (produced) last_video_encode_call_qpc = encode_call_qpc.QuadPart;
#endif
        const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - started).count();
        video_encode_timing_.record(static_cast<uint64_t>((std::max)(0LL, elapsed_us)));
        const auto after = encoder_->diagnostics_snapshot();
        const uint64_t abandoned_delta = after.pending_inputs_abandoned - before.pending_inputs_abandoned;
        const uint64_t preparation_delta = after.input_preparation_errors - before.input_preparation_errors;
        const uint64_t input_error_delta = after.input_errors - before.input_errors;
        const uint64_t output_error_delta = after.output_errors - before.output_errors;
        const uint64_t scheduler_error_delta = after.scheduler_errors - before.scheduler_errors;
        const uint64_t accounting_error_delta = after.input_accounting_errors - before.input_accounting_errors;
        const uint64_t timestamp_error_delta = after.output_timestamp_errors - before.output_timestamp_errors;
        if (abandoned_delta != 0 || preparation_delta != 0 || input_error_delta != 0 ||
            output_error_delta != 0 || scheduler_error_delta != 0 ||
            accounting_error_delta != 0 || timestamp_error_delta != 0) {
            diagnostics_.write_event(L"event=encoder_frame_failure abandoned=" +
                std::to_wstring(abandoned_delta) + L" preparation=" +
                std::to_wstring(preparation_delta) + L" input=" +
                std::to_wstring(input_error_delta) + L" output=" +
                std::to_wstring(output_error_delta) + L" scheduler=" +
                std::to_wstring(scheduler_error_delta) + L" accounting=" +
                std::to_wstring(accounting_error_delta) + L" timestamp=" +
                std::to_wstring(timestamp_error_delta));
            report_recording_loss(L"encoder_input");
        }
        return produced;
    };
    auto write_video_timed = [this](IMFSample* sample, int64_t fallback_pts_100ns) {
        const auto started = std::chrono::steady_clock::now();
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
        const bool written = write_encoded_video_destination(sample, fallback_pts_100ns);
#else
        const bool written = muxer_->write_video(sample);
#endif
        const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - started).count();
        video_mux_timing_.record(static_cast<uint64_t>((std::max)(0LL, elapsed_us)));
        return written;
    };
    auto account_video_write = [this, &write_video_timed](IMFSample* sample, bool synthetic,
                                                           uint64_t frame_id,
                                                           int64_t fallback_pts_100ns) {
        if (!recording_drain_policy_.can_drain_accepted_output()) return false;
        if (!sample) return false;
        if (write_video_timed(sample, fallback_pts_100ns)) {
            frames_encoded_.fetch_add(1, std::memory_order_relaxed);
            telemetry_.on_frame_encoded();
            if (synthetic) telemetry_.on_duplicate_inserted();
            return true;
        }
        const uint32_t failures = video_write_failures_.fetch_add(1, std::memory_order_relaxed) + 1;
        if (failures == 1 || (failures % 120) == 0) {
            SR_LOG_ERROR(L"Muxer rejected encoded video sample (frame_id=%llu total failures=%u)",
                         static_cast<unsigned long long>(frame_id), failures);
        }
        diagnostics_.write_event(L"event=encoded_video_write_failed frame_id=" +
                                 std::to_wstring(frame_id) +
                                 L" synthetic=" + std::to_wstring(synthetic ? 1 : 0));
        report_recording_loss(L"video_mux");
        return false;
    };
    bool async_encoder_failure_reported = false;
    bool async_writer_failure_reported = false;
    auto drain_async_outputs = [this, &account_video_write, &async_encoder_failure_reported,
                               &pending_video_frame,
                               &async_writer_failure_reported]() {
        VideoEncoder::AsyncEncodedOutput output;
        while (encoder_->try_pop_async_output(output)) {
            if (!recording_drain_policy_.can_drain_accepted_output()) {
                video_unsubmitted_frames_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            account_video_write(output.sample.Get(), output.synthetic, output.frame_id,
                                output.pts);
        }
        if (encoder_->async_worker_failed() && !async_encoder_failure_reported) {
            async_encoder_failure_reported = true;
            if (encoder_backpressure_metrics_.waiting()) {
                const auto now = EncoderBackpressureMetrics::Clock::now();
                const auto failure_reason = encoder_->async_worker_failure_reason();
                const auto resolution = failure_reason == HRESULT_FROM_WIN32(ERROR_TIMEOUT)
                    ? EncoderBackpressureMetrics::Resolution::TimedOut
                    : EncoderBackpressureMetrics::Resolution::Failed;
                const auto wait_us = encoder_backpressure_metrics_.elapsed_us(now);
                encoder_backpressure_metrics_.resolve(resolution, now);
                diagnostics_.write_event(L"event=encoder_backpressure_ended reason=" +
                    std::wstring(failure_reason == HRESULT_FROM_WIN32(ERROR_TIMEOUT)
                        ? L"encoder_timeout" : L"encoder_worker_failure") +
                    L" failure_hr=" + std::to_wstring(static_cast<uint32_t>(failure_reason)) +
                    L" wait_us=" + std::to_wstring(wait_us));
            }
            if (pending_video_frame) {
                video_unsubmitted_frames_.fetch_add(1, std::memory_order_relaxed);
                pending_video_frame.reset();
            }
            diagnostics_.write_event(L"event=async_encoder_worker_failed failure_hr=" +
                std::to_wstring(static_cast<uint32_t>(encoder_->async_worker_failure_reason())));
            report_recording_loss(L"encoder_async_worker");
        }
        if (local_recording_active_ && !local_output_failed_ && muxer_ && !muxer_->healthy() &&
            !async_writer_failure_reported) {
            async_writer_failure_reported = true;
            local_output_failed_ = true;
            diagnostics_.write_event(L"event=media_writer_worker_failed");
            if (!cloud_streaming_active_ || cloud_output_failed_)
                report_recording_loss(L"media_writer_worker");
            else
                notify_warning(L"Local MP4 writer failed. YouTube streaming is continuing.");
        }
    };
    auto write_audio_timed = [this](IMFSample* sample) {
        const auto started = std::chrono::steady_clock::now();
        bool written = true;
        if (local_recording_active_ && !local_output_failed_) {
            written = muxer_->write_audio(sample);
            if (!written) {
                local_output_failed_ = true;
                diagnostics_.write_event(L"event=output_failure destination=local track=audio");
                if (cloud_streaming_active_)
                    notify_warning(L"Local MP4 audio output failed. YouTube streaming is continuing.");
            }
        }
        if (!written && cloud_streaming_active_ && !cloud_output_failed_) written = true;
        const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - started).count();
        audio_mux_timing_.record(static_cast<uint64_t>((std::max)(0LL, elapsed_us)));
        return written;
    };

    const auto set_encode_diagnostics_stage = [this](DiagnosticsStage stage) {
        diagnostics_stage_.store(stage, std::memory_order_relaxed);
        if (!incident_history_.enabled()) return;
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        ControllerIncidentEvent event{};
        event.kind = ControllerIncidentEventKind::StageBoundary;
        event.qpc_ticks = qpc.QuadPart;
        event.qpc_frequency = QPCClock::instance().frequency();
        event.controller_thread_id = GetCurrentThreadId();
        event.power_snapshot_version = applied_power_snapshot_version_.load(std::memory_order_acquire);
        event.capture_queue_depth = static_cast<uint32_t>(frame_queue_->size());
        event.microphone_queue_depth = static_cast<uint32_t>(audio_queue_->size());
        event.loopback_queue_depth = static_cast<uint32_t>(loopback_queue_->size());
        event.capture_frames_captured = capture_->frames_captured();
        event.microphone_packets_observed = audio_->runtime_info().packets_observed;
        event.loopback_packets_observed = loopback_audio_->runtime_info().packets_observed;
        event.stage = static_cast<uint32_t>(stage);
        incident_history_.record(event);
    };

    auto acquire_audio_sample = [](DWORD required_bytes,
                                   ComPtr<IMFSample>& out_sample,
                                   ComPtr<IMFMediaBuffer>& out_buffer) {
        const HRESULT hr = create_audio_sample(required_bytes, &out_sample, &out_buffer);
        if (FAILED(hr)) {
            SR_LOG_ERROR(L"Creating independent audio sample (%u bytes) failed: 0x%08X",
                         required_bytes, hr);
            return false;
        }
        return true;
    };

    auto write_mixed_audio = [this, &acquire_audio_sample, &write_audio_timed,
                              &set_encode_diagnostics_stage,
                              &transcription_aac, &transcription_aac_ready
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
                              , &streaming_aac
#endif
                              ](
                                 const MixedAudioBlock& mixed) {
        if (!recording_drain_policy_.can_drain_accepted_output()) return false;
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
        if (cloud_streaming_active_) {
            std::vector<EncodedPacket> packets;
            std::string error;
            set_encode_diagnostics_stage(DiagnosticsStage::MuxingAudio);
            if (!streaming_aac.encode(mixed.stereo, mixed.pts, packets, &error)) {
                SR_LOG_ERROR(L"Could not encode mixed audio for YouTube: %S", error.c_str());
                cloud_output_failed_ = true;
                if (!local_recording_active_) {
                    report_recording_loss(L"youtube_aac_encode");
                    return false;
                }
            }
            for (const auto& packet : packets) {
                if (automatic_transcription_enabled_) {
                    const auto retained = retained_audio_.append(packet);
                    if (retained != AudioRetentionAppendResult::Accepted) {
                        static std::atomic<bool> retention_warning_reported{false};
                        if (!retention_warning_reported.exchange(true, std::memory_order_relaxed))
                            SR_LOG_WARN(L"Cloud AAC retention is incomplete; RTMPS streaming continues.");
                        automatic_transcription_enabled_ = false;
                    }
                }
                const auto result = cloud_output_failed_ ? EncodedSinkResult::Failed
                                                         : streaming_sink_->submit(packet);
                if (result != EncodedSinkResult::Accepted) {
                    const auto sink_error = streaming_sink_->last_error();
                    if (!sink_error.empty())
                        SR_LOG_ERROR(L"YouTube audio queue failed: %S", sink_error.c_str());
                    cloud_output_failed_ = true;
                    if (!local_recording_active_) {
                        report_recording_loss(L"youtube_audio_sink");
                        return false;
                    }
                    break;
                }
                audio_written_.fetch_add(1, std::memory_order_relaxed);
                streaming_audio_packets_.fetch_add(1, std::memory_order_relaxed);
                telemetry_.on_audio_written();
            }
            if (!local_recording_active_) return !cloud_output_failed_;
        }
#endif
        if (transcription_aac_ready) {
            std::vector<EncodedPacket> retained_packets;
            std::string error;
            if (!transcription_aac.encode(mixed.stereo, mixed.pts, retained_packets, &error)) {
                SR_LOG_WARN(L"Local transcription audio encode failed: %S", error.c_str());
                automatic_transcription_enabled_ = false;
                transcription_aac_ready = false;
            } else {
                for (const auto& packet : retained_packets) {
                    if (retained_audio_.append(packet) != AudioRetentionAppendResult::Accepted) {
                        SR_LOG_WARN(L"Retained transcription audio reached its byte budget or has a timeline gap.");
                        automatic_transcription_enabled_ = false;
                        transcription_aac_ready = false;
                        break;
                    }
                }
            }
        }
        const auto preparation_failed = [this] {
            audio_write_failures_.fetch_add(1, std::memory_order_relaxed);
            report_recording_loss(L"audio_sample_preparation");
            return false;
        };
        if (mixed.stereo.size() > MAXDWORD / sizeof(float)) {
            SR_LOG_ERROR(L"Mixed audio block is too large: %zu samples", mixed.stereo.size());
            return preparation_failed();
        }
        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buffer;
        const DWORD bytes = static_cast<DWORD>(mixed.stereo.size() * sizeof(float));
        if (!acquire_audio_sample(bytes, sample, buffer)) return preparation_failed();

        BYTE* data = nullptr;
        HRESULT hr = buffer->Lock(&data, nullptr, nullptr);
        if (FAILED(hr) || !data) {
            SR_LOG_ERROR(L"Mixed audio buffer lock failed: 0x%08X", hr);
            return preparation_failed();
        }
        std::memcpy(data, mixed.stereo.data(), bytes);
        hr = buffer->Unlock();
        if (FAILED(hr)) {
            SR_LOG_ERROR(L"Mixed audio buffer unlock failed: 0x%08X", hr);
            return preparation_failed();
        }
        hr = buffer->SetCurrentLength(bytes);
        if (FAILED(hr)) {
            SR_LOG_ERROR(L"Mixed audio SetCurrentLength failed: 0x%08X", hr);
            return preparation_failed();
        }
        hr = sample->SetSampleTime(mixed.pts);
        if (FAILED(hr)) {
            SR_LOG_ERROR(L"Mixed audio SetSampleTime failed: 0x%08X", hr);
            return preparation_failed();
        }
        hr = sample->SetSampleDuration(
            static_cast<int64_t>(mixed.frames) * 10'000'000LL /
            static_cast<int64_t>(kAudioOutputRate));
        if (FAILED(hr)) {
            SR_LOG_ERROR(L"Mixed audio SetSampleDuration failed: 0x%08X", hr);
            return preparation_failed();
        }

        set_encode_diagnostics_stage(DiagnosticsStage::MuxingAudio);
        if (write_audio_timed(sample.Get())) {
            audio_written_.fetch_add(1, std::memory_order_relaxed);
            telemetry_.on_audio_written();
            return true;
        }
        report_recording_loss(L"audio_mux");
        return false;
    };

    auto rebase_audio_packet = [this, &media_origin_session_pts,
                                &audio_preroll_trimmed_frames,
                                &audio_preroll_discarded_frames](
                                   AudioPacket& packet, const wchar_t* source) {
        const int64_t source_pts = packet.pts;
        const auto rebased = rebase_audio_packet_to_origin(packet, media_origin_session_pts);
        audio_preroll_trimmed_frames += rebased.trimmed_frames;
        audio_preroll_discarded_frames += rebased.discarded_frames;
        if (rebased.trimmed_frames || rebased.discarded_frames) {
            diagnostics_.write_event(L"event=audio_before_media_origin source=" +
                std::wstring(source) + L" packet_source_pts=" + std::to_wstring(source_pts) +
                L" origin_session_pts=" + std::to_wstring(media_origin_session_pts) +
                L" trimmed_frames=" + std::to_wstring(rebased.trimmed_frames) +
                L" discarded_frames=" + std::to_wstring(rebased.discarded_frames));
        }
        if (!rebased.retained && rebased.discarded_frames == 0) {
            diagnostics_.write_event(L"event=audio_origin_rebase_failed source=" +
                std::wstring(source) + L" packet_source_pts=" + std::to_wstring(source_pts) +
                L" frame_count=" + std::to_wstring(packet.frame_count));
            report_recording_loss(L"audio_origin_rebase");
        }
        return rebased.retained;
    };

    // Interleave video and audio. Captures only update the pending image;
    // FixedFramePacer is the sole authority for video sample cadence.
    while (!recording_drain_policy_.incomplete() &&
           (encode_running_.load(std::memory_order_acquire) ||
           !frame_queue_->empty() || !audio_queue_->empty() || !loopback_queue_->empty() ||
           pending_video_frame.has_value()))
    {
        int64_t incident_iteration_start_qpc = 0;
        if (incident_history_.enabled()) {
            LARGE_INTEGER qpc{};
            QueryPerformanceCounter(&qpc);
            incident_iteration_start_qpc = qpc.QuadPart;
            ControllerIncidentEvent event{};
            event.kind = ControllerIncidentEventKind::Iteration;
            event.qpc_ticks = qpc.QuadPart;
            event.qpc_frequency = QPCClock::instance().frequency();
            event.iteration_start_qpc = qpc.QuadPart;
            event.controller_thread_id = GetCurrentThreadId();
            event.capture_queue_depth = static_cast<uint32_t>(frame_queue_->size());
            event.microphone_queue_depth = static_cast<uint32_t>(audio_queue_->size());
            event.loopback_queue_depth = static_cast<uint32_t>(loopback_queue_->size());
            event.capture_frames_captured = capture_->frames_captured();
            event.microphone_packets_observed = audio_->runtime_info().packets_observed;
            event.loopback_packets_observed = loopback_audio_->runtime_info().packets_observed;
            event.capture_notifications = pipeline_wake_->notification_count(PipelineWakeSource::CaptureFrame);
            event.microphone_audio_notifications = pipeline_wake_->notification_count(PipelineWakeSource::MicrophoneAudio);
            event.loopback_audio_notifications = pipeline_wake_->notification_count(PipelineWakeSource::LoopbackAudio);
            event.encoder_output_notifications = pipeline_wake_->notification_count(PipelineWakeSource::EncoderOutput);
            event.encoder_capacity_notifications = pipeline_wake_->notification_count(PipelineWakeSource::EncoderInputCapacity);
            event.power_snapshot_version = applied_power_snapshot_version_.load(std::memory_order_acquire);
            event.stage = static_cast<uint32_t>(diagnostics_stage_.load(std::memory_order_relaxed));
            incident_history_.record(event);
        }
        if (!check_audio_source_health()) break;
#if defined(SR_LOCAL_RECORDING_PROBE)
        LARGE_INTEGER controller_iteration_start_qpc{};
        QueryPerformanceCounter(&controller_iteration_start_qpc);
        if (last_wait_return_qpc > 0) {
            controller_wait_to_loop_timing.record(qpc_delta_us(
                last_wait_return_qpc, controller_iteration_start_qpc.QuadPart));
            last_wait_return_qpc = 0;
        }
#endif
#if defined(SR_LOCAL_RECORDING_PROBE)
        const auto wake_probe_snapshot = pipeline_wake_->probe_snapshot();
#else
        const uint64_t observed_wake_generation = pipeline_wake_->generation();
#endif
        apply_power_state_change();
        drain_async_outputs();
        if (recording_drain_policy_.incomplete()) break;
        if (pacer_reset_requested_.exchange(false, std::memory_order_acq_rel)) {
            if (encoder_backpressure_metrics_.waiting()) {
                encoder_backpressure_metrics_.resolve(
                    EncoderBackpressureMetrics::Resolution::Cancelled,
                    EncoderBackpressureMetrics::Clock::now());
            }
            pacer_.reset();
            encoder_capacity_blocked_since_last_output = false;
            pending_video_frame.reset();
            // A static desktop may not trigger a new WGC callback after resume.
            // Re-anchor the existing image to the resumed session clock.
            if (machine_.is_recording() && have_last_frame && last_texture) {
                const int64_t resumed_pts = media_origin_session_pts >= 0
                    ? (std::max)(int64_t{0}, sync_.now_pts() - media_origin_session_pts) : 0;
                pacer_.begin(resumed_pts);
            }
        }
        set_encode_diagnostics_stage(DiagnosticsStage::WaitingForFrame);
        // Coalesce queued captures to the newest image. Replacing a pending
        // image is intentional cadence coalescing, not a media-loss drop.
#if defined(SR_LOCAL_RECORDING_PROBE)
        const bool capture_queue_had_frames = !frame_queue_->empty();
        LARGE_INTEGER capture_drain_start_qpc{};
        if (capture_queue_had_frames) QueryPerformanceCounter(&capture_drain_start_qpc);
#endif
        while (should_drain_capture_queue(
                   media_origin_session_pts >= 0, scheduled_output_frames != 0,
                   pending_video_frame.has_value())) {
            auto captured = frame_queue_->try_pop();
            if (!captured) break;
            if (machine_.is_paused() ||
                stopping_from_pause_.load(std::memory_order_acquire)) continue;
            if (encoder_->async_worker_failed()) {
                video_unsubmitted_frames_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (media_origin_session_pts < 0) {
                media_origin_session_pts = captured->pts;
                initial_video_capture_pts = captured->pts;
                initial_video_ready_pts = sync_.now_pts();
                LARGE_INTEGER ready_qpc{}, qpc_frequency{};
                QueryPerformanceCounter(&ready_qpc);
                QueryPerformanceFrequency(&qpc_frequency);
                const int64_t request_qpc = recording_request_qpc_.load(std::memory_order_acquire);
                request_to_first_video_ready_100ns =
                    request_qpc > 0 && ready_qpc.QuadPart >= request_qpc && qpc_frequency.QuadPart > 0
                        ? static_cast<int64_t>(static_cast<long double>(ready_qpc.QuadPart - request_qpc) *
                                               10'000'000.0L / qpc_frequency.QuadPart)
                        : -1;
                captured->pts = 0;
                media_timeline_started_.store(true, std::memory_order_release);
                diagnostics_.write_event(
                    L"event=media_origin_selected source=first_usable_video_frame"
                    L" origin_session_pts=" + std::to_wstring(media_origin_session_pts) +
                    L" ready_session_pts=" + std::to_wstring(initial_video_ready_pts) +
                    L" session_anchor_to_ready_100ns=" + std::to_wstring(initial_video_ready_pts) +
                    L" request_to_first_video_ready_100ns=" +
                        std::to_wstring(request_to_first_video_ready_100ns) +
                    L" capture_to_ready_100ns=" + std::to_wstring((std::max)(
                        int64_t{0}, initial_video_ready_pts - media_origin_session_pts)) +
                    L" normalized_video_pts=0 audio_policy=trim_before_origin");
                notify_status(L"Recording...");
            } else {
                if (captured->pts < media_origin_session_pts) {
                    diagnostics_.write_event(L"event=capture_frame_before_media_origin source_pts=" +
                        std::to_wstring(captured->pts) + L" origin_session_pts=" +
                        std::to_wstring(media_origin_session_pts));
                    continue;
                }
                captured->pts -= media_origin_session_pts;
            }
            if (pending_video_frame) ++coalesced_capture_frames;
            pending_video_frame = std::move(*captured);
        }
#if defined(SR_LOCAL_RECORDING_PROBE)
        if (capture_queue_had_frames) {
            LARGE_INTEGER capture_drain_end_qpc{};
            QueryPerformanceCounter(&capture_drain_end_qpc);
            capture_queue_drain_timing.record(qpc_delta_us(
                capture_drain_start_qpc.QuadPart, capture_drain_end_qpc.QuadPart));
        }
#endif

        // If startup is cancelled before the first usable capture, no common
        // media origin exists. Drain queued pre-roll so the worker can exit;
        // these samples cannot be represented without inventing video.
        if (media_origin_session_pts < 0 &&
            !encode_running_.load(std::memory_order_acquire) &&
            !pending_video_frame && frame_queue_->empty()) {
            uint64_t discarded_mic_packets = 0;
            uint64_t discarded_loopback_packets = 0;
            while (audio_queue_->try_pop()) ++discarded_mic_packets;
            while (loopback_queue_->try_pop()) ++discarded_loopback_packets;
            if (discarded_mic_packets || discarded_loopback_packets) {
                diagnostics_.write_event(L"event=audio_preroll_discarded reason=no_video_media_origin microphone_packets=" +
                    std::to_wstring(discarded_mic_packets) + L" loopback_packets=" +
                    std::to_wstring(discarded_loopback_packets));
            }
            break;
        }

        if (!pacer_.started() && pending_video_frame &&
            (machine_.is_recording() || machine_.is_stopping())) {
            if (!initial_video_timeline_started) {
                pacer_.begin_startup(pending_video_frame->pts);
                const int64_t ready_pts = (std::max)(int64_t{0},
                    sync_.now_pts() - media_origin_session_pts);
                const int64_t startup_latency_100ns =
                    (std::max)(int64_t{0}, ready_pts);
                diagnostics_.write_event(
                    L"event=video_timeline_started capture_pts=0 ready_pts=" +
                    std::to_wstring(ready_pts) +
                    L" startup_latency_100ns=" + std::to_wstring(startup_latency_100ns) +
                    L" startup_latency_us=" + std::to_wstring(startup_latency_100ns / 10) +
                    L" request_to_first_video_ready_100ns=" +
                        std::to_wstring(request_to_first_video_ready_100ns) +
                    L" fps=" + std::to_wstring(pacer_.fps()));
                initial_video_timeline_started = true;
            } else {
                // Used after a pause/reset: startup grace is one-shot per
                // recording and must not mask ordinary resumed deadlines.
                pacer_.begin((std::max)(int64_t{0}, sync_.now_pts() - media_origin_session_pts));
            }
        }

#if defined(SR_LOCAL_RECORDING_PROBE)
        LARGE_INTEGER deadline_observation_qpc{};
        QueryPerformanceCounter(&deadline_observation_qpc);
        if (last_wait_return_for_observation_qpc > 0) {
            wait_return_to_deadline_observation_timing.record(qpc_delta_us(
                last_wait_return_for_observation_qpc, deadline_observation_qpc.QuadPart));
            last_wait_return_for_observation_qpc = 0;
        }
        const int64_t now_pts = media_origin_session_pts >= 0
            ? (std::max)(int64_t{0}, sync_.to_pts(deadline_observation_qpc.QuadPart) - media_origin_session_pts) : 0;
        controller_pre_deadline_work_timing.record(qpc_delta_us(
            controller_iteration_start_qpc.QuadPart, deadline_observation_qpc.QuadPart));
#else
        const int64_t now_pts = media_origin_session_pts >= 0
            ? (std::max)(int64_t{0}, sync_.now_pts() - media_origin_session_pts) : 0;
#endif
        const bool session_accepts_video = machine_.is_recording() || machine_.is_stopping();
        const bool encode_active = encode_running_.load(std::memory_order_acquire);
        const bool scheduled_deadline_candidate_due =
            should_advance_cfr_schedule(encode_active, machine_.is_recording()) &&
            pacer_.output_due(now_pts);
#if defined(SR_LOCAL_RECORDING_PROBE)
        if (scheduled_deadline_candidate_due) {
            deadline_observation_lateness_timing.record(static_cast<uint64_t>(
                (std::max)(int64_t{0}, now_pts - pacer_.next_deadline()) / 10));
        }
#endif
        const bool stopping_for_cfr = machine_.is_stopping();
        const int64_t stop_session_pts = stopping_for_cfr
            ? recording_stop_boundary_.cutoff_pts() : -1;
        const int64_t stop_media_pts = stopping_for_cfr && media_origin_session_pts >= 0 &&
                    stop_session_pts >= media_origin_session_pts
                ? stop_session_pts - media_origin_session_pts : -1;
        if (stopping_for_cfr && pending_video_frame.has_value()) {
            const int64_t pending_slot_pts = pacer_.next_deadline();
            if (!cfr_slot_within_stop_cutoff(pending_slot_pts, stop_media_pts)) {
                diagnostics_.write_event(L"event=cfr_pending_capture_discarded reason=after_stop_cutoff slot_pts=" +
                    std::to_wstring(pending_slot_pts) + L" stop_cutoff_pts=" +
                    std::to_wstring(stop_media_pts));
                ++stop_boundary_video_discards;
                pending_video_frame.reset();
            }
        }
        const bool final_pending_frame = stopping_for_cfr && !encode_active &&
                                         pending_video_frame.has_value();
        const bool video_due = session_accepts_video &&
                               (scheduled_deadline_candidate_due || final_pending_frame);
        bool encoder_has_capacity = encoder_->input_capacity_available();
        if (!encoder_has_capacity && session_accepts_video) {
            if (scheduled_deadline_candidate_due) encoder_capacity_blocked_since_last_output = true;
            if (encoder_->register_input_capacity_waiter()) {
                // Capacity opened between the initial check and waiter
                // registration. Reevaluate now; no notification can be lost.
                encoder_has_capacity = true;
                if (video_due && encoder_backpressure_metrics_.waiting()) {
                    encoder_backpressure_metrics_.resolve(
                        EncoderBackpressureMetrics::Resolution::Recovered,
                        EncoderBackpressureMetrics::Clock::now());
                }
            } else if (video_due) {
                encoder_backpressure_metrics_.begin_wait(EncoderBackpressureMetrics::Clock::now());
            }
        } else if (video_due && encoder_has_capacity) {
            if (encoder_backpressure_metrics_.waiting()) {
                encoder_backpressure_metrics_.resolve(
                    EncoderBackpressureMetrics::Resolution::Recovered,
                    EncoderBackpressureMetrics::Clock::now());
            }
        }
        // Recheck and linearize ordinary frame admission against Stop. A slot
        // observed due above is not admitted until capacity is available and
        // this short state-machine lock confirms Recording. Stop can proceed
        // immediately after admission; the already-admitted slot retains its
        // pre-stop PTS and may finish without holding lifecycle locks.
        const bool deadline_due = scheduled_deadline_candidate_due && encoder_has_capacity &&
                                  machine_.try_begin_regular_video_submission();
        const bool final_frame_can_submit = final_pending_frame &&
            cfr_final_pending_can_submit(stopping_for_cfr, encoder_has_capacity,
                                         pacer_.next_deadline(), stop_media_pts);
        if (session_accepts_video && (deadline_due || final_frame_can_submit)) {
            const bool has_new_frame = pending_video_frame.has_value();
            const bool startup_bootstrap_was_active = pacer_.startup_bootstrap_active();
            const int64_t output_pts = deadline_due
                ? pacer_.emit_due(now_pts, has_new_frame)
                : pacer_.emit_next(has_new_frame);
            if (startup_bootstrap_was_active && !pacer_.startup_bootstrap_active()) {
                const int64_t startup_hold_100ns = initial_video_capture_pts >= 0 &&
                    initial_video_ready_pts >= initial_video_capture_pts
                    ? initial_video_ready_pts - initial_video_capture_pts : 0;
                diagnostics_.write_event(
                    L"event=video_startup_hold_completed capture_pts=" +
                    std::to_wstring(initial_video_capture_pts) +
                    L" ready_pts=" + std::to_wstring(initial_video_ready_pts) +
                    L" hold_duration_100ns=" + std::to_wstring(startup_hold_100ns) +
                    L" hold_duration_us=" + std::to_wstring(startup_hold_100ns / 10) +
                    L" startup_backfilled_slots=" +
                    std::to_wstring(pacer_.startup_backfilled_slots()) +
                    L" startup_backfill_limit_slots=" +
                    std::to_wstring(pacer_.startup_backfill_limit_slots()) +
                    L" fps=" + std::to_wstring(pacer_.fps()));
            }
            const auto skipped_slots = pacer_.last_skipped_slots();
            if (skipped_slots.count != 0) {
                const auto encoder_state = encoder_->diagnostics_snapshot();
                const auto conversion = capture_->conversion_submission_latency();
                const auto backpressure = encoder_backpressure_metrics_.snapshot();
                if (incident_history_.enabled()) {
                    LARGE_INTEGER incident_qpc{};
                    QueryPerformanceCounter(&incident_qpc);
                    ControllerIncidentEvent incident{};
                    incident.kind = ControllerIncidentEventKind::MissedDeadline;
                    incident.qpc_ticks = incident_qpc.QuadPart;
                    incident.qpc_frequency = QPCClock::instance().frequency();
                    incident.iteration_start_qpc = incident_iteration_start_qpc;
                    incident.missed_slots = skipped_slots.count;
                    const int64_t incident_now_pts = media_origin_session_pts >= 0
                        ? (std::max)(int64_t{0},
                            sync_.to_pts(incident_qpc.QuadPart) - media_origin_session_pts)
                        : now_pts;
                    const int64_t lateness_100ns = (std::max)(int64_t{0},
                        incident_now_pts - skipped_slots.last_deadline_pts);
                    const int64_t qpc_frequency = QPCClock::instance().frequency();
                    incident.lateness_qpc_ticks = qpc_frequency > 0
                        ? static_cast<uint64_t>(static_cast<long double>(lateness_100ns) *
                            static_cast<long double>(qpc_frequency) / 10'000'000.0L) : 0;
                    incident.requested_deadline_qpc = incident_qpc.QuadPart -
                        static_cast<int64_t>(incident.lateness_qpc_ticks);
                    incident.encoder_pending_inputs = encoder_state.pending_inputs;
                    incident.power_snapshot_version = applied_power_snapshot_version_.load(
                        std::memory_order_acquire);
                    incident.controller_thread_id = GetCurrentThreadId();
                    incident.capture_queue_depth = static_cast<uint32_t>(frame_queue_->size());
                    incident.microphone_queue_depth = static_cast<uint32_t>(audio_queue_->size());
                    incident.loopback_queue_depth = static_cast<uint32_t>(loopback_queue_->size());
                    incident.capture_frames_captured = capture_->frames_captured();
                    incident.microphone_packets_observed = audio_->runtime_info().packets_observed;
                    incident.loopback_packets_observed = loopback_audio_->runtime_info().packets_observed;
                    incident.capture_notifications = pipeline_wake_->notification_count(PipelineWakeSource::CaptureFrame);
                    incident.microphone_audio_notifications = pipeline_wake_->notification_count(PipelineWakeSource::MicrophoneAudio);
                    incident.loopback_audio_notifications = pipeline_wake_->notification_count(PipelineWakeSource::LoopbackAudio);
                    incident.encoder_output_notifications = pipeline_wake_->notification_count(PipelineWakeSource::EncoderOutput);
                    incident.encoder_capacity_notifications = pipeline_wake_->notification_count(PipelineWakeSource::EncoderInputCapacity);
                    incident.encoder_capacity_available = encoder_->input_capacity_available() ? 1u : 0u;
                    incident.stage = static_cast<uint32_t>(diagnostics_stage_.load(
                        std::memory_order_relaxed));
                    if (!incident_history_.capture_first_incident(incident))
                        incident_history_.record(incident);
                }
#if defined(SR_LOCAL_RECORDING_PROBE)
                LARGE_INTEGER missed_event_qpc{};
                QueryPerformanceCounter(&missed_event_qpc);
                const bool previous_encode_call_available = last_video_encode_call_qpc > 0;
                std::wstring preceding_wait = L"preceding_wait_available=";
                preceding_wait += have_preceding_wait ? L"1" : L"0";
                if (have_preceding_wait) {
                    preceding_wait += L" preceding_wait_kind=";
                    preceding_wait += !last_preceding_wait.blocked ? L"immediate" :
                        (last_preceding_wait.changed ? L"notification" : L"timeout");
                    preceding_wait += L" preceding_wait_deadline_qpc=" +
                        std::to_wstring(last_preceding_wait.requested_deadline_qpc);
                    preceding_wait += L" preceding_wait_deadline_armed=" +
                        std::to_wstring(last_preceding_wait.deadline_armed ? 1 : 0);
                    preceding_wait += L" preceding_wait_plan_qpc=" +
                        std::to_wstring(last_preceding_wait.plan_qpc);
                    preceding_wait += L" preceding_wait_entry_qpc=" +
                        std::to_wstring(last_preceding_wait.entry_qpc);
                    preceding_wait += L" preceding_wait_return_qpc=" +
                        std::to_wstring(last_preceding_wait.return_qpc);
                    preceding_wait += L" preceding_wait_thread_id=" +
                        std::to_wstring(last_preceding_wait.controller_thread_id);
                    preceding_wait += L" preceding_wait_source_deltas_capture=" +
                        std::to_wstring(last_preceding_wait.source_deltas[static_cast<std::size_t>(PipelineWakeSource::CaptureFrame)]) +
                        L"_mic=" + std::to_wstring(last_preceding_wait.source_deltas[static_cast<std::size_t>(PipelineWakeSource::MicrophoneAudio)]) +
                        L"_loopback=" + std::to_wstring(last_preceding_wait.source_deltas[static_cast<std::size_t>(PipelineWakeSource::LoopbackAudio)]) +
                        L"_encoder_output=" + std::to_wstring(last_preceding_wait.source_deltas[static_cast<std::size_t>(PipelineWakeSource::EncoderOutput)]) +
                        L"_encoder_capacity=" + std::to_wstring(last_preceding_wait.source_deltas[static_cast<std::size_t>(PipelineWakeSource::EncoderInputCapacity)]) +
                        L"_encoder_failure=" + std::to_wstring(last_preceding_wait.source_deltas[static_cast<std::size_t>(PipelineWakeSource::EncoderFailure)]) +
                        L"_lifecycle=" + std::to_wstring(last_preceding_wait.source_deltas[static_cast<std::size_t>(PipelineWakeSource::Lifecycle)]) +
                        L" preceding_wait_history_count=" + std::to_wstring(wait_history_count);
                }
                std::wstring recent_waits = L" recent_waits=";
                const std::size_t recent_count = (std::min)(wait_history_count, std::size_t{4});
                const std::size_t first_recent = (wait_history_next + kWaitHistoryCapacity - recent_count) %
                    kWaitHistoryCapacity;
                for (std::size_t i = 0; i < recent_count; ++i) {
                    const auto& wait = wait_history[(first_recent + i) % kWaitHistoryCapacity];
                    if (i) recent_waits += L";";
                    recent_waits += (!wait.blocked ? L"immediate" :
                        (wait.changed ? L"notify" : L"timeout"));
                    recent_waits += L"," + std::to_wstring(wait.deadline_armed ? 1 : 0) +
                        L"," + std::to_wstring(wait.requested_deadline_qpc) +
                        L"," + std::to_wstring(wait.return_qpc) +
                        L"," + std::to_wstring(wait.controller_thread_id);
                }
#endif
                diagnostics_.write_event(L"event=video_deadline_slots_missed count=" +
                    std::to_wstring(skipped_slots.count) +
                    L" first_deadline_pts=" + std::to_wstring(skipped_slots.first_deadline_pts) +
                    L" last_deadline_pts=" + std::to_wstring(skipped_slots.last_deadline_pts) +
                    L" emitted_deadline_pts=" + std::to_wstring(output_pts) +
                    L" observed_now_pts=" + std::to_wstring(now_pts) +
                    L" emitted_deadline_lateness_100ns=" +
                    std::to_wstring((std::max)(int64_t{0}, now_pts - output_pts)) +
#if defined(SR_LOCAL_RECORDING_PROBE)
                    L" last_missed_deadline_lateness_100ns=" +
                    std::to_wstring((std::max)(int64_t{0}, now_pts - skipped_slots.last_deadline_pts)) +
                    L" previous_encode_call_available=" +
                    std::to_wstring(previous_encode_call_available ? 1 : 0) +
                    L" since_last_successful_encode_call_us=" +
                    std::to_wstring(previous_encode_call_available
                        ? qpc_delta_us(last_video_encode_call_qpc, missed_event_qpc.QuadPart) : 0) +
                    L" " + preceding_wait + recent_waits +
                    L" capture_queue_depth=" + std::to_wstring(frame_queue_->size()) +
                    L" microphone_queue_depth=" + std::to_wstring(audio_queue_->size()) +
                    L" loopback_queue_depth=" + std::to_wstring(loopback_queue_->size()) +
#endif
                    L" encoder_capacity_available=" + std::to_wstring(encoder_has_capacity ? 1 : 0) +
                    L" encoder_capacity_blocked_since_last_output=" +
                    std::to_wstring(encoder_capacity_blocked_since_last_output ? 1 : 0) +
                    L" backpressure_attempts=" + std::to_wstring(backpressure.attempts) +
                    L" backpressure_recoveries=" + std::to_wstring(backpressure.recoveries) +
                    L" backpressure_max_wait_us=" + std::to_wstring(backpressure.max_wait_us) +
                    L" encoder_need_input_events=" + std::to_wstring(encoder_state.async_need_input_events) +
                    L" encoder_have_output_events=" + std::to_wstring(encoder_state.async_have_output_events) +
                    L" encoder_worker_wakeups=" + std::to_wstring(encoder_state.async_worker_wakeups) +
                    L" encoder_pending_inputs=" + std::to_wstring(encoder_state.pending_inputs) +
                    L" encoder_queue_depth=" + std::to_wstring(encoder_state.deferred_inputs_pending) +
                    L" mft_process_input_p95_us=" +
                    std::to_wstring(encoder_state.async_process_input_us.p95_upper_us) +
                    L" mft_process_output_p95_us=" +
                    std::to_wstring(encoder_state.async_process_output_us.p95_upper_us) +
                    L" mft_event_wait_p95_us=" +
                    std::to_wstring(encoder_state.async_event_wait_us.p95_upper_us) +
                    L" conversion_samples=" + std::to_wstring(conversion.samples) +
                    L" conversion_p95_us=" + std::to_wstring(conversion.p95_upper_us) +
                    L" conversion_p99_us=" + std::to_wstring(conversion.p99_upper_us) +
                    L" conversion_max_us=" +
                    std::to_wstring(capture_->conversion_submission_max_us()));
            }
            if (output_pts < 0) {
                if (has_new_frame) {
                    video_unsubmitted_frames_.fetch_add(1, std::memory_order_relaxed);
                    pending_video_frame.reset();
                }
                diagnostics_.write_event(L"event=encoder_frame_submission_skipped reason=invalid_pts");
                continue;
            }
            if (output_pts >= 0) {
                if (first_scheduled_pts < 0) first_scheduled_pts = output_pts;
                last_scheduled_pts = output_pts;
                ++scheduled_output_frames;
                if (scheduled_output_frames == 1)
                    first_scheduled_video_pts_.store(output_pts, std::memory_order_relaxed);
                last_scheduled_video_pts_.store(output_pts, std::memory_order_relaxed);
                scheduled_video_frames_.fetch_add(1, std::memory_order_relaxed);
            }
            if (has_new_frame) {
                auto frame = std::move(*pending_video_frame);
                pending_video_frame.reset();
                last_texture = frame.texture;
                last_surface_lease = frame.surface_lease;
                have_last_frame = true;
                ComPtr<IMFSample> encoded;
                set_encode_diagnostics_stage(DiagnosticsStage::EncodingVideo);
                if (encode_frame_timed(frame.texture.Get(), output_pts, frame.surface_lease,
                                       encoded, false) && encoded) {
                    set_encode_diagnostics_stage(DiagnosticsStage::MuxingVideo);
                    account_video_write(encoded.Get(), false, 0, output_pts);
                }
                drain_async_outputs();
            } else if (have_last_frame && last_texture) {
                ComPtr<IMFSample> encoded;
                set_encode_diagnostics_stage(DiagnosticsStage::EncodingVideo);
                if (encode_frame_timed(last_texture.Get(), output_pts, last_surface_lease,
                                       encoded, true) && encoded) {
                    set_encode_diagnostics_stage(DiagnosticsStage::MuxingVideo);
                    account_video_write(encoded.Get(), true, 0, output_pts);
                }
                drain_async_outputs();
            }
            last_paced_pts = output_pts;
            encoder_capacity_blocked_since_last_output = false;
        }

        // --- Audio: timestamp-align mic and loopback, mix, and write one stream ---
        {
            set_encode_diagnostics_stage(DiagnosticsStage::MixingAudio);
            if (media_origin_session_pts >= 0) {
                while (auto packet = audio_queue_->try_pop()) {
                    if (!machine_.is_paused() &&
                        !stopping_from_pause_.load(std::memory_order_acquire)) {
                        if (!rebase_audio_packet(*packet, L"microphone")) continue;
                        const int64_t packet_pts = packet->pts;
                        const uint32_t packet_frames = packet->frame_count;
                        const auto result = audio_mixer.push(std::move(*packet), true);
                        (void)handle_mixer_packet_result(L"microphone", packet_pts, packet_frames,
                            result, microphone_mixer_loss_policy, microphone_mixer_event_reported);
                    }
                }
                while (auto packet = loopback_queue_->try_pop()) {
                    if (!machine_.is_paused() &&
                        !stopping_from_pause_.load(std::memory_order_acquire)) {
                        if (!rebase_audio_packet(*packet, L"loopback")) continue;
                        const int64_t packet_pts = packet->pts;
                        const uint32_t packet_frames = packet->frame_count;
                        const auto result = audio_mixer.push(std::move(*packet), false);
                        (void)handle_mixer_packet_result(L"loopback", packet_pts, packet_frames,
                            result, loopback_mixer_loss_policy, loopback_mixer_event_reported);
                    }
                }
            }

            // A fixed four blocks per video write cannot catch up after a slow
            // write. Advance audio towards the last submitted video timestamp,
            // with a hard bound to avoid starving video on large gaps.
            const int64_t audio_reorder_margin_100ns =
                AudioTimelineMixer::kReorderFrames * 10'000'000LL /
                AudioTimelineMixer::kOutputRate;
            const bool audio_timeline_advancing = machine_.is_recording() || machine_.is_stopping();
            const int64_t audio_watermark = have_last_frame && audio_timeline_advancing
                ? (std::max)(int64_t{0}, last_paced_pts - audio_reorder_margin_100ns)
                : 0;
            for (unsigned blocks = 0; blocks < 200; ++blocks) {
                if (!audio_mixer.take_until_into(audio_watermark, mixed_audio_storage)) break;
                if (!write_mixed_audio(mixed_audio_storage)) break;
                if (!continue_audio_pass(blocks + 1, mixed_audio_storage.pts,
                                         last_paced_pts, have_last_frame)) break;
            }
            set_encode_diagnostics_stage(DiagnosticsStage::WaitingForFrame);
        }

        // Do not sleep before draining any media already queued when this
        // iteration began. The generation was captured before queue inspection,
        // so arrivals during processing wake immediately without lost signals.
        if (encode_running_.load(std::memory_order_acquire) || pending_video_frame) {
            bool frame_deadline_can_wake = false;
            int64_t requested_deadline_qpc = 0;
            auto sleep_for = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::hours(24));
            // The frame submission above can consume the final deferred-input
            // slot after the earlier capacity check/waiter registration. Close
            // that check-to-sleep gap here: this operation either observes an
            // available slot or atomically registers for the notification that
            // opens one. Without it, the controller could sleep without a CFR
            // deadline armed and without a capacity waiter.
            const bool deadline_capacity_available =
                machine_.is_recording() && pacer_.started() &&
                encoder_->register_input_capacity_waiter();
            if (deadline_capacity_available) {
                LARGE_INTEGER deadline_plan_qpc{};
                const bool have_deadline_clock = QueryPerformanceCounter(&deadline_plan_qpc) != FALSE;
                const int64_t timeline_now_pts = have_deadline_clock && media_origin_session_pts >= 0
                    ? (std::max)(int64_t{0}, sync_.to_pts(deadline_plan_qpc.QuadPart) - media_origin_session_pts) : 0;
                const int64_t remaining_100ns = pacer_.next_deadline() - timeline_now_pts;
                if (remaining_100ns <= 0) {
                    // Work is already due; reevaluate rather than sleeping on
                    // notifications that may never arrive.
                    ++controller_video_deadline_wakeups;
                    continue;
                }
                const auto until_deadline = std::chrono::milliseconds(
                    (remaining_100ns + 9'999) / 10'000);
                sleep_for = (std::max)(std::chrono::milliseconds(1), until_deadline);
                frame_deadline_can_wake = have_deadline_clock && qpc_ticks_per_second > 0;
                if (frame_deadline_can_wake) {
                    requested_deadline_qpc = deadline_plan_qpc.QuadPart +
                        static_cast<int64_t>(static_cast<long double>(remaining_100ns) *
                                             static_cast<long double>(qpc_ticks_per_second) / 10'000'000.0L);
                }
            }
            const uint64_t watchdog_now = GetTickCount64();
            const auto microphone_health = audio_->runtime_info();
            const auto loopback_health = loopback_audio_->runtime_info();
            uint64_t health_wait_ms = (std::min)(
                AudioSourceHealth::milliseconds_until_starvation(
                    microphone_capture_enabled_, microphone_health.started, true,
                    microphone_health.started_at_tick_ms,
                    microphone_health.last_packet_activity_tick_ms, watchdog_now),
                AudioSourceHealth::milliseconds_until_starvation(
                    loopback_capture_enabled_, loopback_health.started, false,
                    loopback_health.started_at_tick_ms,
                    loopback_health.last_packet_activity_tick_ms, watchdog_now));
            if (AudioSourceHealth::worker_failed(microphone_capture_enabled_, microphone_health.worker_state) ||
                AudioSourceHealth::worker_failed(loopback_capture_enabled_, loopback_health.worker_state)) {
                health_wait_ms = 0;
            }
            if (health_wait_ms != UINT64_MAX && health_wait_ms <
                    static_cast<uint64_t>((std::max<int64_t>)(1, sleep_for.count()))) {
                sleep_for = std::chrono::milliseconds((std::max<uint64_t>)(1, health_wait_ms));
                // This timeout exists to check source health, not to represent
                // a frame deadline, so keep it out of deadline metrics.
                frame_deadline_can_wake = false;
                requested_deadline_qpc = 0;
            }
            int64_t incident_wait_entry_qpc = 0;
            uint32_t incident_wait_error = ERROR_SUCCESS;
            uint32_t incident_wait_flags = 0;
            uint32_t incident_timer_create_error = ERROR_SUCCESS;
            uint32_t incident_notification_event_create_error = ERROR_SUCCESS;
            uint32_t incident_fallback_error = ERROR_SUCCESS;
            uint32_t incident_notification_signal_error = ERROR_SUCCESS;
            uint32_t incident_timer_cancel_error = ERROR_SUCCESS;
            if (incident_history_.enabled()) {
                LARGE_INTEGER qpc{};
                QueryPerformanceCounter(&qpc);
                incident_wait_entry_qpc = qpc.QuadPart;
            }
#if defined(SR_LOCAL_RECORDING_PROBE)
            LARGE_INTEGER wait_plan_qpc{};
            QueryPerformanceCounter(&wait_plan_qpc);
            const auto probe_wait = high_resolution_wait_enabled && frame_deadline_can_wake &&
                    requested_deadline_qpc > 0
                ? pipeline_wake_->wait_for_change_high_resolution_probe(
                    wake_probe_snapshot, requested_deadline_qpc)
                : pipeline_wake_->wait_for_change_probe(wake_probe_snapshot, sleep_for);
            incident_wait_flags = (probe_wait.used_high_resolution_timer ? 1u : 0u) |
                                  (probe_wait.fallback_used ? 2u : 0u);
            incident_fallback_error = probe_wait.fallback_error;
            incident_notification_signal_error = probe_wait.notification_signal_error;
            incident_timer_cancel_error = probe_wait.timer_cancel_error;
            incident_timer_create_error = probe_wait.timer_create_error;
            incident_notification_event_create_error = probe_wait.notification_event_create_error;
            if (probe_wait.wait_error != ERROR_SUCCESS) {
                incident_wait_error = probe_wait.wait_error;
                diagnostics_.write_event(L"event=probe_high_resolution_wait_error win32_error=" +
                    std::to_wstring(probe_wait.wait_error) +
                    L" fallback=condition_variable");
            }
            const bool wake_notified = probe_wait.changed;
            if (frame_deadline_can_wake && requested_deadline_qpc > 0) {
                ++qpc_deadline_waits;
                if (probe_wait.used_high_resolution_timer) ++high_resolution_timer_waits;
                if (probe_wait.fallback_used) {
                    ++deadline_wait_fallbacks;
                    if (probe_wait.fallback_error != ERROR_SUCCESS)
                        last_deadline_fallback_error = probe_wait.fallback_error;
                }
                if (probe_wait.wait_error != ERROR_SUCCESS) {
                    ++deadline_wait_error_count;
                    last_deadline_wait_error = probe_wait.wait_error;
                }
                if (probe_wait.notification_signal_error != ERROR_SUCCESS) {
                    ++notification_signal_error_count;
                    last_notification_signal_error = probe_wait.notification_signal_error;
                }
                if (probe_wait.timer_cancel_error != ERROR_SUCCESS) {
                    ++timer_cancel_error_count;
                    last_timer_cancel_error = probe_wait.timer_cancel_error;
                }
            }
            const int64_t wait_end_qpc = probe_wait.wait_return_qpc;
            const bool immediate_generation_change = !probe_wait.blocked && probe_wait.changed;
            if (immediate_generation_change) ++immediate_generation_changes;
            WaitHistoryEntry history{};
            history.requested_deadline_qpc = requested_deadline_qpc;
            history.plan_qpc = wait_plan_qpc.QuadPart;
            history.entry_qpc = probe_wait.wait_entry_qpc;
            history.return_qpc = probe_wait.wait_return_qpc;
            history.controller_thread_id = GetCurrentThreadId();
            history.generation_at_return = probe_wait.generation_at_return;
            history.blocked = probe_wait.blocked;
            history.changed = probe_wait.changed;
            history.deadline_armed = frame_deadline_can_wake;
            for (std::size_t i = 0; i < history.source_deltas.size(); ++i) {
                history.source_deltas[i] = probe_wait.notifications[i] >= wake_probe_snapshot.notifications[i]
                    ? probe_wait.notifications[i] - wake_probe_snapshot.notifications[i] : 0;
            }
            wait_history[wait_history_next] = history;
            wait_history_next = (wait_history_next + 1) % kWaitHistoryCapacity;
            wait_history_count = (std::min)(wait_history_count + 1, kWaitHistoryCapacity);
            last_preceding_wait = history;
            have_preceding_wait = true;
            if (history.entry_qpc > 0 && history.plan_qpc > 0) {
                wait_plan_to_entry_timing.record(qpc_delta_us(history.plan_qpc, history.entry_qpc));
            }
            if (frame_deadline_can_wake && requested_deadline_qpc > 0 && probe_wait.wait_return_qpc > 0) {
                const bool late = probe_wait.wait_return_qpc >= requested_deadline_qpc;
                if (!probe_wait.blocked && probe_wait.changed) {
                    if (late) ++deadline_immediate_late; else ++deadline_immediate_early;
                    if (late) deadline_immediate_lateness_timing.record(
                        qpc_delta_us(requested_deadline_qpc, probe_wait.wait_return_qpc));
                } else if (probe_wait.blocked && !probe_wait.changed) {
                    if (late) ++deadline_timeout_late; else ++deadline_timeout_early;
                    if (late) deadline_timeout_lateness_timing.record(
                        qpc_delta_us(requested_deadline_qpc, probe_wait.wait_return_qpc));
                } else if (probe_wait.blocked && probe_wait.changed && late) {
                    ++deadline_notification_late;
                    deadline_notification_lateness_timing.record(
                        qpc_delta_us(requested_deadline_qpc, probe_wait.wait_return_qpc));
                } else if (probe_wait.blocked && probe_wait.changed) {
                    ++deadline_notification_early;
                }
                if (!late) ++deadline_wait_early_returns; else ++deadline_wait_late_returns;
                if (late) deadline_wake_lateness_timing.record(
                    qpc_delta_us(requested_deadline_qpc, probe_wait.wait_return_qpc));
                last_wait_return_for_observation_qpc = probe_wait.wait_return_qpc;
            }
            controller_wait_timing.record(qpc_delta_us(history.plan_qpc, wait_end_qpc));
#else
            bool wake_notified = false;
            if (frame_deadline_can_wake && requested_deadline_qpc > 0) {
                const auto wait_result = pipeline_wake_->wait_for_change_until_qpc_deadline(
                    observed_wake_generation, requested_deadline_qpc);
                wake_notified = wait_result.changed;
                incident_wait_error = wait_result.wait_error;
                incident_wait_flags = (wait_result.used_high_resolution_timer ? 1u : 0u) |
                                      (wait_result.fallback_used ? 2u : 0u);
                incident_timer_create_error = wait_result.timer_create_error;
                incident_notification_event_create_error = wait_result.notification_event_create_error;
                incident_fallback_error = wait_result.fallback_error;
                incident_notification_signal_error = wait_result.notification_signal_error;
                incident_timer_cancel_error = wait_result.timer_cancel_error;
                ++qpc_deadline_waits;
                if (wait_result.used_high_resolution_timer) ++high_resolution_timer_waits;
                if (wait_result.fallback_used) {
                    ++deadline_wait_fallbacks;
                    if (wait_result.fallback_error != ERROR_SUCCESS)
                        last_deadline_fallback_error = wait_result.fallback_error;
                }
                if (wait_result.wait_error != ERROR_SUCCESS) {
                    ++deadline_wait_error_count;
                    last_deadline_wait_error = wait_result.wait_error;
                }
                if (wait_result.notification_signal_error != ERROR_SUCCESS) {
                    ++notification_signal_error_count;
                    last_notification_signal_error = wait_result.notification_signal_error;
                }
                if (wait_result.timer_cancel_error != ERROR_SUCCESS) {
                    ++timer_cancel_error_count;
                    last_timer_cancel_error = wait_result.timer_cancel_error;
                }
            } else {
                wake_notified = pipeline_wake_->wait_for_change(observed_wake_generation, sleep_for);
            }
#endif
            if (incident_history_.enabled()) {
                LARGE_INTEGER qpc{};
                QueryPerformanceCounter(&qpc);
                const auto encoder_state = encoder_->diagnostics_snapshot();
                ControllerIncidentEvent event{};
                event.kind = ControllerIncidentEventKind::Wait;
                event.qpc_ticks = qpc.QuadPart;
                event.qpc_frequency = QPCClock::instance().frequency();
                event.iteration_start_qpc = incident_iteration_start_qpc;
                event.requested_deadline_qpc = requested_deadline_qpc;
                event.wait_entry_qpc = incident_wait_entry_qpc;
                event.wait_return_qpc = qpc.QuadPart;
                event.encoder_pending_inputs = encoder_state.pending_inputs;
                event.power_snapshot_version = applied_power_snapshot_version_.load(
                    std::memory_order_acquire);
                event.controller_thread_id = GetCurrentThreadId();
                event.capture_queue_depth = static_cast<uint32_t>(frame_queue_->size());
                event.microphone_queue_depth = static_cast<uint32_t>(audio_queue_->size());
                event.loopback_queue_depth = static_cast<uint32_t>(loopback_queue_->size());
                event.capture_frames_captured = capture_->frames_captured();
                event.microphone_packets_observed = audio_->runtime_info().packets_observed;
                event.loopback_packets_observed = loopback_audio_->runtime_info().packets_observed;
                event.capture_notifications = pipeline_wake_->notification_count(PipelineWakeSource::CaptureFrame);
                event.microphone_audio_notifications = pipeline_wake_->notification_count(PipelineWakeSource::MicrophoneAudio);
                event.loopback_audio_notifications = pipeline_wake_->notification_count(PipelineWakeSource::LoopbackAudio);
                event.encoder_output_notifications = pipeline_wake_->notification_count(PipelineWakeSource::EncoderOutput);
                event.encoder_capacity_notifications = pipeline_wake_->notification_count(PipelineWakeSource::EncoderInputCapacity);
                event.encoder_capacity_available = encoder_->input_capacity_available() ? 1u : 0u;
                event.wait_result = wake_notified ? 1u : 0u;
                event.wait_error = incident_wait_error;
                event.wait_flags = incident_wait_flags;
                event.timer_create_error = incident_timer_create_error;
                event.notification_event_create_error = incident_notification_event_create_error;
                event.fallback_error = incident_fallback_error;
                event.notification_signal_error = incident_notification_signal_error;
                event.timer_cancel_error = incident_timer_cancel_error;
                event.stage = static_cast<uint32_t>(diagnostics_stage_.load(std::memory_order_relaxed));
                incident_history_.record(event);
            }
            if (wake_notified) {
#if defined(SR_LOCAL_RECORDING_PROBE)
                if (probe_wait.blocked) ++pipeline_wait_notifications;
#endif
                ++controller_wakeups;
            } else {
#if defined(SR_LOCAL_RECORDING_PROBE)
                ++pipeline_wait_timeouts;
#endif
                if (frame_deadline_can_wake) ++controller_video_deadline_wakeups;
            }
#if defined(SR_LOCAL_RECORDING_PROBE)
            if (frame_deadline_can_wake && requested_deadline_qpc > 0) {
                ++deadline_wait_arms;
                last_wait_return_qpc = wait_end_qpc;
            } else {
                last_wait_return_qpc = wait_end_qpc;
            }
#endif
        }

    }

    if (media_origin_session_pts < 0) {
        diagnostics_.write_event(L"event=media_start_unavailable reason=no_usable_video_frame"
            L" recording_request_to_stop_100ns=" + std::to_wstring(sync_.now_pts()));
    }

    const uint64_t output_duration_100ns = first_scheduled_pts >= 0
        ? static_cast<uint64_t>((std::max)(int64_t{ 1 },
              last_scheduled_pts - first_scheduled_pts + 10'000'000LL / pacer_.fps()))
        : 0;
    const uint64_t output_fps_milli = output_duration_100ns > 0
        ? scheduled_output_frames * 10'000'000'000ULL / output_duration_100ns : 0;
    const uint64_t notification_signal_failure_count =
        pipeline_wake_->notification_signal_failure_count();
    const uint64_t notification_signal_failure_delta =
        notification_signal_failure_count >= notification_signal_failures_at_start
            ? notification_signal_failure_count - notification_signal_failures_at_start : 0;
    if (notification_signal_failure_delta > 0 && last_notification_signal_error == ERROR_SUCCESS) {
        last_notification_signal_error = pipeline_wake_->last_notification_signal_error();
    }
    diagnostics_.write_event(L"event=fixed_fps_summary requested_fps=" +
        std::to_wstring(pacer_.fps()) + L" synthetic_repeats=" +
        std::to_wstring(pacer_.emitted_repeats()) + L" missed_deadline_slots=" +
        std::to_wstring(pacer_.skipped_slots()) + L" coalesced_captures=" +
        std::to_wstring(coalesced_capture_frames) + L" scheduled_frames=" +
        std::to_wstring(scheduled_output_frames) + L" scheduled_output_fps_milli=" +
        std::to_wstring(output_fps_milli) + L" stop_boundary_video_discards=" +
        std::to_wstring(stop_boundary_video_discards) + L" controller_wakeups=" +
        std::to_wstring(controller_wakeups) + L" controller_video_deadline_wakeups=" +
        std::to_wstring(controller_video_deadline_wakeups) + L" high_resolution_timer_available_at_start=" +
        (high_resolution_timer_available_at_start ? L"true" : L"false") +
        L" high_resolution_timer_available_at_end=" +
        (pipeline_wake_->high_resolution_probe_wait_available() ? L"true" : L"false") +
        L" high_resolution_timer_create_error=" +
        std::to_wstring(pipeline_wake_->timer_creation_error()) +
        L" notification_event_create_error=" +
        std::to_wstring(pipeline_wake_->notification_event_creation_error()) +
        L" qpc_deadline_waits=" + std::to_wstring(qpc_deadline_waits) +
        L" high_resolution_timer_waits=" + std::to_wstring(high_resolution_timer_waits) +
        L" deadline_wait_fallbacks=" + std::to_wstring(deadline_wait_fallbacks) +
        L" deadline_wait_error_count=" + std::to_wstring(deadline_wait_error_count) +
        L" last_deadline_fallback_error=" + std::to_wstring(last_deadline_fallback_error) +
        L" last_deadline_wait_error=" + std::to_wstring(last_deadline_wait_error) +
        L" notification_signal_error_count=" + std::to_wstring(
            (std::max)(notification_signal_error_count, notification_signal_failure_delta)) +
        L" last_notification_signal_error=" + std::to_wstring(last_notification_signal_error) +
        L" timer_cancel_error_count=" + std::to_wstring(timer_cancel_error_count) +
        L" last_timer_cancel_error=" + std::to_wstring(last_timer_cancel_error));
#if defined(SR_LOCAL_RECORDING_PROBE)
    const auto wait_timing = controller_wait_timing.snapshot();
    const auto wait_to_loop_timing = controller_wait_to_loop_timing.snapshot();
    const auto wake_lateness_timing = deadline_wake_lateness_timing.snapshot();
    const auto notification_lateness_timing = deadline_notification_lateness_timing.snapshot();
    const auto timeout_lateness_timing = deadline_timeout_lateness_timing.snapshot();
    const auto immediate_lateness_timing = deadline_immediate_lateness_timing.snapshot();
    const auto plan_to_entry_timing = wait_plan_to_entry_timing.snapshot();
    const auto return_to_observation_timing = wait_return_to_deadline_observation_timing.snapshot();
    const auto pre_deadline_work_timing = controller_pre_deadline_work_timing.snapshot();
    const auto capture_drain_timing = capture_queue_drain_timing.snapshot();
    const auto deadline_observation_timing = deadline_observation_lateness_timing.snapshot();
    diagnostics_.write_event(L"event=controller_deadline_timing wait_arms=" +
        std::to_wstring(deadline_wait_arms) + L" wait_notifications=" +
        std::to_wstring(pipeline_wait_notifications) + L" wait_timeouts=" +
        std::to_wstring(pipeline_wait_timeouts) + L" immediate_generation_changes=" +
        std::to_wstring(immediate_generation_changes) + L" deadline_immediate_early=" +
        std::to_wstring(deadline_immediate_early) + L" deadline_immediate_late=" +
        std::to_wstring(deadline_immediate_late) + L" deadline_notification_early=" +
        std::to_wstring(deadline_notification_early) + L" deadline_notification_late=" +
        std::to_wstring(deadline_notification_late) + L" deadline_timeout_early=" +
        std::to_wstring(deadline_timeout_early) + L" deadline_timeout_late=" +
        std::to_wstring(deadline_timeout_late) + L" recent_wait_history_capacity=" +
        std::to_wstring(kWaitHistoryCapacity) + L" early_returns_before_deadline=" +
        std::to_wstring(deadline_wait_early_returns) + L" returns_at_or_after_deadline=" +
        std::to_wstring(deadline_wait_late_returns) + L" wait_duration_samples=" +
        std::to_wstring(wait_timing.samples) + L" wait_duration_p50_us=" +
        std::to_wstring(wait_timing.p50_upper_us) + L" wait_duration_p95_us=" +
        std::to_wstring(wait_timing.p95_upper_us) + L" wait_duration_p99_us=" +
        std::to_wstring(wait_timing.p99_upper_us) + L" wait_duration_max_us=" +
        std::to_wstring(wait_timing.max_us) + L" deadline_wake_lateness_samples=" +
        std::to_wstring(wake_lateness_timing.samples) + L" deadline_wake_lateness_p50_us=" +
        std::to_wstring(wake_lateness_timing.p50_upper_us) + L" deadline_wake_lateness_p95_us=" +
        std::to_wstring(wake_lateness_timing.p95_upper_us) + L" deadline_wake_lateness_p99_us=" +
        std::to_wstring(wake_lateness_timing.p99_upper_us) + L" deadline_wake_lateness_max_us=" +
        std::to_wstring(wake_lateness_timing.max_us) + L" notification_late_samples=" +
        std::to_wstring(notification_lateness_timing.samples) + L" notification_late_p95_us=" +
        std::to_wstring(notification_lateness_timing.p95_upper_us) + L" notification_late_max_us=" +
        std::to_wstring(notification_lateness_timing.max_us) + L" timeout_late_samples=" +
        std::to_wstring(timeout_lateness_timing.samples) + L" timeout_late_p95_us=" +
        std::to_wstring(timeout_lateness_timing.p95_upper_us) + L" timeout_late_max_us=" +
        std::to_wstring(timeout_lateness_timing.max_us) + L" immediate_late_samples=" +
        std::to_wstring(immediate_lateness_timing.samples) + L" immediate_late_p95_us=" +
        std::to_wstring(immediate_lateness_timing.p95_upper_us) + L" immediate_late_max_us=" +
        std::to_wstring(immediate_lateness_timing.max_us) + L" wait_plan_to_entry_samples=" +
        std::to_wstring(plan_to_entry_timing.samples) + L" wait_plan_to_entry_p95_us=" +
        std::to_wstring(plan_to_entry_timing.p95_upper_us) + L" wait_plan_to_entry_max_us=" +
        std::to_wstring(plan_to_entry_timing.max_us) + L" wait_return_to_observation_samples=" +
        std::to_wstring(return_to_observation_timing.samples) + L" wait_return_to_observation_p95_us=" +
        std::to_wstring(return_to_observation_timing.p95_upper_us) + L" wait_return_to_observation_max_us=" +
        std::to_wstring(return_to_observation_timing.max_us) + L" wait_to_loop_samples=" +
        std::to_wstring(wait_to_loop_timing.samples) + L" wait_to_loop_p95_us=" +
        std::to_wstring(wait_to_loop_timing.p95_upper_us) + L" wait_to_loop_max_us=" +
        std::to_wstring(wait_to_loop_timing.max_us) + L" pre_deadline_work_samples=" +
        std::to_wstring(pre_deadline_work_timing.samples) + L" pre_deadline_work_p95_us=" +
        std::to_wstring(pre_deadline_work_timing.p95_upper_us) + L" pre_deadline_work_max_us="+
        std::to_wstring(pre_deadline_work_timing.max_us) + L" capture_queue_drain_samples="+
        std::to_wstring(capture_drain_timing.samples) + L" capture_queue_drain_p95_us="+
        std::to_wstring(capture_drain_timing.p95_upper_us) + L" capture_queue_drain_max_us="+
        std::to_wstring(capture_drain_timing.max_us) + L" deadline_observation_samples="+
        std::to_wstring(deadline_observation_timing.samples) + L" deadline_observation_p95_us="+
        std::to_wstring(deadline_observation_timing.p95_upper_us) + L" deadline_observation_max_us="+
        std::to_wstring(deadline_observation_timing.max_us));
#endif

    // Capture is stopped before this thread is joined. Close the audio stream
    // at the same output boundary as video, padding a final partial interval
    // with bounded silence rather than ending at the last WASAPI packet.
    if (recording_drain_policy_.incomplete() &&
        recording_drain_policy_.can_drain_accepted_output() &&
        !recording_stop_boundary_.producers_stopped()) {
        if (on_stop_requested_) {
            recording_stop_boundary_.wait_for_producers_stopped();
        } else {
            diagnostics_.write_event(
                L"event=recording_drain_skipped reason=stop_dispatcher_unavailable");
        }
    }
    if (recording_drain_policy_.can_drain_accepted_output() &&
        (!recording_drain_policy_.incomplete() || recording_stop_boundary_.producers_stopped())) {
        if (first_scheduled_pts >= 0) {
            const int64_t stop_session_pts = recording_stop_boundary_.cutoff_pts();
            const int64_t stop_media_pts = media_origin_session_pts >= 0 &&
                    stop_session_pts >= media_origin_session_pts
                ? stop_session_pts - media_origin_session_pts : -1;
            const int64_t final_audio_watermark = cfr_final_audio_watermark(
                last_paced_pts, pacer_.fps(), stop_media_pts);
            while (audio_mixer.take_until_into(final_audio_watermark, mixed_audio_storage)) {
                if (!write_mixed_audio(mixed_audio_storage)) break;
            }
        }
    }
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    if (cloud_streaming_active_) {
        std::vector<EncodedPacket> final_audio_packets;
        std::string error;
        if (!streaming_aac.finalize(final_audio_packets, &error)) {
            SR_LOG_ERROR(L"Could not drain the YouTube AAC encoder: %S", error.c_str());
            report_recording_loss(L"youtube_aac_finalize");
        } else {
            for (const auto& packet : final_audio_packets) {
                if (automatic_transcription_enabled_ &&
                    retained_audio_.append(packet) != AudioRetentionAppendResult::Accepted) {
                    SR_LOG_WARN(L"Cloud AAC retention reached its limit while draining the encoder.");
                    automatic_transcription_enabled_ = false;
                }
                if (!cloud_output_failed_ &&
                    streaming_sink_->submit(packet) != EncodedSinkResult::Accepted) {
                    cloud_output_failed_ = true;
                    if (!local_recording_active_) {
                        report_recording_loss(L"youtube_audio_drain_submit");
                        break;
                    }
                    continue;
                }
                if (cloud_output_failed_) continue;
                audio_written_.fetch_add(1, std::memory_order_relaxed);
                streaming_audio_packets_.fetch_add(1, std::memory_order_relaxed);
                telemetry_.on_audio_written();
            }
        }
    }
#endif
    if (transcription_aac_ready) {
        std::vector<EncodedPacket> final_audio_packets;
        std::string error;
        if (!transcription_aac.finalize(final_audio_packets, &error)) {
            SR_LOG_WARN(L"Could not finalize local transcription AAC: %S", error.c_str());
            automatic_transcription_enabled_ = false;
        } else {
            for (const auto& packet : final_audio_packets) {
                if (retained_audio_.append(packet) != AudioRetentionAppendResult::Accepted) {
                    automatic_transcription_enabled_ = false;
                    break;
                }
            }
        }
    }
    audio_mixer_stats_ = audio_mixer.stats();
    diagnostics_.write_event(L"event=audio_timeline_final generated_silence_blocks=" +
        std::to_wstring(audio_mixer_stats_.generated_silence_blocks) +
        L" generated_silence_frames=" + std::to_wstring(audio_mixer_stats_.generated_silence_frames) +
        L" late_packet_frames=" + std::to_wstring(audio_mixer_stats_.late_packet_frames) +
        L" pre_origin_trimmed_frames=" + std::to_wstring(audio_preroll_trimmed_frames) +
        L" pre_origin_discarded_frames=" + std::to_wstring(audio_preroll_discarded_frames) +
        L" media_origin_session_pts=" + std::to_wstring(media_origin_session_pts));

    if (!adaptive_recording_enabled_) {
        SessionDiagnostics::RecordingTimingInfo timing_info;
        timing_info.clock_anchor_qpc = sync_.anchor_qpc();
        timing_info.clock_qpc_frequency = sync_.qpc_frequency();
        timing_info.media_origin_session_pts = media_origin_session_pts;
        const int64_t stop_session_pts = recording_stop_boundary_.cutoff_pts();
        timing_info.media_stop_cutoff_pts = media_origin_session_pts >= 0 &&
                stop_session_pts >= media_origin_session_pts
            ? stop_session_pts - media_origin_session_pts : -1;
        for (const auto& interval : sync_.pause_intervals_qpc_snapshot())
            timing_info.pause_intervals_qpc.emplace_back(interval.start_qpc, interval.end_qpc);
        timing_info.build_commit = SR_BUILD_COMMIT;
        timing_info.build_tree = SR_BUILD_TREE_STATE;
        timing_info.build_configuration = SR_BUILD_CONFIGURATION;
        timing_info.encoder_mode = L"fixed_fps";
        timing_info.power_snapshot_at_end = power_snapshot_at_stop_.version
            ? power_snapshot_at_stop_ : power_state_monitor_.snapshot();
        timing_info.power_state_at_end = power_source_name(timing_info.power_snapshot_at_end.source);
        timing_info.width = encoder_->output_width();
        timing_info.height = encoder_->output_height();
        timing_info.max_fps = encoder_->output_fps();
        timing_info.bitrate_bps = encoder_->output_bitrate();
        timing_info.microphone_enabled = microphone_capture_enabled_;
        timing_info.loopback_enabled = loopback_capture_enabled_;
        if (!diagnostics_.write_recording_timing_sidecar(timing_info))
            diagnostics_.write_event(L"event=recording_timing_sidecar_write_failed");
    }
}

// ---------------------------------------------------------------------------
void SessionController::notify_status(const std::wstring& msg) {
    if (on_status_) on_status_(msg);
}
void SessionController::notify_error(const std::wstring& msg) {
    SR_LOG_ERROR(L"%s", msg.c_str());
    if (on_error_) on_error_(msg);
}
void SessionController::notify_warning(const std::wstring& msg) {
    SR_LOG_WARN(L"%s", msg.c_str());
    if (on_warning_) on_warning_(msg);
}

void SessionController::report_recording_loss(const wchar_t* stage, const std::wstring& detail) {
    // Freeze the media boundary before publishing incompleteness: the encode
    // thread may observe that flag and leave its main loop before UI Stop is
    // dispatched on another thread.
    recording_stop_boundary_.publish_cutoff_if_unset(sync_.now_pts());
    if (!recording_drain_policy_.report_failure(stage)) return;
    diagnostics_.write_event(L"event=recording_loss stage=" + std::wstring(stage) +
                             (detail.empty() ? L"" : L" detail=" + detail));
    // Do not show a modal dialog while the recoverable queue is being drained.
    // The final stop result reports the actual saved/partial path exactly once.
#ifdef SCREEN_RECORDER_ENABLE_FFMPEG_STREAMING
    notify_status(cloud_streaming_active_
        ? L"Stream interrupted. Stopping the YouTube session..."
        : L"Media loss detected. Stopping and saving the recoverable recording...");
#else
    notify_status(L"Media loss detected. Stopping and saving the recoverable recording...");
#endif
    encode_running_.store(false, std::memory_order_release);
    pipeline_wake_->notify(PipelineWakeSource::Lifecycle);
    if ((machine_.is_recording() || machine_.is_paused()) && on_stop_requested_) {
        on_stop_requested_();
    } else if (machine_.is_recording() || machine_.is_paused()) {
        diagnostics_.write_event(L"event=recording_loss stop_dispatcher=missing");
    }
}

} // namespace sr
