#include <windows.h>
#include <mfapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "audio/adaptive_audio_progression.h"
#include "audio/audio_engine.h"
#include "audio/audio_mixer.h"
#include "audio/audio_sample_factory.h"
#include "build_info.h"
#include "capture/capture_engine.h"
#include "encoder/encoder_probe.h"
#include "encoder/video_encoder.h"
#include "storage/mux_writer.h"
#include "sync/adaptive_frame_pacer.h"
#include "sync/adaptive_sample_coordinator.h"
#include "sync/sync_manager.h"
#include "utils/pipeline_wake_signal.h"

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace {
constexpr int64_t kTicksPerSecond = 10'000'000;
constexpr int64_t kReorderMargin = 300'000;
constexpr int64_t kAudioBlockTicks = 100'000;
constexpr int64_t kAudioLeadTicks = 15'000'000;
constexpr uint32_t kFps = 60;
constexpr uint32_t kBitrate = 5'000'000;
constexpr uint32_t kDurationSeconds = 6;

struct RuntimeGuard {
    bool com = false;
    bool mf = false;
    ~RuntimeGuard() { if (mf) MFShutdown(); if (com) CoUninitialize(); }
};
struct EncodedSample {
    ComPtr<IMFSample> sample;
    uint64_t payload_bytes = 0;
    uint64_t allocation_bytes = 0;
};
using Coordinator = sr::AdaptiveSampleCoordinator<EncodedSample>;
struct SourceFrame {
    uint64_t id = 0;
    ComPtr<ID3D11Texture2D> texture;
    std::shared_ptr<sr::TextureSurfaceLease> lease;
};

bool touch(const fs::path& path) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    return static_cast<bool>(out);
}

bool launch_workload(const fs::path& executable, const fs::path& directory,
                     PROCESS_INFORMATION& process, fs::path& ready,
                     fs::path& start, fs::path& stop, fs::path& events) {
    const auto suffix = std::to_wstring(GetCurrentProcessId());
    ready = directory / (L"adaptive-ready-" + suffix + L".flag");
    start = directory / (L"adaptive-start-" + suffix + L".flag");
    stop = directory / (L"adaptive-stop-" + suffix + L".flag");
    events = directory / (L"adaptive-workload-" + suffix + L".log");
    std::error_code ignored;
    fs::remove(ready, ignored); fs::remove(start, ignored); fs::remove(stop, ignored);
    std::wstring command = L"\"" + executable.wstring() + L"\" --scenario av-sync --fps 10 --duration " +
        std::to_wstring(kDurationSeconds) + L" --ready-file \"" + ready.wstring() +
        L"\" --start-file \"" + start.wstring() + L"\" --stop-file \"" + stop.wstring() +
        L"\" --events-file \"" + events.wstring() + L"\"";
    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(L'\0');
    STARTUPINFOW si{}; si.cb = sizeof(si);
    return CreateProcessW(executable.c_str(), mutable_command.data(), nullptr, nullptr,
        FALSE, 0, nullptr, directory.c_str(), &si, &process) != FALSE;
}

HRESULT create_audio_output(const sr::MixedAudioBlock& block, ComPtr<IMFSample>& sample) {
    if (block.stereo.size() > MAXDWORD / sizeof(float)) return E_INVALIDARG;
    ComPtr<IMFMediaBuffer> buffer;
    const DWORD bytes = static_cast<DWORD>(block.stereo.size() * sizeof(float));
    HRESULT hr = sr::create_audio_sample(bytes, &sample, &buffer);
    if (FAILED(hr)) return hr;
    BYTE* data = nullptr;
    hr = buffer->Lock(&data, nullptr, nullptr);
    if (FAILED(hr) || !data) return FAILED(hr) ? hr : E_POINTER;
    memcpy(data, block.stereo.data(), bytes);
    hr = buffer->Unlock();
    if (SUCCEEDED(hr)) hr = buffer->SetCurrentLength(bytes);
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(block.pts);
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(
        static_cast<int64_t>(block.frames) * kTicksPerSecond / sr::AudioTimelineMixer::kOutputRate);
    return hr;
}

