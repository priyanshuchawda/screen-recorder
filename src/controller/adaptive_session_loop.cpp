#include "controller/session_controller.h"

#include <mfapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <utility>

#include "audio/audio_sample_factory.h"
#include "audio/adaptive_audio_preroll.h"
#include "audio/audio_mixer_loss_policy.h"
#include "audio/audio_source_health.h"
#include "capture/capture_engine.h"
#include "encoder/video_encoder.h"
#include "storage/mux_writer.h"
#include "utils/qpc_clock.h"
#include "build_info.h"

namespace sr {
namespace {

struct AdaptiveControllerSource {
    uint64_t id = 0;
    int64_t media_pts_100ns = 0;
    ComPtr<ID3D11Texture2D> texture;
    std::shared_ptr<TextureSurfaceLease> lease;
};

struct AdaptiveControllerPayload {
    ComPtr<IMFSample> sample;
    uint64_t allocation_bytes = 0;
};

using AdaptiveControllerCoordinator =
    AdaptiveSampleCoordinator<AdaptiveControllerPayload>;

bool sample_allocation_bytes(IMFSample* sample, uint64_t& result) {
    result = 0;
    if (!sample) return false;
    DWORD count = 0;
    if (FAILED(sample->GetBufferCount(&count)) || count == 0) return false;
    for (DWORD i = 0; i < count; ++i) {
        ComPtr<IMFMediaBuffer> buffer;
        DWORD capacity = 0;
        if (FAILED(sample->GetBufferByIndex(i, &buffer)) || !buffer ||
            FAILED(buffer->GetMaxLength(&capacity)) || capacity == 0 ||
            result > (std::numeric_limits<uint64_t>::max)() - capacity) return false;
        result += capacity;
    }
    return result != 0;
}

std::string tone_metrics_json(const AudioToneMetrics& metrics) {
    return "{\"rms\":" + std::to_string(metrics.rms) +
        ",\"amplitude_200_hz\":" + std::to_string(metrics.amplitude_200_hz) +
        ",\"amplitude_440_hz\":" + std::to_string(metrics.amplitude_440_hz) +
        ",\"amplitude_1000_hz\":" + std::to_string(metrics.amplitude_1000_hz) + "}";
}

} // namespace

// Adaptive scheduling shares SessionController's capture, audio, encoder and
// writer instances. Only the video admission/timestamp policy differs from CFR.
void SessionController::encode_adaptive_loop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    constexpr int64_t kTicksPerSecond = 10'000'000;
    constexpr int64_t kHeartbeat100ns = 5'000'000; // 500 ms; experimental default.
    constexpr int64_t kAudioReorder100ns =
        AudioTimelineMixer::kReorderFrames * kTicksPerSecond /
        AudioTimelineMixer::kOutputRate;
    constexpr int64_t kAudioBlock100ns = AudioTimelineMixer::kBlock100ns;

    AdaptiveFramePacer pacer({encoder_->output_fps(), kHeartbeat100ns});
    AdaptiveControllerCoordinator coordinator({
        .max_pending_samples = 8,
        .max_retained_bytes = 32 * 1024 * 1024,
        .max_unresolved_age_100ns = 20 * kTicksPerSecond,
        .max_audio_lead_100ns = 15'000'000}); // 1.5 s, matching the live feasibility probe.
    AdaptiveAudioProgression audio_clock(kAudioReorder100ns);
    AudioTimelineMixer mixer;
    auto& microphone_mixer_loss_policy = audio_mixer_loss_policies_[0];
    auto& loopback_mixer_loss_policy = audio_mixer_loss_policies_[1];
    bool audio_loss_status_reported = false;
    bool microphone_mixer_event_reported = false;
    bool loopback_mixer_event_reported = false;
    // write_audio copies samples into an owned Media Foundation buffer before
    // returning, so the mixer block's vector storage is safe to reuse.
    MixedAudioBlock mixed_audio_storage;
    mixer.begin_timeline(0);
    AdaptiveSourceRetention<AdaptiveControllerSource> retained_sources;
    AdaptiveOpeningAdmission opening_admission;
    std::map<uint64_t, AdaptiveVideoSampleTiming> timing_by_id;
    AdaptiveAudioPreroll audio_preroll;
    bool audio_path_trace_enabled = audio_->audio_path_trace_enabled() ||
        loopback_audio_->audio_path_trace_enabled();
    std::vector<AudioPathMixedTrace> mixed_audio_trace;
    size_t mixed_audio_trace_count = 0;
    uint64_t mixed_audio_trace_dropped = 0;
    std::vector<AudioPathRebaseTrace> audio_rebase_trace;
    size_t audio_rebase_trace_count = 0;
    uint64_t audio_rebase_trace_dropped = 0;
    if (audio_path_trace_enabled) {
        try {
            mixed_audio_trace.resize(2048);
            audio_rebase_trace.resize(4096);
        } catch (...) {
            mixed_audio_trace.clear();
            audio_rebase_trace.clear();
            audio_path_trace_enabled = false;
            diagnostics_.write_event(L"event=audio_path_trace state=disabled reason=bounded_buffer_allocation_failed");
        }
    }

    int64_t origin_session_pts = -1;
    uint64_t capture_id = 0;
    uint64_t encoded_inputs = 0;
    uint64_t encoded_outputs = 0;
    uint64_t video_written = 0;
    uint64_t audio_written = 0;
    int64_t last_video_end_pts_100ns = -1;
    int64_t last_audio_end_pts_100ns = -1;
    uint64_t cancelled_captures = 0;
    uint64_t coalesced_captures = 0;
    uint64_t discarded_during_pause = 0;
    bool paused = false;
    int64_t pause_media_cutoff = -1;
    bool failure = false;
    const auto fail = [this, &failure](const wchar_t* stage) {
        failure = true;
        report_recording_loss(stage);
    };
    bool microphone_starvation_reported = false;
    bool loopback_starvation_reported = false;
    const auto check_audio_source_health = [this,
                                             &microphone_starvation_reported,
                                             &loopback_starvation_reported]() {
        const uint64_t now_ms = GetTickCount64();
        const auto check_source = [this, now_ms](AudioEngine& engine, bool enabled,
            bool monitor_packet_progress, bool& reported, const wchar_t* source) {
            if (reported || !enabled) return true;
            const auto health = engine.runtime_info();
            if (AudioSourceHealth::worker_failed(enabled, health.worker_state)) {
                diagnostics_.write_event(L"event=adaptive_audio_capture_worker_failed source=" +
                    std::wstring(source) + L" worker_state=failed terminal_error=" +
                    std::to_wstring(health.terminal_error) + L" event_wait_errors=" +
                    std::to_wstring(health.event_wait_errors) + L" get_buffer_errors=" +
                    std::to_wstring(health.get_buffer_errors) + L" release_buffer_errors=" +
                    std::to_wstring(health.release_buffer_errors) + L" last_release_buffer_hresult=" +
                    std::to_wstring(health.last_release_buffer_hresult) + L" capture_packets=" +
                    std::to_wstring(health.capture_packets));
                reported = true;
                report_recording_loss(L"adaptive_audio_capture_worker", source);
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
    const auto check_encoder_capacity = [this] {
        const bool available = encoder_->register_input_capacity_waiter();
        const auto now = EncoderBackpressureMetrics::Clock::now();
        if (!available) {
            (void)encoder_backpressure_metrics_.begin_wait(now);
        } else if (encoder_backpressure_metrics_.waiting()) {
            encoder_backpressure_metrics_.resolve(
                EncoderBackpressureMetrics::Resolution::Recovered, now);
        }
        return available;
    };

    const auto write_ready = [this, &coordinator, &timing_by_id, &video_written,
                              &last_video_end_pts_100ns,
                              &fail]() -> bool {
        if (!recording_drain_policy_.can_drain_accepted_output()) return false;
        while (auto ready = coordinator.take_ready()) {
            if (!ready->payload || !ready->payload->sample ||
                !ready->timing.duration_100ns ||
                FAILED(ready->payload->sample->SetSampleDuration(
                    *ready->timing.duration_100ns))) {
                fail(L"adaptive_video_duration_finalize");
                return false;
            }
            const auto started = std::chrono::steady_clock::now();
            const bool written = muxer_->write_video(ready->payload->sample.Get());
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - started).count();
            video_mux_timing_.record(static_cast<uint64_t>((std::max)(0LL, elapsed)));
            if (!written) {
                video_write_failures_.fetch_add(1, std::memory_order_relaxed);
                fail(L"adaptive_video_mux");
                return false;
            }
            ++video_written;
            last_video_end_pts_100ns = ready->timing.pts_100ns +
                *ready->timing.duration_100ns;
            frames_encoded_.fetch_add(1, std::memory_order_relaxed);
            telemetry_.on_frame_encoded();
            timing_by_id.erase(ready->timing.submission_id);
        }
        return true;
    };

    const auto submit = [this, &coordinator, &timing_by_id, &encoded_inputs,
                         &fail](const AdaptiveVideoSampleTiming& timing,
                                const std::shared_ptr<AdaptiveControllerSource>& source) {
        if (!source || !source->texture || timing.submission_id == 0 ||
            coordinator.register_submission(timing, sync_.now_pts()) !=
                AdaptiveSampleCoordinatorStatus::Accepted) {
            fail(L"adaptive_coordinator_register");
            return;
        }
        timing_by_id.emplace(timing.submission_id, timing);
        const auto started = std::chrono::steady_clock::now();
        const bool accepted = encoder_->encode_frame_adaptive(
            source->texture.Get(), timing.submission_id, timing.pts_100ns,
            kTicksPerSecond / static_cast<int64_t>(encoder_->output_fps()),
            source->lease);
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - started).count();
        video_encode_timing_.record(static_cast<uint64_t>((std::max)(0LL, elapsed)));
        if (!accepted) {
            const auto cancelled = coordinator.cancel_submission(
                timing.submission_id, timing.epoch);
            if (cancelled.cancelled) timing_by_id.erase(timing.submission_id);
            fail(L"adaptive_encoder_input");
            return;
        }
        ++encoded_inputs;
        scheduled_video_frames_.fetch_add(1, std::memory_order_relaxed);
        const int64_t first = first_scheduled_video_pts_.load(std::memory_order_relaxed);
        if (first < 0) first_scheduled_video_pts_.store(timing.pts_100ns,
                                                         std::memory_order_relaxed);
        last_scheduled_video_pts_.store(timing.pts_100ns, std::memory_order_relaxed);
    };

    std::function<void(const AdaptiveFrameUpdate&,
                       const std::shared_ptr<AdaptiveControllerSource>&, bool)> handle_update;
    handle_update = [this, &coordinator, &retained_sources, &timing_by_id,
                     &write_ready, &submit, &cancelled_captures, &fail](
                                     const AdaptiveFrameUpdate& update,
                                     const std::shared_ptr<AdaptiveControllerSource>& current,
                                     bool video_admitted) {
        cancelled_captures += update.cancelled_captures;
        for (const uint64_t id : update.cancelled_capture_ids) retained_sources.cancel_capture(id);
        for (const uint64_t id : update.cancelled_submission_ids) {
            const auto cancelled = coordinator.cancel_submission(id, update.finalized
                ? update.finalized->epoch : coordinator.epoch());
            if (cancelled.cancelled) timing_by_id.erase(id);
            fail(L"adaptive_cancelled_admitted_submission");
        }
        if (update.finalized) {
            const auto status = coordinator.finalize_duration(
                update.finalized->submission_id, update.finalized->epoch,
                *update.finalized->duration_100ns, sync_.now_pts());
            if (status != AdaptiveSampleCoordinatorStatus::Accepted &&
                status != AdaptiveSampleCoordinatorStatus::Ready) {
                fail(L"adaptive_duration_finalize");
                return;
            }
            if (!write_ready()) return;
        }
        if (!update.scheduled) return;
        if (!video_admitted) {
            fail(L"adaptive_schedule_without_admission");
            return;
        }
        auto source = current && current->id == update.scheduled->source_capture_id
            ? current : retained_sources.find(update.scheduled->source_capture_id);
        if (!source) {
            fail(L"adaptive_scheduled_source_missing");
            return;
        }
        retained_sources.activate(source);
        submit(*update.scheduled, source);
    };

    const auto schedule_retained_change = [this, &pacer, &retained_sources,
        &check_encoder_capacity,
        &handle_update, &coalesced_captures, &fail](int64_t now_media) {
        auto change = retained_sources.change();
        if (!change || !machine_.is_recording()) return;
        const bool capacity_ready = check_encoder_capacity();
        AdaptiveFrameUpdate update{AdaptiveFrameStatus::NoChange};
        const bool admitted = machine_.with_regular_video_admission([&] {
            update = pacer.observe_capture(change->id, change->media_pts_100ns, true,
                capacity_ready, now_media);
        });
        if (!admitted) return;
        if (update.status == AdaptiveFrameStatus::Scheduled) {
            handle_update(update, change, true);
        } else if (update.status == AdaptiveFrameStatus::Deferred ||
                   update.status == AdaptiveFrameStatus::Coalesced ||
                   update.status == AdaptiveFrameStatus::FutureCapture ||
                   update.status == AdaptiveFrameStatus::EncoderUnavailable) {
            coalesced_captures += update.coalesced_captures;
            handle_update(update, change, false);
        } else if (update.status == AdaptiveFrameStatus::NoChange) {
            retained_sources.cancel_capture(change->id);
            handle_update(update, change, false);
        } else {
            fail(L"adaptive_deferred_change_admission");
        }
    };

    const auto drain_outputs = [this, &coordinator, &timing_by_id, &encoded_outputs,
                                &write_ready, &fail]() -> bool {
        VideoEncoder::AsyncEncodedOutput output;
        while (encoder_->try_pop_async_output(output)) {
            const auto found = timing_by_id.find(output.frame_id);
            if (found == timing_by_id.end() || output.pts != found->second.pts_100ns) {
                fail(L"adaptive_encoder_output_identity");
                return false;
            }
            auto payload = std::make_shared<AdaptiveControllerPayload>();
            payload->sample = std::move(output.sample);
            if (!sample_allocation_bytes(payload->sample.Get(), payload->allocation_bytes)) {
                fail(L"adaptive_encoder_output_allocation");
                return false;
            }
            const auto status = coordinator.accept_output(output.frame_id,
                found->second.epoch, output.pts, payload, payload->allocation_bytes,
                sync_.now_pts());
            if (status != AdaptiveSampleCoordinatorStatus::Accepted &&
                status != AdaptiveSampleCoordinatorStatus::Ready) {
                fail(L"adaptive_encoder_output_rejected");
                return false;
            }
            ++encoded_outputs;
            if (!write_ready()) return false;
        }
        if (encoder_->async_worker_failed()) {
            fail(L"adaptive_encoder_worker");
            return false;
        }
        if (!muxer_->healthy()) {
            fail(L"adaptive_writer_worker");
            return false;
        }
        return true;
    };

    const auto write_audio = [this, &audio_written, &last_audio_end_pts_100ns,
                              audio_path_trace_enabled, &mixed_audio_trace,
                              &mixed_audio_trace_count, &mixed_audio_trace_dropped,
                              &fail](const MixedAudioBlock& block) {
        if (!recording_drain_policy_.can_drain_accepted_output()) return false;
        if (audio_path_trace_enabled) {
            if (mixed_audio_trace_count < mixed_audio_trace.size()) {
                auto& trace = mixed_audio_trace[mixed_audio_trace_count++];
                trace.block_pts_100ns = block.pts;
                const auto tone = find_audio_tone_window_10ms(
                    block.stereo.data(), block.frames, AudioTimelineMixer::kOutputRate, 2);
                trace.metrics = tone.metrics;
                trace.tone_offset_frames = tone.offset_frames == UINT32_MAX
                    ? -1 : static_cast<int64_t>(tone.offset_frames);
            } else {
                ++mixed_audio_trace_dropped;
            }
        }
        if (block.stereo.size() > MAXDWORD / sizeof(float)) {
            fail(L"adaptive_audio_block_size");
            return false;
        }
        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buffer;
        const DWORD bytes = static_cast<DWORD>(block.stereo.size() * sizeof(float));
        if (FAILED(create_audio_sample(bytes, &sample, &buffer))) {
            fail(L"adaptive_audio_sample_create");
            return false;
        }
        BYTE* data = nullptr;
        HRESULT hr = buffer->Lock(&data, nullptr, nullptr);
        if (FAILED(hr) || !data) { fail(L"adaptive_audio_buffer_lock"); return false; }
        memcpy(data, block.stereo.data(), bytes);
        hr = buffer->Unlock();
        if (SUCCEEDED(hr)) hr = buffer->SetCurrentLength(bytes);
        if (SUCCEEDED(hr)) hr = sample->SetSampleTime(block.pts);
        if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(
            static_cast<int64_t>(block.frames) * kTicksPerSecond /
            AudioTimelineMixer::kOutputRate);
        if (FAILED(hr)) {
            audio_write_failures_.fetch_add(1, std::memory_order_relaxed);
            fail(L"adaptive_audio_sample_preparation");
            return false;
        }
        if (!muxer_->write_audio(sample.Get())) {
            audio_write_failures_.fetch_add(1, std::memory_order_relaxed);
            fail(L"adaptive_audio_mux");
            return false;
        }
        ++audio_written;
        last_audio_end_pts_100ns = block.pts +
            static_cast<int64_t>(block.frames) * kTicksPerSecond /
            AudioTimelineMixer::kOutputRate;
        audio_written_.fetch_add(1, std::memory_order_relaxed);
        telemetry_.on_audio_written();
        return true;
    };

    const auto admit_audio = [this, &mixer, &origin_session_pts, &fail,
                              &microphone_mixer_loss_policy, &loopback_mixer_loss_policy,
                              &audio_loss_status_reported, &microphone_mixer_event_reported,
                              &loopback_mixer_event_reported,
                              audio_path_trace_enabled, &audio_rebase_trace,
                              &audio_rebase_trace_count, &audio_rebase_trace_dropped](
                                 AudioPacket packet, bool microphone) {
        if (origin_session_pts < 0) return false;
        const int64_t input_pts = packet.pts;
        const uint32_t input_frames = packet.frame_count;
        const auto rebased = rebase_audio_packet_to_origin(packet, origin_session_pts);
        if (audio_path_trace_enabled) {
            if (audio_rebase_trace_count < audio_rebase_trace.size()) {
                audio_rebase_trace[audio_rebase_trace_count++] = {
                    input_pts, origin_session_pts, rebased.retained ? packet.pts : -1,
                    input_frames, rebased.trimmed_frames, rebased.discarded_frames, microphone};
            } else {
                ++audio_rebase_trace_dropped;
            }
        }
        if (!rebased.retained) return true;
        const auto pushed = mixer.push(std::move(packet), microphone);
        if (!pushed.accepted || pushed.dropped_packets != 0 || pushed.late_frames != 0 ||
            pushed.rejected) {
            audio_->freeze_audio_path_trace_on_incident();
            loopback_audio_->freeze_audio_path_trace_on_incident();
            const uint64_t lost_frames = pushed.lost_frames != 0 ? pushed.lost_frames
                : (input_frames != 0 ? input_frames : 1u);
            auto& policy = microphone ? microphone_mixer_loss_policy : loopback_mixer_loss_policy;
            bool& first_event_reported = microphone ? microphone_mixer_event_reported
                                                    : loopback_mixer_event_reported;
            const bool persistent_loss = policy.record(GetTickCount64(), lost_frames);
            if (!first_event_reported || persistent_loss) {
                LARGE_INTEGER loss_qpc{};
                QueryPerformanceCounter(&loss_qpc);
                diagnostics_.write_event(L"event=audio_mixer_degraded source=" +
                    std::wstring(microphone ? L"microphone" : L"loopback") +
                    L" loss_qpc_ticks=" + std::to_wstring(loss_qpc.QuadPart) +
                    L" loss_qpc_frequency=" +
                        std::to_wstring(QPCClock::instance().frequency()) +
                    L" packet_pts_100ns=" + std::to_wstring(input_pts) +
                    L" packet_frames=" + std::to_wstring(input_frames) +
                    L" accepted=" + std::to_wstring(pushed.accepted ? 1 : 0) +
                    L" dropped_packets=" + std::to_wstring(pushed.dropped_packets) +
                    L" rejected=" + std::to_wstring(pushed.rejected ? 1 : 0) +
                    L" fully_late_packet=" + std::to_wstring(pushed.fully_late_packet ? 1 : 0) +
                    L" queue_limit_eviction=" + std::to_wstring(pushed.queue_limit_eviction ? 1 : 0) +
                    L" queue_evicted_packets=" + std::to_wstring(pushed.queue_evicted_packets) +
                    L" first_evicted_pts_100ns=" + std::to_wstring(pushed.first_evicted_packet_pts_100ns) +
                    L" first_evicted_frames=" + std::to_wstring(pushed.first_evicted_packet_frames) +
                    L" late_frames=" + std::to_wstring(pushed.late_frames) +
                    L" lost_frames=" + std::to_wstring(lost_frames) +
                    L" recent_lost_frames_5s=" + std::to_wstring(policy.recent_lost_frames()) +
                    L" queue_before_packets=" + std::to_wstring(pushed.queue_packets_before) +
                    L" queue_before_bytes=" + std::to_wstring(pushed.queue_bytes_before) +
                    L" queue_before_span_100ns=" + std::to_wstring(pushed.queue_duration_before_100ns) +
                    L" queue_after_packets=" + std::to_wstring(pushed.queue_packets_after) +
                    L" queue_after_bytes=" + std::to_wstring(pushed.queue_bytes_after) +
                    L" queue_after_span_100ns=" + std::to_wstring(pushed.queue_duration_after_100ns) +
                    L" capture_arrival_qpc_ticks=" + std::to_wstring(pushed.capture_arrival_qpc_ticks) +
                    L" wasapi_qpc_position_100ns=" + std::to_wstring(pushed.wasapi_qpc_position_100ns) +
                    L" wasapi_device_position=" + std::to_wstring(pushed.wasapi_device_position) +
                    L" wasapi_buffer_flags=" + std::to_wstring(pushed.wasapi_buffer_flags));
                first_event_reported = true;
            }
            if (!audio_loss_status_reported) {
                notify_status(L"Audio packet loss detected; recording continues with degraded audio.");
                audio_loss_status_reported = true;
            }
            if (persistent_loss) {
                report_recording_loss(L"adaptive_audio_mixer_loss_persistent");
                return false;
            }
        }
        return true;
    };
    const auto drain_audio_packets = [this, &origin_session_pts, &audio_preroll,
                                      &admit_audio, &fail]() {
        auto collect = [&](std::unique_ptr<AudioQueue>& queue, bool microphone) {
            while (auto packet = queue->try_pop()) {
                if (origin_session_pts < 0) {
                    if (audio_preroll.push(std::move(*packet), microphone) !=
                        AdaptiveAudioPrerollStatus::Accepted) {
                        fail(L"adaptive_audio_preroll_limit"); return;
                    }
                } else {
                    if (!admit_audio(std::move(*packet), microphone)) return;
                }
            }
        };
        collect(audio_queue_, true);
        collect(loopback_queue_, false);
    };

    const auto advance_audio = [this, &audio_clock, &coordinator, &mixer,
                                &mixed_audio_storage,
                                &write_audio, &fail](bool final = false,
                                                    int64_t cutoff = 0) {
        const auto watermark = final
            ? std::optional<int64_t>(cutoff)
            : audio_clock.safe_watermark(sync_.now_pts(),
                                         coordinator.audio_admission_limit_100ns());
        if (!watermark) return;
        for (unsigned blocks = 0; blocks < (final ? 1000u : 100u); ++blocks) {
            if (!mixer.take_until_into(*watermark,
                                       coordinator.audio_admission_limit_100ns(),
                                       mixed_audio_storage)) break;
            if (!write_audio(mixed_audio_storage)) { fail(L"adaptive_audio_drain"); return; }
        }
    };

    int64_t opening_wait_session_pts = -1;
    uint64_t opening_wait_capture_id = 0;
    uint64_t controller_wakeups = 0;
    uint64_t heartbeat_submissions = 0;
    uint64_t heartbeat_late_count = 0;
    uint64_t heartbeat_max_lateness_100ns = 0;
    uint64_t missed_refresh_deadlines = 0;
    const auto surface_pool_at_start = capture_->nv12_surface_pool_snapshot();
    const size_t surface_pool_capacity = surface_pool_at_start.capacity;
    const auto make_incident_event = [this](ControllerIncidentEventKind kind) {
        ControllerIncidentEvent event{};
        if (!incident_history_.enabled()) return event;
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        event.kind = kind;
        event.qpc_ticks = qpc.QuadPart;
        event.qpc_frequency = QPCClock::instance().frequency();
        event.controller_thread_id = GetCurrentThreadId();
        event.encoder_pending_inputs = encoder_->diagnostics_snapshot().pending_inputs;
        event.encoder_capacity_available = encoder_->input_capacity_available() ? 1u : 0u;
        event.capture_frames_captured = capture_->frames_captured();
        event.microphone_packets_observed = audio_->runtime_info().packets_observed;
        event.loopback_packets_observed = loopback_audio_->runtime_info().packets_observed;
        event.capture_queue_depth = static_cast<uint32_t>(frame_queue_->size());
        event.microphone_queue_depth = static_cast<uint32_t>(audio_queue_->size());
        event.loopback_queue_depth = static_cast<uint32_t>(loopback_queue_->size());
        event.capture_notifications = pipeline_wake_->notification_count(PipelineWakeSource::CaptureFrame);
        event.microphone_audio_notifications = pipeline_wake_->notification_count(PipelineWakeSource::MicrophoneAudio);
        event.loopback_audio_notifications = pipeline_wake_->notification_count(PipelineWakeSource::LoopbackAudio);
        event.encoder_output_notifications = pipeline_wake_->notification_count(PipelineWakeSource::EncoderOutput);
        event.encoder_capacity_notifications = pipeline_wake_->notification_count(PipelineWakeSource::EncoderInputCapacity);
        event.power_snapshot_version = applied_power_snapshot_version_.load(std::memory_order_acquire);
        event.stage = static_cast<uint32_t>(diagnostics_stage_.load(std::memory_order_relaxed));
        return event;
    };
    const auto set_incident_stage = [this, &make_incident_event](DiagnosticsStage stage) {
        if (!incident_history_.enabled()) {
            diagnostics_stage_.store(stage, std::memory_order_relaxed);
            return;
        }
        const DiagnosticsStage previous = diagnostics_stage_.exchange(
            stage, std::memory_order_relaxed);
        if (previous != stage) {
            auto event = make_incident_event(ControllerIncidentEventKind::StageBoundary);
            event.stage = static_cast<uint32_t>(stage);
            incident_history_.record(event);
        }
    };
    const auto record_adaptive_wait = [this, &make_incident_event](
        int64_t iteration_start_qpc, int64_t deadline_qpc, int64_t entry_qpc,
        const PipelineWakeSignal::DeadlineWaitResult* result, bool changed) {
        if (!incident_history_.enabled()) return;
        auto event = make_incident_event(ControllerIncidentEventKind::Wait);
        event.iteration_start_qpc = iteration_start_qpc;
        event.requested_deadline_qpc = deadline_qpc;
        event.wait_entry_qpc = entry_qpc;
        event.wait_return_qpc = event.qpc_ticks;
        event.wait_result = changed ? 1u : 0u;
        if (result) {
            event.wait_error = result->wait_error;
            event.wait_flags = (result->used_high_resolution_timer ? 1u : 0u) |
                               (result->fallback_used ? 2u : 0u);
            event.timer_create_error = result->timer_create_error;
            event.notification_event_create_error = result->notification_event_create_error;
            event.fallback_error = result->fallback_error;
            event.notification_signal_error = result->notification_signal_error;
            event.timer_cancel_error = result->timer_cancel_error;
        }
        incident_history_.record(event);
    };
    diagnostics_.write_event(L"event=adaptive_controller_started max_fps=" +
        std::to_wstring(encoder_->output_fps()) + L" heartbeat_100ns=" +
        std::to_wstring(kHeartbeat100ns) + L" encoder_mode=async_hardware_mft");

    while (!failure && !recording_drain_policy_.incomplete()) {
        if (!check_audio_source_health()) break;
        int64_t incident_iteration_start_qpc = 0;
        if (incident_history_.enabled()) {
            auto event = make_incident_event(ControllerIncidentEventKind::Iteration);
            incident_iteration_start_qpc = event.qpc_ticks;
            event.iteration_start_qpc = event.qpc_ticks;
            incident_history_.record(event);
        }
        // pause()/resume() publish this lifecycle wake for both cadence modes;
        // adaptive state transitions are handled from SessionMachine below.
        (void)pacer_reset_requested_.exchange(false, std::memory_order_acq_rel);
        const uint64_t observed_generation = pipeline_wake_->generation();
        set_incident_stage(DiagnosticsStage::MuxingVideo);
        apply_power_state_change();
        if (!drain_outputs()) break;
        set_incident_stage(DiagnosticsStage::MixingAudio);
        drain_audio_packets();
        if (failure) break;

        const bool now_paused = machine_.is_paused();
        if (now_paused && !paused) {
            const int64_t cutoff = origin_session_pts >= 0
                ? (std::max)(int64_t{0}, sync_.now_pts() - origin_session_pts) : -1;
            AdaptiveFrameUpdate pause_update{AdaptiveFrameStatus::Paused};
            if (origin_session_pts >= 0) {
                if (encoded_inputs != 0) {
                    pause_update = pacer.pause(cutoff);
                    if (pause_update.status != AdaptiveFrameStatus::Paused) {
                        fail(L"adaptive_pause_boundary"); break;
                    }
                }
                if (audio_clock.pause(cutoff) != AdaptiveAudioTimelineStatus::Ok) {
                    fail(L"adaptive_audio_pause_boundary"); break;
                }
            }
            pause_media_cutoff = cutoff;
            paused = true;
            handle_update(pause_update, {}, false);
            if (origin_session_pts >= 0 && encoded_inputs != 0) {
                advance_audio(true, cutoff);
                if (!drain_outputs()) break;
            }
            diagnostics_.write_event(L"event=adaptive_pause cutoff_pts=" + std::to_wstring(cutoff));
        }

        if (machine_.is_paused() && paused &&
            adaptive_resume_requested_.load(std::memory_order_acquire)) {
            const bool capacity_ready = origin_session_pts < 0 || check_encoder_capacity();
            if (capacity_ready) {
                bool action_entered = false;
                bool action_valid = true;
                AdaptiveFrameUpdate resume_update{AdaptiveFrameStatus::NoChange};
                std::shared_ptr<AdaptiveControllerSource> resume_source;
                const bool resumed = machine_.transition_with_action(
                    SessionEvent::Resume, [&] {
                        action_entered = true;
                        adaptive_resume_requested_.store(false, std::memory_order_release);
                        if (origin_session_pts >= 0) {
                            if (audio_clock.resume(pause_media_cutoff) !=
                                AdaptiveAudioTimelineStatus::Ok) {
                                action_valid = false;
                                return false;
                            }
                            if (encoded_inputs != 0) {
                                resume_source = retained_sources.active();
                                if (!resume_source) {
                                    action_valid = false;
                                    return false;
                                }
                                resume_update = pacer.resume(
                                    pause_media_cutoff, resume_source->id);
                                if (resume_update.status != AdaptiveFrameStatus::Scheduled ||
                                    !coordinator.advance_epoch(pacer.epoch())) {
                                    action_valid = false;
                                    return false;
                                }
                            } else {
                                resume_source = retained_sources.opening();
                                if (!resume_source) {
                                    action_valid = false;
                                    return false;
                                }
                                resume_update = opening_admission.retry(
                                    pacer, resume_source->id, 0, true, 0);
                                if (resume_update.status != AdaptiveFrameStatus::Scheduled) {
                                    action_valid = false;
                                    return false;
                                }
                            }
                        }
                        sync_.resume();
                        return true;
                    });
                if (!resumed) {
                    if (action_entered && !action_valid)
                        fail(L"adaptive_resume_boundary");
                } else {
                    paused = false;
                    encoder_->request_keyframe();
                    handle_update(resume_update, resume_source,
                                  resume_update.scheduled.has_value());
                    if (origin_session_pts >= 0 && resume_update.scheduled) {
                        if (resume_update.scheduled->kind == AdaptiveFrameKind::Opening) {
                            opening_wait_session_pts = -1;
                            opening_wait_capture_id = 0;
                        }
                        schedule_retained_change((std::max)(int64_t{0},
                            sync_.now_pts() - origin_session_pts));
                    }
                    diagnostics_.write_event(L"event=adaptive_resume cutoff_pts=" +
                                             std::to_wstring(pause_media_cutoff));
                    notify_status(origin_session_pts >= 0
                        ? L"Recording..." : L"Starting video...");
                }
            }
        }

        while (auto frame = frame_queue_->try_pop()) {
            if (!machine_.is_recording() || paused) {
                ++discarded_during_pause;
                continue;
            }
            const int64_t session_pts = frame->pts;
            const int64_t stop_cutoff = recording_stop_boundary_.cutoff_pts();
            if (stop_cutoff >= 0 && session_pts > stop_cutoff) continue;
            auto source = std::make_shared<AdaptiveControllerSource>();
            source->id = ++capture_id;
            source->texture = std::move(frame->texture);
            source->lease = std::move(frame->surface_lease);
            if (origin_session_pts < 0) {
                origin_session_pts = session_pts;
                if (audio_clock.begin(origin_session_pts) != AdaptiveAudioTimelineStatus::Ok) {
                    fail(L"adaptive_common_origin"); break;
                }
                mixer.begin_timeline(0);
                media_timeline_started_.store(true, std::memory_order_release);
                while (auto item = audio_preroll.pop_front()) {
                    if (!admit_audio(std::move(item->packet), item->microphone)) break;
                }
                notify_status(L"Recording...");
            }
            if (session_pts < origin_session_pts) continue;
            const int64_t media_pts = session_pts - origin_session_pts;
            source->media_pts_100ns = media_pts;
            if (opening_wait_session_pts >= 0 &&
                source->id != opening_wait_capture_id) {
                retained_sources.retain_change(source);
                ++coalesced_captures;
                continue;
            }
            const int64_t session_now = sync_.now_pts();
            if (session_now < origin_session_pts) {
                if (!retained_sources.opening()) {
                    opening_wait_session_pts = session_pts;
                    opening_wait_capture_id = source->id;
                    if (!retained_sources.retain_opening(source)) {
                        fail(L"adaptive_opening_retention"); break;
                    }
                } else {
                    ++coalesced_captures;
                }
                continue;
            }
            const int64_t now_media = session_now - origin_session_pts;
            const bool capacity_ready = check_encoder_capacity();
            AdaptiveFrameUpdate update{AdaptiveFrameStatus::NoChange};
            const bool admitted = machine_.with_regular_video_admission([&] {
                if (!retained_sources.active() && !retained_sources.opening()) {
                    update = opening_admission.observe(pacer, source->id, media_pts,
                        capacity_ready, now_media);
                } else {
                    update = pacer.observe_capture(source->id, media_pts, true,
                        capacity_ready, now_media);
                }
            });
            if (!admitted) {
                if (!retained_sources.active() && !retained_sources.opening()) {
                    opening_wait_session_pts = session_pts;
                    opening_wait_capture_id = source->id;
                    if (!retained_sources.retain_opening(source)) {
                        fail(L"adaptive_opening_retention"); break;
                    }
                } else {
                    retained_sources.retain_change(source);
                }
                ++discarded_during_pause;
                continue;
            }
            if (update.status == AdaptiveFrameStatus::Scheduled) {
                handle_update(update, source, true);
            } else if (update.status == AdaptiveFrameStatus::Deferred ||
                       update.status == AdaptiveFrameStatus::Coalesced ||
                       update.status == AdaptiveFrameStatus::FutureCapture ||
                       update.status == AdaptiveFrameStatus::EncoderUnavailable) {
                if (!retained_sources.active() && !retained_sources.opening() &&
                    (update.status == AdaptiveFrameStatus::EncoderUnavailable ||
                     update.status == AdaptiveFrameStatus::FutureCapture ||
                     update.status == AdaptiveFrameStatus::Deferred ||
                     update.status == AdaptiveFrameStatus::Coalesced)) {
                    opening_wait_session_pts = session_pts;
                    opening_wait_capture_id = source->id;
                    if (!retained_sources.retain_opening(source)) fail(L"adaptive_opening_retention");
                } else {
                    retained_sources.retain_change(source);
                }
                handle_update(update, source, false);
                coalesced_captures += update.coalesced_captures;
            } else if (update.status == AdaptiveFrameStatus::NoChange) {
                handle_update(update, source, false);
            } else {
                fail(L"adaptive_capture_schedule"); break;
            }
        }
        if (failure) break;

        // The first WGC timestamp can be slightly ahead of the shared session
        // clock. Do not advance the media timeline or fall back to a long
        // notification wait until that origin becomes current.
        if (opening_wait_session_pts >= 0 && origin_session_pts >= 0 &&
            !paused && machine_.is_recording() &&
            sync_.now_pts() < origin_session_pts) {
            const int64_t remaining = origin_session_pts - sync_.now_pts();
            LARGE_INTEGER now_qpc{};
            QueryPerformanceCounter(&now_qpc);
            const int64_t frequency = QPCClock::instance().frequency();
            if (frequency > 0) {
                const int64_t deadline_qpc = now_qpc.QuadPart + static_cast<int64_t>(
                    static_cast<long double>(remaining) * frequency / kTicksPerSecond);
                LARGE_INTEGER entry_qpc{};
                if (incident_history_.enabled()) QueryPerformanceCounter(&entry_qpc);
                const auto result = pipeline_wake_->wait_for_change_until_qpc_deadline(
                    observed_generation, deadline_qpc);
                if (result.changed) ++controller_wakeups;
                record_adaptive_wait(incident_iteration_start_qpc, deadline_qpc,
                    entry_qpc.QuadPart, &result, result.changed);
            } else {
                LARGE_INTEGER entry_qpc{};
                if (incident_history_.enabled()) QueryPerformanceCounter(&entry_qpc);
                const bool changed = pipeline_wake_->wait_for_change(observed_generation,
                    std::chrono::milliseconds((std::max)(int64_t{1},
                        (remaining + 9'999) / 10'000)));
                record_adaptive_wait(incident_iteration_start_qpc, 0,
                    entry_qpc.QuadPart, nullptr, changed);
            }
            continue;
        }

        if (opening_wait_session_pts >= 0 && origin_session_pts >= 0 && !paused &&
            machine_.is_recording()) {
            auto opening = retained_sources.opening();
            if (!opening || opening->id != opening_wait_capture_id) {
                fail(L"adaptive_opening_source_lost"); break;
            }
            const int64_t shared_now = sync_.now_pts();
            if (shared_now >= origin_session_pts && check_encoder_capacity()) {
                const int64_t now_media = shared_now - origin_session_pts;
                AdaptiveFrameUpdate update{AdaptiveFrameStatus::NoChange};
                const bool admitted = machine_.with_regular_video_admission([&] {
                    update = opening_admission.retry(pacer, opening->id,
                        opening->media_pts_100ns, true, now_media);
                });
                if (!admitted) continue;
                if (update.status == AdaptiveFrameStatus::Scheduled) {
                    set_incident_stage(DiagnosticsStage::EncodingVideo);
                    opening_wait_session_pts = -1;
                    opening_wait_capture_id = 0;
                    handle_update(update, opening, true);
                    schedule_retained_change(now_media);
                } else if (update.status == AdaptiveFrameStatus::EncoderUnavailable ||
                           update.status == AdaptiveFrameStatus::FutureCapture ||
                           update.status == AdaptiveFrameStatus::Deferred ||
                           update.status == AdaptiveFrameStatus::NoDueSample) {
                    // The controller holds this source until its pending
                    // opening is admitted; a later timestamp cannot replace it.
                    handle_update(update, opening, false);
                } else {
                    fail(L"adaptive_opening_admission"); break;
                }
            }
        }

        if (origin_session_pts >= 0 && opening_wait_session_pts < 0 &&
            !paused && machine_.is_recording()) {
            const int64_t now_media = (std::max)(int64_t{0},
                sync_.now_pts() - origin_session_pts);
            const bool capacity_ready = check_encoder_capacity();
            const auto next_deadline = pacer.next_deadline_pts(capacity_ready);
            AdaptiveFrameUpdate update{AdaptiveFrameStatus::NoChange};
            const bool admitted = machine_.with_regular_video_admission([&] {
                update = pacer.advance(now_media, capacity_ready);
            });
            if (admitted) {
                missed_refresh_deadlines += update.missed_refresh_deadlines;
                if (update.missed_refresh_deadlines != 0 && incident_history_.enabled()) {
                    auto incident = make_incident_event(ControllerIncidentEventKind::MissedDeadline);
                    incident.iteration_start_qpc = incident_iteration_start_qpc;
                    incident.missed_slots = update.missed_refresh_deadlines;
                    const int64_t frequency = QPCClock::instance().frequency();
                    const int64_t incident_session_pts = sync_.to_pts(incident.qpc_ticks);
                    const int64_t incident_media_pts = (std::max)(int64_t{0},
                        incident_session_pts - origin_session_pts);
                    const int64_t late_100ns = next_deadline && incident_media_pts > *next_deadline
                        ? incident_media_pts - *next_deadline : 0;
                    incident.lateness_qpc_ticks = frequency > 0
                        ? static_cast<uint64_t>(static_cast<long double>(late_100ns) *
                            frequency / kTicksPerSecond) : 0;
                    incident.requested_deadline_qpc = incident.qpc_ticks -
                        static_cast<int64_t>(incident.lateness_qpc_ticks);
                    if (!incident_history_.capture_first_incident(incident))
                        incident_history_.record(incident);
                }
                if (update.status == AdaptiveFrameStatus::Scheduled) {
                    set_incident_stage(DiagnosticsStage::EncodingVideo);
                    if (update.scheduled->kind == AdaptiveFrameKind::StaticHeartbeat) {
                        ++heartbeat_submissions;
                        const uint64_t lateness = next_deadline && now_media > *next_deadline
                            ? static_cast<uint64_t>(now_media - *next_deadline) : 0;
                        if (lateness > 0) ++heartbeat_late_count;
                        heartbeat_max_lateness_100ns =
                            (std::max)(heartbeat_max_lateness_100ns, lateness);
                    }
                    handle_update(update, {}, true);
                } else if (update.status == AdaptiveFrameStatus::InvalidBoundary ||
                         update.status == AdaptiveFrameStatus::InvalidState) {
                    fail(L"adaptive_pacer_advance"); break;
                } else {
                    handle_update(update, {}, false);
                }
                advance_audio();
            }
        }

        if (coordinator.has_expired(sync_.now_pts())) {
            fail(L"adaptive_unresolved_sample_timeout"); break;
        }
        if (recording_drain_policy_.incomplete()) break;

        if (!encode_running_.load(std::memory_order_acquire) &&
            frame_queue_->empty() && audio_queue_->empty() && loopback_queue_->empty()) {
            break;
        }

        const bool capacity_ready = check_encoder_capacity();
        int64_t deadline_pts = -1;
        if (!paused && origin_session_pts >= 0 && machine_.is_recording()) {
            std::optional<int64_t> video_due;
            std::optional<int64_t> audio_due;
            if (opening_wait_session_pts < 0) {
                video_due = pacer.next_deadline_pts(capacity_ready);
                audio_due = audio_clock.next_block_wakeup_pts(
                    mixer.next_block_pts_100ns(), kAudioBlock100ns,
                    coordinator.audio_admission_limit_100ns());
            }
            deadline_pts = adaptive_next_wait_deadline(
                opening_wait_session_pts >= 0, video_due, audio_due).value_or(-1);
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
        auto wait_for = std::chrono::milliseconds(10'000);
        if (deadline_pts >= 0 && origin_session_pts >= 0) {
            const int64_t remaining = deadline_pts -
                (std::max)(int64_t{0}, sync_.now_pts() - origin_session_pts);
            if (remaining <= 0) continue;
            const uint64_t media_wait_ms = static_cast<uint64_t>((remaining + 9'999) / 10'000);
            if (health_wait_ms != UINT64_MAX && health_wait_ms < media_wait_ms) {
                wait_for = std::chrono::milliseconds((std::max<uint64_t>)(1, health_wait_ms));
            } else {
                LARGE_INTEGER now_qpc{};
                QueryPerformanceCounter(&now_qpc);
                const int64_t frequency = QPCClock::instance().frequency();
                if (frequency > 0) {
                    const int64_t deadline_qpc = now_qpc.QuadPart + static_cast<int64_t>(
                        static_cast<long double>(remaining) * frequency / kTicksPerSecond);
                    set_incident_stage(DiagnosticsStage::WaitingForFrame);
                    LARGE_INTEGER entry_qpc{};
                    if (incident_history_.enabled()) QueryPerformanceCounter(&entry_qpc);
                    const auto result = pipeline_wake_->wait_for_change_until_qpc_deadline(
                        observed_generation, deadline_qpc);
                    if (result.changed) ++controller_wakeups;
                    record_adaptive_wait(incident_iteration_start_qpc, deadline_qpc,
                        entry_qpc.QuadPart, &result, result.changed);
                    continue;
                }
                wait_for = std::chrono::milliseconds((std::max)(int64_t{1},
                    (remaining + 9'999) / 10'000));
            }
        }
        if (health_wait_ms != UINT64_MAX && health_wait_ms <
                static_cast<uint64_t>((std::max<int64_t>)(1, wait_for.count()))) {
            wait_for = std::chrono::milliseconds((std::max<uint64_t>)(1, health_wait_ms));
        }
        if (!frame_queue_->empty() || !audio_queue_->empty() || !loopback_queue_->empty()) continue;
        set_incident_stage(DiagnosticsStage::WaitingForFrame);
        LARGE_INTEGER wait_entry_qpc{};
        if (incident_history_.enabled()) QueryPerformanceCounter(&wait_entry_qpc);
        const bool changed = pipeline_wake_->wait_for_change(observed_generation, wait_for);
        if (incident_history_.enabled()) {
            LARGE_INTEGER wait_return_qpc{};
            QueryPerformanceCounter(&wait_return_qpc);
            record_adaptive_wait(incident_iteration_start_qpc, 0,
                wait_entry_qpc.QuadPart, nullptr, changed);
        }
    }

    // A recording failure stops admission before the UI's asynchronous Stop
    // thread necessarily publishes its lifecycle boundary. Preserve the
    // failure-time cutoff and wait until Stop has joined producers before
    // snapshotting queues, advancing media timelines, or draining coordination.
    if (!failure && recording_drain_policy_.incomplete() && origin_session_pts >= 0 &&
        !recording_stop_boundary_.producers_stopped()) {
        if (on_stop_requested_) {
            diagnostics_.write_event(L"event=adaptive_failure_waiting_for_producer_stop");
            recording_stop_boundary_.wait_for_producers_stopped();
        } else {
            diagnostics_.write_event(
                L"event=adaptive_drain_skipped reason=stop_dispatcher_unavailable");
            failure = true;
        }
    }

    // All producers are now stopped. Failure keeps the cutoff published when
    // the recording was marked incomplete; manual Stop publishes its cutoff
    // at the state-machine transition.
    if (!failure && origin_session_pts >= 0) {
        const int64_t stop_session = recording_stop_boundary_.cutoff_pts();
        const int64_t cutoff = stop_session >= origin_session_pts
            ? stop_session - origin_session_pts : 0;
        const auto stopped = pacer.stop(cutoff);
        if (stopped.status != AdaptiveFrameStatus::Stopped) {
            fail(L"adaptive_stop_boundary");
        } else {
            handle_update(stopped, {}, false);
        }
        if (audio_clock.stop(cutoff) != AdaptiveAudioTimelineStatus::Ok)
            fail(L"adaptive_audio_stop_boundary");
        drain_audio_packets();

        std::vector<VideoEncoder::AsyncEncodedOutput> drained;
        adaptive_encoder_drain_state_.begin();
        const bool encoder_drained = encoder_->flush(drained);
        for (auto& output : drained) {
            const auto found = timing_by_id.find(output.frame_id);
            if (found == timing_by_id.end() || output.pts != found->second.pts_100ns) {
                fail(L"adaptive_encoder_drain_identity");
                break;
            }
            auto payload = std::make_shared<AdaptiveControllerPayload>();
            payload->sample = std::move(output.sample);
            if (!sample_allocation_bytes(payload->sample.Get(), payload->allocation_bytes)) {
                fail(L"adaptive_encoder_drain_allocation"); break;
            }
            const auto status = coordinator.accept_output(output.frame_id,
                found->second.epoch, output.pts, payload, payload->allocation_bytes,
                sync_.now_pts());
            if (status != AdaptiveSampleCoordinatorStatus::Accepted &&
                status != AdaptiveSampleCoordinatorStatus::Ready) {
                fail(L"adaptive_encoder_drain_output"); break;
            }
            ++encoded_outputs;
        }
        if (!encoder_drained) fail(L"adaptive_encoder_drain");
        if (!write_ready()) fail(L"adaptive_final_video_write");
        if (coordinator.pending_samples() != 0) {
            diagnostics_.write_event(L"event=adaptive_unresolved_samples_at_final_drain count=" +
                std::to_wstring(coordinator.pending_samples()));
            fail(L"adaptive_unresolved_samples_at_final_drain");
            (void)coordinator.cancel_all();
        }
        const bool drain_completed = encoder_drained && !failure &&
            coordinator.pending_samples() == 0;
        adaptive_encoder_drain_state_.finish(
            encoder_drained, !failure && coordinator.pending_samples() == 0);
        diagnostics_.write_event(L"event=adaptive_encoder_drain attempted=1 completed=" +
            std::to_wstring(drain_completed ? 1 : 0) + L" encoder_flush_ok=" +
            std::to_wstring(encoder_drained ? 1 : 0) + L" coordinator_pending=" +
            std::to_wstring(coordinator.pending_samples()));
        advance_audio(true, cutoff);
        const auto surface_pool = capture_->nv12_surface_pool_snapshot();
        if (audio_path_trace_enabled) {
            uint64_t expected_records = 0;
            uint64_t dropped_records = 0;
            size_t recorded_records = 0;
            uint32_t export_error = ERROR_SUCCESS;
            bool exported = false;
            try {
                const auto microphone = audio_->audio_path_trace_snapshot();
                const auto loopback = loopback_audio_->audio_path_trace_snapshot();
                const uint64_t microphone_dropped = audio_->audio_path_trace_dropped();
                const uint64_t loopback_dropped = loopback_audio_->audio_path_trace_dropped();
                const uint64_t microphone_after_incident =
                    audio_->audio_path_trace_discarded_after_incident();
                const uint64_t loopback_after_incident =
                    loopback_audio_->audio_path_trace_discarded_after_incident();
                std::vector<std::string> records;
                const size_t expected_capacity = microphone.size() + loopback.size() +
                    mixed_audio_trace_count + audio_rebase_trace_count;
                records.reserve(expected_capacity);
                std::vector<SessionDiagnostics::TraceCategoryCount> counts;
                counts.reserve(4);
                const auto add_packets = [&records, &counts](const char* source,
                    const std::vector<AudioPathPacketTrace>& packets, uint64_t dropped,
                    uint64_t discarded_after_incident) {
                    const std::string source_name(source);
                    for (size_t i = 0; i < packets.size(); ++i) {
                        const auto& r = packets[i];
                        records.push_back("{\"type\":\"packet\",\"source\":\"" + source_name +
                            "\",\"index\":" + std::to_string(i) +
                            ",\"arrival_qpc\":" + std::to_string(r.arrival_qpc_ticks) +
                            ",\"sequence\":" + std::to_string(r.sequence) +
                            ",\"retention\":\"" +
                                (r.sequence < 128 ? std::string("startup") : std::string("rolling")) + "\"" +
                            ",\"device_qpc_100ns\":" + std::to_string(r.device_qpc_100ns) +
                            ",\"device_position\":" + std::to_string(r.device_position) +
                            ",\"flags\":" + std::to_string(r.flags) +
                            ",\"timestamp_valid\":" + (r.timestamp_valid ? "true" : "false") +
                            ",\"timestamp_mapped\":" + (r.timestamp_mapped ? "true" : "false") +
                            ",\"mapped_session_pts_100ns\":" + std::to_string(r.mapped_session_pts_100ns) +
                            ",\"input_frames\":" + std::to_string(r.input_frames) +
                            ",\"input_rate\":" + std::to_string(r.input_sample_rate) +
                            ",\"input_tone_offset_frames\":" + std::to_string(r.input_tone_offset_frames) +
                            ",\"input_tone\":" + tone_metrics_json(r.input_tone) +
                            ",\"resampler_output_pts_100ns\":" + std::to_string(r.resampler_output_pts_100ns) +
                            ",\"output_frames\":" + std::to_string(r.output_frames) +
                            ",\"output_rate\":" + std::to_string(r.output_sample_rate) +
                            ",\"output_tone_offset_frames\":" + std::to_string(r.output_tone_offset_frames) +
                            ",\"output_tone\":" + tone_metrics_json(r.output_tone) + "}");
                    }
                    const uint64_t total_dropped = dropped + discarded_after_incident;
                    counts.push_back({source_name + "_packets",
                                      packets.size() + total_dropped,
                                      packets.size(), total_dropped});
                };
                add_packets("microphone", microphone, microphone_dropped, microphone_after_incident);
                add_packets("loopback", loopback, loopback_dropped, loopback_after_incident);
                diagnostics_.write_event(L"event=audio_packet_trace_retention microphone_overwritten=" +
                    std::to_wstring(microphone_dropped) + L" microphone_discarded_after_incident=" +
                    std::to_wstring(microphone_after_incident) + L" loopback_overwritten=" +
                    std::to_wstring(loopback_dropped) + L" loopback_discarded_after_incident=" +
                    std::to_wstring(loopback_after_incident));
                for (size_t i = 0; i < mixed_audio_trace_count; ++i) {
                    const auto& r = mixed_audio_trace[i];
                    records.push_back("{\"type\":\"mixer_block\",\"index\":" +
                        std::to_string(i) + ",\"pts_100ns\":" + std::to_string(r.block_pts_100ns) +
                        ",\"tone_offset_frames\":" + std::to_string(r.tone_offset_frames) +
                        ",\"metrics\":" + tone_metrics_json(r.metrics) + "}");
                }
                counts.push_back({"mixer_blocks", mixed_audio_trace_count + mixed_audio_trace_dropped,
                                  mixed_audio_trace_count, mixed_audio_trace_dropped});
                for (size_t i = 0; i < audio_rebase_trace_count; ++i) {
                    const auto& r = audio_rebase_trace[i];
                    records.push_back("{\"type\":\"rebase\",\"index\":" + std::to_string(i) +
                        ",\"source\":\"" + (r.microphone ? "microphone" : "loopback") +
                        "\",\"input_pts_100ns\":" + std::to_string(r.input_pts_100ns) +
                        ",\"media_origin_pts_100ns\":" + std::to_string(r.media_origin_pts_100ns) +
                        ",\"rebased_pts_100ns\":" + std::to_string(r.rebased_pts_100ns) +
                        ",\"frames\":" + std::to_string(r.frames) +
                        ",\"trimmed_frames\":" + std::to_string(r.trimmed_frames) +
                        ",\"discarded_frames\":" + std::to_string(r.discarded_frames) + "}");
                }
                counts.push_back({"rebase_packets", audio_rebase_trace_count + audio_rebase_trace_dropped,
                                  audio_rebase_trace_count, audio_rebase_trace_dropped});
                for (const auto& count : counts) {
                    expected_records += count.expected;
                    dropped_records += count.dropped;
                }
                recorded_records = records.size();
                exported = diagnostics_.write_audio_path_trace_artifact(records, counts, &export_error);
            } catch (...) {
                export_error = ERROR_NOT_ENOUGH_MEMORY;
            }
            diagnostics_.write_event(L"event=audio_path_trace_export status=" +
                std::wstring(exported ?
                    (expected_records == recorded_records && dropped_records == 0 ? L"complete" : L"partial") :
                    L"failed") + L" expected=" + std::to_wstring(expected_records) +
                L" exported=" + std::to_wstring(recorded_records) +
                L" dropped=" + std::to_wstring(dropped_records) +
                L" error=" + std::to_wstring(export_error));
        }
        diagnostics_.write_event(L"event=adaptive_controller_final encoded_inputs=" +
            std::to_wstring(encoded_inputs) + L" encoded_outputs=" +
            std::to_wstring(encoded_outputs) + L" video_written=" +
            std::to_wstring(video_written) + L" audio_written=" +
            std::to_wstring(audio_written) + L" coordinator_pending=" +
            std::to_wstring(coordinator.pending_samples()) + L" cancelled_captures=" +
            std::to_wstring(cancelled_captures) + L" coalesced_captures=" +
            std::to_wstring(coalesced_captures) + L" paused_capture_discards=" +
            std::to_wstring(discarded_during_pause) + L" wakeups=" +
            std::to_wstring(controller_wakeups) + L" stop_cutoff_pts=" +
            std::to_wstring(cutoff) + L" video_end_pts=" +
            std::to_wstring(last_video_end_pts_100ns) + L" audio_end_pts=" +
            std::to_wstring(last_audio_end_pts_100ns) + L" coordinator_pending_peak=" +
            std::to_wstring(coordinator.pending_high_watermark()) +
            L" coordinator_retained_bytes=" + std::to_wstring(coordinator.retained_bytes()) +
            L" coordinator_retained_bytes_peak=" +
            std::to_wstring(coordinator.retained_bytes_high_watermark()) +
            L" unresolved_age_peak_100ns=" +
            std::to_wstring(coordinator.unresolved_age_high_watermark_100ns()) +
            L" surface_pool_capacity=" + std::to_wstring(surface_pool_capacity) +
            L" surface_pool_telemetry_active_at_start=" +
            (surface_pool_at_start.active ? L"true" : L"false") +
            L" surface_pool_leased_peak=" + std::to_wstring(surface_pool.leased_high_water) +
            L" surface_pool_leased_at_end=" + std::to_wstring(surface_pool.leased) +
            L" surface_pool_telemetry_active=" + (surface_pool.active ? L"true" : L"false") +
            L" retained_capture_count=" +
            std::to_wstring(retained_sources.held_capture_ids().size()) +
            L" audio_preroll_peak_packets=" +
            std::to_wstring(audio_preroll.packets_high_watermark()) +
            L" audio_preroll_peak_allocated_bytes=" +
            std::to_wstring(audio_preroll.allocated_bytes_high_watermark()) +
            L" audio_preroll_peak_duration_100ns=" +
            std::to_wstring(audio_preroll.duration_high_watermark_100ns()) +
            L" audio_late_frames=" + std::to_wstring(mixer.stats().late_packet_frames) +
            L" audio_dropped_packets=" + std::to_wstring(mixer.stats().dropped_packets) +
            L" audio_rejected_packets=" + std::to_wstring(mixer.stats().rejected_packets) +
            L" heartbeat_submissions=" + std::to_wstring(heartbeat_submissions) +
            L" heartbeat_late_count=" + std::to_wstring(heartbeat_late_count) +
            L" heartbeat_max_lateness_100ns=" +
            std::to_wstring(heartbeat_max_lateness_100ns) +
            L" missed_refresh_deadlines=" + std::to_wstring(missed_refresh_deadlines) +
            L" pacer_missed_refresh_deadlines=" +
            std::to_wstring(pacer.missed_refresh_deadline_count()));
        const auto backpressure = encoder_backpressure_metrics_.snapshot();
        diagnostics_.write_event(L"event=adaptive_encoder_capacity_final attempts=" +
            std::to_wstring(backpressure.attempts) + L" recoveries=" +
            std::to_wstring(backpressure.recoveries) + L" cancellations=" +
            std::to_wstring(backpressure.cancellations) + L" timeouts=" +
            std::to_wstring(backpressure.timeouts) + L" failures=" +
            std::to_wstring(backpressure.failures) + L" max_wait_us=" +
            std::to_wstring(backpressure.max_wait_us) + L" p95_wait_us=" +
            std::to_wstring(backpressure.wait_us.p95_upper_us));
        if (encoded_inputs != encoded_outputs || encoded_outputs != video_written)
            fail(L"adaptive_video_accounting_mismatch");
        if (encoded_inputs == 0 || video_written == 0)
            fail(L"adaptive_no_video_samples");
    } else if (origin_session_pts < 0 && !failure) {
        diagnostics_.write_event(L"event=adaptive_recording_no_video_origin");
        fail(L"adaptive_no_video_origin");
    }
    audio_mixer_stats_ = mixer.stats();

    SessionDiagnostics::RecordingTimingInfo timing_info;
    timing_info.clock_anchor_qpc = sync_.anchor_qpc();
    timing_info.clock_qpc_frequency = sync_.qpc_frequency();
    timing_info.media_origin_session_pts = origin_session_pts;
    const int64_t stop_session_pts = recording_stop_boundary_.cutoff_pts();
    timing_info.media_stop_cutoff_pts =
        origin_session_pts >= 0 && stop_session_pts >= origin_session_pts
            ? stop_session_pts - origin_session_pts : -1;
    for (const auto& interval : sync_.pause_intervals_qpc_snapshot())
        timing_info.pause_intervals_qpc.emplace_back(interval.start_qpc, interval.end_qpc);
    timing_info.build_commit = SR_BUILD_COMMIT;
    timing_info.build_tree = SR_BUILD_TREE_STATE;
    timing_info.build_configuration = SR_BUILD_CONFIGURATION;
    timing_info.encoder_mode = L"adaptive_experimental";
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

} // namespace sr