bool sample_storage_bytes(IMFSample* sample, uint64_t& payload, uint64_t& allocation) {
    payload = 0; allocation = 0;
    if (!sample) return false;
    DWORD count = 0;
    if (FAILED(sample->GetBufferCount(&count)) || count == 0) return false;
    for (DWORD index = 0; index < count; ++index) {
        ComPtr<IMFMediaBuffer> buffer;
        if (FAILED(sample->GetBufferByIndex(index, &buffer)) || !buffer) return false;
        DWORD current = 0, maximum = 0;
        if (FAILED(buffer->GetCurrentLength(&current)) || FAILED(buffer->GetMaxLength(&maximum))) return false;
        if (payload > (std::numeric_limits<uint64_t>::max)() - current ||
            allocation > (std::numeric_limits<uint64_t>::max)() - maximum) return false;
        payload += current;
        allocation += maximum;
    }
    return allocation != 0;
}

bool write_ready(Coordinator& coordinator, sr::MuxWriter& writer, uint64_t& written,
                 std::map<uint64_t, sr::AdaptiveVideoSampleTiming>& timing_by_id) {
    while (auto ready = coordinator.take_ready()) {
        if (!ready->payload || !ready->payload->sample || !ready->timing.duration_100ns ||
            FAILED(ready->payload->sample->SetSampleDuration(*ready->timing.duration_100ns)) ||
            !writer.write_video(ready->payload->sample.Get())) return false;
        timing_by_id.erase(ready->timing.submission_id);
        ++written;
    }
    return true;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 3 || wcscmp(argv[1], L"--output") != 0) {
        std::wcerr << L"Usage: adaptive_recording_probe.exe --output <local.mp4>\n";
        return 2;
    }
    const fs::path output(argv[2]);
    const fs::path directory = output.parent_path().empty() ? fs::current_path() : output.parent_path();
    std::error_code ec; fs::create_directories(directory, ec);
    if (ec) return 3;
    SYSTEM_POWER_STATUS power{}; GetSystemPowerStatus(&power);
    RuntimeGuard runtime;
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) return 4; runtime.com = true;
    hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) return 4; runtime.mf = true;

    wchar_t module_path[32768]{};
    const DWORD module_length = GetModuleFileNameW(nullptr, module_path, static_cast<DWORD>(std::size(module_path)));
    if (module_length == 0 || module_length >= std::size(module_path)) return 5;
    const fs::path workload = fs::path(module_path).parent_path() / L"benchmark_workload.exe";
    PROCESS_INFORMATION process{}; fs::path ready, start, stop, events;
    if (!launch_workload(workload, directory, process, ready, start, stop, events)) return 6;
    bool process_open = true;
    auto close_workload = [&] {
        if (!process_open) return;
        if (stop.empty() || !fs::exists(stop)) (void)touch(stop);
        if (WaitForSingleObject(process.hProcess, 5000) == WAIT_TIMEOUT) {
            TerminateProcess(process.hProcess, ERROR_TIMEOUT);
            WaitForSingleObject(process.hProcess, 2000);
        }
        CloseHandle(process.hThread); CloseHandle(process.hProcess); process_open = false;
    };
    const ULONGLONG ready_deadline = GetTickCount64() + 20'000;
    while (!fs::exists(ready) && GetTickCount64() < ready_deadline) Sleep(10);
    if (!fs::exists(ready)) { close_workload(); return 7; }

    sr::ProbeResult hardware{};
    if (!sr::EncoderProbe::run(hardware)) { close_workload(); return 8; }
    sr::SyncManager clock;
    clock.start();
    auto wake = std::make_shared<sr::PipelineWakeSignal>();
    sr::FrameQueue frames;
    sr::AudioQueue loopback_packets;
    frames.set_wake_signal(wake, sr::PipelineWakeSource::CaptureFrame);
    loopback_packets.set_wake_signal(wake, sr::PipelineWakeSource::LoopbackAudio);
    sr::CaptureEngine capture;
    if (!capture.initialize(hardware.d3d_device.Get(), hardware.d3d_context.Get(), &frames,
            sr::RecordingResolution{1280, 720}, kFps)) { close_workload(); return 9; }
    capture.set_sync_manager(&clock);
    capture.set_sync_anchor_100ns(clock.anchor_100ns());
    sr::AudioEngine audio;
    if (!audio.initialize(&loopback_packets, sr::AudioCaptureMode::Loopback)) {
        capture.stop(); close_workload(); return 10;
    }
    audio.set_sync_manager(&clock);
    audio.set_sync_anchor_100ns(clock.anchor_100ns());

    sr::EncoderProfile profile{};
    profile.width = capture.width(); profile.height = capture.height();
    profile.fps = kFps; profile.bitrate_bps = kBitrate; profile.gop_seconds = 1;
    sr::VideoEncoder encoder;
    if (!encoder.initialize(profile, hardware.dxgi_device_manager.Get(),
            hardware.d3d_device.Get(), hardware.d3d_context.Get()) ||
        encoder.mode() != sr::EncoderMode::HardwareMFT) {
        encoder.shutdown(); capture.stop(); audio.shutdown(); close_workload(); return 11;
    }
    encoder.set_pipeline_wake_signal(wake);
    sr::MuxConfig mux_config{};
    mux_config.video_width = encoder.output_width(); mux_config.video_height = encoder.output_height();
    mux_config.video_fps_num = encoder.output_fps(); mux_config.video_bitrate = encoder.output_bitrate();
    mux_config.audio_sample_rate = 48'000; mux_config.audio_channels = 2;
    mux_config.audio_bits_per_sample = 32; mux_config.audio_is_float = true;
    const fs::path partial = output.parent_path() /
        (output.stem().wstring() + L".partial" + output.extension().wstring());
    sr::MuxWriter writer;
    if (!writer.initialize(partial.wstring(), output.wstring(), mux_config)) {
        encoder.shutdown(); capture.stop(); audio.shutdown(); close_workload(); return 12;
    }

    if (!capture.start() || !audio.start()) {
        capture.stop(); audio.stop(); encoder.shutdown(); writer.abort(); close_workload(); return 13;
    }
    if (!touch(start)) {
        capture.stop(); audio.stop(); encoder.shutdown(); writer.abort(); close_workload(); return 14;
    }

    sr::AdaptiveFramePacer pacer({kFps, 500LL * 10'000});
    Coordinator coordinator({.max_pending_samples = 8, .max_retained_bytes = 16 * 1024 * 1024,
        .max_unresolved_age_100ns = 20 * kTicksPerSecond, .max_audio_lead_100ns = kAudioLeadTicks});
    sr::AdaptiveAudioProgression audio_clock(kReorderMargin);
    sr::AudioTimelineMixer mixer; mixer.begin_timeline(0);
    uint64_t capture_id = 0, encoded_inputs = 0, encoded_outputs = 0, video_written = 0;
    uint64_t audio_written = 0, loopback_packets_count = 0, coordinator_failures = 0;
    uint64_t adaptive_submissions = 0, heartbeat_submissions = 0, change_submissions = 0;
    uint64_t source_surface_hold_peak = 0;
    int64_t first_video_pts = -1, last_video_end_pts = -1, max_sample_duration = 0;
    std::shared_ptr<SourceFrame> active, deferred;
    std::map<uint64_t, sr::AdaptiveVideoSampleTiming> timing_by_id;
    std::deque<sr::AudioPacket> audio_preroll;
    int64_t origin_session_pts = -1;
    bool failed = false;
    std::wstring failure_reason;

    auto fail = [&](const wchar_t* reason) { failed = true; failure_reason = reason; };
    auto write_audio = [&](const sr::MixedAudioBlock& block) {
        ComPtr<IMFSample> sample;
        if (FAILED(create_audio_output(block, sample)) || !writer.write_audio(sample.Get())) return false;
        ++audio_written; return true;
    };
    auto submit_scheduled = [&](const sr::AdaptiveVideoSampleTiming& timing,
                                const std::shared_ptr<SourceFrame>& source) {
        if (!source || !source->texture || timing.submission_id == 0 ||
            coordinator.register_submission(timing, clock.now_pts()) != sr::AdaptiveSampleCoordinatorStatus::Accepted) {
            ++coordinator_failures; fail(L"coordinator_register"); return;
        }
        timing_by_id.emplace(timing.submission_id, timing);
        if (!encoder.encode_frame_adaptive_probe(source->texture.Get(), timing.submission_id,
                timing.pts_100ns, 10'000'000LL / kFps, source->lease)) {
            const auto cancelled = coordinator.cancel_submission(timing.submission_id, timing.epoch);
            ++coordinator_failures;
            (void)cancelled;
            fail(L"encoder_admission"); return;
        }
        ++encoded_inputs;
    };
    auto handle_update = [&](const sr::AdaptiveFrameUpdate& update,
                             const std::shared_ptr<SourceFrame>& current = {}) {
        if (update.finalized) {
            const auto status = coordinator.finalize_duration(update.finalized->submission_id,
                update.finalized->epoch, *update.finalized->duration_100ns, clock.now_pts());
            if (status != sr::AdaptiveSampleCoordinatorStatus::Accepted &&
                status != sr::AdaptiveSampleCoordinatorStatus::Ready) {
                ++coordinator_failures; fail(L"duration_finalize"); return;
            }
            max_sample_duration = (std::max)(max_sample_duration,
                *update.finalized->duration_100ns);
            last_video_end_pts = update.finalized->pts_100ns +
                *update.finalized->duration_100ns;
        }
        if (update.scheduled) {
            auto source = current && current->id == update.scheduled->source_capture_id
                ? current : (active && active->id == update.scheduled->source_capture_id
                    ? active : deferred);
            if (!source || source->id != update.scheduled->source_capture_id) {
                fail(L"scheduled_source_missing"); return;
            }
            active = source;
            if (deferred && deferred->id == source->id) deferred.reset();
            if (first_video_pts < 0) first_video_pts = update.scheduled->pts_100ns;
            ++adaptive_submissions;
            if (update.scheduled->kind == sr::AdaptiveFrameKind::StaticHeartbeat)
                ++heartbeat_submissions;
            else ++change_submissions;
            source_surface_hold_peak = (std::max)(source_surface_hold_peak,
                static_cast<uint64_t>((active ? 1 : 0) + (deferred ? 1 : 0)));
            submit_scheduled(*update.scheduled, source);
        }
    };
    auto drain_outputs = [&]() -> bool {
        sr::VideoEncoder::AsyncEncodedOutput encoded_output;
        while (encoder.try_pop_async_output(encoded_output)) {
            auto found = timing_by_id.find(encoded_output.frame_id);
            if (found == timing_by_id.end() || encoded_output.pts != found->second.pts_100ns) {
                ++coordinator_failures; fail(L"unknown_or_mismatched_encoder_output"); return false;
            }
            auto owner = std::make_shared<EncodedSample>(); owner->sample = std::move(encoded_output.sample);
            if (!sample_storage_bytes(owner->sample.Get(), owner->payload_bytes, owner->allocation_bytes)) {
                ++coordinator_failures; fail(L"encoder_output_size_unavailable"); return false;
            }
            const auto status = coordinator.accept_output(encoded_output.frame_id, found->second.epoch,
                encoded_output.pts, owner, owner->allocation_bytes, clock.now_pts());
            if (status != sr::AdaptiveSampleCoordinatorStatus::Accepted &&
                status != sr::AdaptiveSampleCoordinatorStatus::Ready) {
                ++coordinator_failures; fail(L"encoder_output_rejected"); return false;
            }
            ++encoded_outputs;
            if (!write_ready(coordinator, writer, video_written, timing_by_id)) {
                fail(L"video_mux"); return false;
            }
        }
        return true;
    };
    auto admit_audio_packet = [&](sr::AudioPacket&& packet) {
        const auto rebased = sr::rebase_audio_packet_to_origin(packet, origin_session_pts);
        if (!rebased.retained) return true;
        const auto pushed = mixer.push(std::move(packet), false);
        if (!pushed.accepted || pushed.rejected || pushed.dropped_packets || pushed.late_frames) {
            fail(L"audio_mixer_loss"); return false;
        }
        return true;
    };
    auto process_audio_packets = [&] {
        while (auto packet = loopback_packets.try_pop()) {
            ++loopback_packets_count;
            if (origin_session_pts < 0) {
                if (audio_preroll.size() >= 32) { fail(L"audio_preroll_limit"); return; }
                audio_preroll.push_back(std::move(*packet));
            } else if (!admit_audio_packet(std::move(*packet))) return;
        }
    };
    auto advance_audio = [&](bool final = false, int64_t final_cutoff = 0) {
        if (origin_session_pts < 0) return;
        int64_t watermark = 0;
        if (final) watermark = final_cutoff;
        else {
            const auto safe = audio_clock.safe_watermark(clock.now_pts(), coordinator.audio_admission_limit_100ns());
            if (!safe) return;
            watermark = *safe;
        }
        for (unsigned count = 0; count < 100; ++count) {
            auto block = mixer.take_until(watermark, coordinator.audio_admission_limit_100ns());
            if (!block) break;
            if (!write_audio(*block)) { fail(L"audio_mux"); return; }
        }
    };

    LARGE_INTEGER qpc_freq{}; QueryPerformanceFrequency(&qpc_freq);
    const ULONGLONG run_deadline = GetTickCount64() + (kDurationSeconds + 8) * 1000;
    while (!failed && GetTickCount64() < run_deadline && WaitForSingleObject(process.hProcess, 0) != WAIT_OBJECT_0) {
        const auto wake_snapshot = wake->probe_snapshot();
        process_audio_packets();
        while (auto frame = frames.try_pop()) {
            const int64_t source_pts = frame->pts;
            if (origin_session_pts < 0) {
                origin_session_pts = source_pts;
                if (audio_clock.begin(origin_session_pts) != sr::AdaptiveAudioTimelineStatus::Ok) {
                    fail(L"audio_origin"); break;
                }
                while (!audio_preroll.empty()) {
                    auto preroll = std::move(audio_preroll.front());
                    audio_preroll.pop_front();
                    if (!admit_audio_packet(std::move(preroll))) break;
                }
                if (failed) break;
            }
            if (source_pts < origin_session_pts) continue;
            auto source = std::make_shared<SourceFrame>();
            source->id = ++capture_id;
            source->texture = std::move(frame->texture);
            source->lease = std::move(frame->surface_lease);
            const int64_t media_pts = source_pts - origin_session_pts;
            const auto update = pacer.observe_capture(source->id, media_pts, true,
                encoder.input_capacity_available());
            if (update.status == sr::AdaptiveFrameStatus::Scheduled) {
                handle_update(update, source);
                deferred.reset();
            } else if (update.status == sr::AdaptiveFrameStatus::Deferred ||
                       update.status == sr::AdaptiveFrameStatus::Coalesced ||
                       update.status == sr::AdaptiveFrameStatus::EncoderUnavailable) {
                deferred = std::move(source);
            } else if (update.status != sr::AdaptiveFrameStatus::NoChange) {
                fail(L"capture_schedule"); break;
            }
        }
        if (failed) break;
        if (!drain_outputs()) break;
        process_audio_packets();
        if (origin_session_pts >= 0) {
            const int64_t now_pts = (std::max)(int64_t{0}, clock.now_pts() - origin_session_pts);
            const auto update = pacer.advance(now_pts, encoder.input_capacity_available());
            if (update.status == sr::AdaptiveFrameStatus::Scheduled) handle_update(update);
            else if (update.status == sr::AdaptiveFrameStatus::InvalidState ||
                     update.status == sr::AdaptiveFrameStatus::InvalidBoundary) fail(L"pacer_advance");
            advance_audio();
        }
        if (coordinator.has_expired(clock.now_pts())) fail(L"unresolved_video_expired");
        if (failed) break;

        int64_t deadline_pts = origin_session_pts >= 0 ? pacer.next_deadline_pts(
            encoder.input_capacity_available()).value_or(-1) : -1;
        if (origin_session_pts >= 0) {
            const int64_t audio_due = mixer.next_block_pts_100ns() + kAudioBlockTicks + kReorderMargin;
            if (audio_due <= coordinator.audio_admission_limit_100ns() &&
                (deadline_pts < 0 || audio_due < deadline_pts)) deadline_pts = audio_due;
        }
        if (deadline_pts >= 0 && qpc_freq.QuadPart > 0) {
            const int64_t now_media = (std::max)(int64_t{0}, clock.now_pts() - origin_session_pts);
            const int64_t rem = deadline_pts - now_media;
            if (rem <= 0) continue;
            LARGE_INTEGER now_qpc{}; QueryPerformanceCounter(&now_qpc);
            const int64_t qpc_deadline = now_qpc.QuadPart + static_cast<int64_t>(
                static_cast<long double>(rem) * qpc_freq.QuadPart / kTicksPerSecond);
            (void)wake->wait_for_change_high_resolution_probe(wake_snapshot, qpc_deadline);
        } else {
            if (!encoder.input_capacity_available()) (void)encoder.register_input_capacity_waiter();
            const ULONGLONG now_ms = GetTickCount64();
            const auto until_watchdog = std::chrono::milliseconds(
                now_ms < run_deadline ? run_deadline - now_ms : 1);
            (void)wake->wait_for_change(wake_snapshot.generation, until_watchdog);
        }
    }

    const bool workload_completed = WaitForSingleObject(process.hProcess, 0) == WAIT_OBJECT_0;
    if (!workload_completed && !failed) fail(L"workload_timeout");
    if (origin_session_pts < 0 && !failed) fail(L"no_opening_video_frame");
    if (!touch(stop)) fail(L"workload_stop_signal");
    capture.stop(); audio.stop();
    const int64_t session_cutoff = clock.now_pts();
    const int64_t media_cutoff = origin_session_pts >= 0
        ? (std::max)(int64_t{0}, session_cutoff - origin_session_pts) : 0;
    process_audio_packets();
    if (origin_session_pts >= 0) {
        const auto stopped = pacer.stop(media_cutoff);
        if (stopped.finalized) handle_update(stopped);
        if (audio_clock.stop(media_cutoff) != sr::AdaptiveAudioTimelineStatus::Ok) fail(L"audio_stop_boundary");
    }
    std::vector<sr::VideoEncoder::AsyncEncodedOutput> drained;
    const bool encoder_drained = encoder.flush(drained);
    for (auto& drained_output : drained) {
        auto found = timing_by_id.find(drained_output.frame_id);
        if (found == timing_by_id.end() || drained_output.pts != found->second.pts_100ns) { fail(L"drain_identity"); break; }
        auto owner = std::make_shared<EncodedSample>(); owner->sample = std::move(drained_output.sample);
        if (!sample_storage_bytes(owner->sample.Get(), owner->payload_bytes, owner->allocation_bytes)) {
            fail(L"drain_output_size_unavailable"); break;
        }
        const auto status = coordinator.accept_output(drained_output.frame_id, found->second.epoch,
            drained_output.pts, owner, owner->allocation_bytes, clock.now_pts());
        if (status != sr::AdaptiveSampleCoordinatorStatus::Accepted && status != sr::AdaptiveSampleCoordinatorStatus::Ready) {
            fail(L"drain_output_rejected"); break;
        }
        ++encoded_outputs;
    }
    if (!encoder_drained || coordinator.pending_samples() != 0 ||
        !write_ready(coordinator, writer, video_written, timing_by_id)) {
        fail(L"encoder_or_coordinator_drain");
    }
    // Drain only complete PCM blocks within the shared stop cutoff and the
    // bounded interleave horizon; never synthesize past the requested end.
    if (origin_session_pts >= 0) {
        for (unsigned count = 0; count < 1000; ++count) {
            auto block = mixer.take_until(media_cutoff, coordinator.audio_admission_limit_100ns());
            if (!block) break;
            if (!write_audio(*block)) { fail(L"final_audio_drain"); break; }
        }
    }
    const bool writer_finalized = writer.finalize();
    if (!writer_finalized) fail(L"writer_finalize");
    encoder.shutdown(); audio.shutdown();
    const uint64_t frame_drops = capture.frames_dropped() + capture.queue_drops();
    const auto mixer_stats = mixer.stats();
    const auto writer_stats = writer.snapshot();
    if (frame_drops != 0) fail(L"capture_queue_loss");
    if (audio.queue_drops() != 0) fail(L"loopback_queue_loss");
    if (writer_stats.failed || writer_stats.write_failures != 0) fail(L"writer_loss");
    DWORD workload_exit = 0; GetExitCodeProcess(process.hProcess, &workload_exit);
    if (workload_exit != 0) fail(L"workload_failed");
    close_workload();

    std::wcout << L"event=adaptive_recording_probe_result outcome=" << (failed ? L"failed" : L"complete")
        << L" failure=" << failure_reason << L" build_commit=" << SR_BUILD_COMMIT
        << L" tree_state=" << SR_BUILD_TREE_STATE << L" power="
        << (power.ACLineStatus == 1 ? L"AC" : L"battery_or_unknown")
        << L" battery_percent=" << static_cast<unsigned>(power.BatteryLifePercent)
        << L" duration_seconds=" << kDurationSeconds << L" heartbeat_ms=500 fps=" << kFps
        << L" captured=" << capture.frames_captured() << L" capture_drops=" << frame_drops
        << L" audio_packets=" << loopback_packets_count << L" encoded_inputs=" << encoded_inputs
        << L" encoded_outputs=" << encoded_outputs << L" video_written=" << video_written
        << L" adaptive_submissions=" << adaptive_submissions
        << L" change_submissions=" << change_submissions
        << L" heartbeat_submissions=" << heartbeat_submissions
        << L" first_video_pts=" << first_video_pts << L" last_video_end_pts=" << last_video_end_pts
        << L" max_sample_duration_100ns=" << max_sample_duration
        << L" audio_written=" << audio_written
        << L" generated_silence_frames=" << mixer_stats.generated_silence_frames
        << L" late_audio_frames=" << mixer_stats.late_packet_frames
        << L" audio_mixer_drops=" << mixer_stats.dropped_packets
        << L" source_surface_hold_peak=" << source_surface_hold_peak
        << L" coordinator_failures=" << coordinator_failures
        << L" retained_allocation_peak_bytes=" << coordinator.retained_bytes_high_watermark()
        << L" writer_losses=" << writer_stats.write_failures
        << L" writer_video_written=" << writer_stats.video_samples_written
        << L" writer_audio_written=" << writer_stats.audio_samples_written
        << L" writer_queue_peak_samples=" << writer_stats.queue.packet_high_watermark
        << L" writer_queue_peak_bytes=" << writer_stats.queue.queued_bytes_high_watermark
        << L" writer_max_call_us=" << writer_stats.write_max_us
        << L" writer_finalized=" << (writer_finalized ? 1 : 0)
        << L" workload_exit=" << workload_exit
        << L" output=" << output.wstring() << L"\n";
    return failed ? 15 : 0;
}
