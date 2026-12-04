#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "build_info.h"
#include "encoder/encoder_probe.h"
#include "encoder/video_encoder.h"
#include "storage/mux_writer.h"
#include "sync/adaptive_frame_pacer.h"
#include "sync/adaptive_sample_coordinator.h"

using Microsoft::WRL::ComPtr;

namespace {
constexpr uint32_t kWidth = 1280;
constexpr uint32_t kHeight = 720;
constexpr uint32_t kFps = 60;
constexpr uint32_t kBitrate = 5'000'000;
constexpr int64_t kTicksPerSecond = 10'000'000;
constexpr int64_t kTicksPerMillisecond = 10'000;
constexpr int64_t kAudioBlockTicks = 100'000; // 480 stereo PCM frames at 48 kHz.
constexpr int64_t kAudioLeadLimitTicks = 15'000'000; // 1.5 seconds.
constexpr int64_t kMaxUnresolvedAgeTicks = 20'000'000; // 2 seconds.
constexpr int64_t kTotalTicks = 4 * kTicksPerSecond;
constexpr int64_t kCaptureChangeTicks[] = {12'000'000, 26'000'000};
constexpr uint64_t kCaptureChangeIds[] = {101, 102};
constexpr uint8_t kCaptureChangeLuma[] = {192, 64};
constexpr int64_t kMftDurationHintTicks = (kTicksPerSecond + kFps - 1) / kFps;

struct RuntimeGuard {
    bool com = false;
    bool mf = false;
    ~RuntimeGuard() {
        if (mf) MFShutdown();
        if (com) CoUninitialize();
    }
};

struct EncodedSampleOwner { ComPtr<IMFSample> sample; };
using Coordinator = sr::AdaptiveSampleCoordinator<EncodedSampleOwner>;

struct SourceTexture {
    uint64_t capture_id = 0;
    ComPtr<ID3D11Texture2D> texture;
};

struct SampleSummary {
    uint64_t submission_id = 0;
    uint64_t source_capture_id = 0;
    int64_t pts_100ns = 0;
    int64_t duration_100ns = 0;
    sr::AdaptiveFrameKind kind = sr::AdaptiveFrameKind::Opening;
};

struct Metrics {
    uint64_t output_before_duration = 0;
    uint64_t duration_before_output = 0;
    uint64_t output_identity_errors = 0;
    uint64_t content_changes = 0;
    uint64_t heartbeat_samples = 0;
    uint64_t maximum_audio_lead_100ns = 0;
    uint64_t pcm_submitted = 0;
    uint64_t source_texture_peak_count = 0;
    std::vector<SampleSummary> samples;
    std::string error;
};

std::wstring partial_path_for(const std::wstring& path) {
    if (path.size() >= 4 && path.substr(path.size() - 4) == L".mp4") {
        return path.substr(0, path.size() - 4) + L".partial.mp4";
    }
    return path + L".partial.mp4";
}

std::string narrow(const std::wstring& value) {
    if (value.empty()) return {};
    const int count = WideCharToMultiByte(CP_UTF8, 0, value.data(),
        static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (count <= 0) return {};
    std::string result(static_cast<size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
        result.data(), count, nullptr, nullptr);
    return result;
}

int64_t media_pts_now(std::chrono::steady_clock::time_point start) {
    const auto elapsed = std::chrono::steady_clock::now() - start;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() / 100;
}

HRESULT create_nv12_texture(ID3D11Device* device, ID3D11DeviceContext* context,
                            uint8_t luma, ComPtr<ID3D11Texture2D>& texture) {
    if (!device || !context) return E_POINTER;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = kWidth;
    desc.Height = kHeight;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
    HRESULT hr = device->CreateTexture2D(&desc, nullptr, &texture);
    if (FAILED(hr)) return hr;

    const size_t y_bytes = static_cast<size_t>(kWidth) * kHeight;
    std::vector<uint8_t> pixels(y_bytes + y_bytes / 2, 128);
    std::fill(pixels.begin(), pixels.begin() + static_cast<ptrdiff_t>(y_bytes), luma);
    context->UpdateSubresource(texture.Get(), 0, nullptr, pixels.data(), kWidth,
                               static_cast<UINT>(pixels.size()));
    return S_OK;
}

HRESULT create_silence_sample(int64_t pts, ComPtr<IMFSample>& sample) {
    constexpr DWORD bytes = 480 * 2 * sizeof(int16_t);
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = MFCreateMemoryBuffer(bytes, &buffer);
    if (FAILED(hr)) return hr;
    BYTE* data = nullptr;
    hr = buffer->Lock(&data, nullptr, nullptr);
    if (FAILED(hr) || !data) return FAILED(hr) ? hr : E_POINTER;
    ZeroMemory(data, bytes);
    const HRESULT unlock_hr = buffer->Unlock();
    const HRESULT length_hr = SUCCEEDED(unlock_hr) ? buffer->SetCurrentLength(bytes) : unlock_hr;
    if (FAILED(length_hr)) return length_hr;
    hr = MFCreateSample(&sample);
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(pts);
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(kAudioBlockTicks);
    return hr;
}

void update_atomic_max(std::atomic<uint64_t>& target, uint64_t value) {
    uint64_t current = target.load(std::memory_order_relaxed);
    while (value > current && !target.compare_exchange_weak(
               current, value, std::memory_order_relaxed)) {}
}

int64_t ticks_to_ms(int64_t ticks) {
    return ticks / kTicksPerMillisecond;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 4 || wcscmp(argv[1], L"--heartbeat-ms") != 0) {
        std::wcerr << L"Usage: adaptive_live_coordinator_probe.exe --heartbeat-ms "
                      L"500|1000 <output.mp4>\n";
        return 2;
    }
    wchar_t* parse_end = nullptr;
    const unsigned long parsed = wcstoul(argv[2], &parse_end, 10);
    if (!parse_end || *parse_end != L'\0' || (parsed != 500 && parsed != 1000)) {
        std::wcerr << L"Heartbeat interval must be 500 or 1000 ms.\n";
        return 2;
    }
    const uint32_t heartbeat_ms = static_cast<uint32_t>(parsed);
    const int64_t heartbeat_ticks = static_cast<int64_t>(heartbeat_ms) * kTicksPerMillisecond;
    const std::wstring output_path = argv[3];
    std::error_code fs_error;
    const auto parent = std::filesystem::path(output_path).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, fs_error);
    if (fs_error) return 3;

    RuntimeGuard runtime;
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) return 3;
    runtime.com = true;
    hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) return 3;
    runtime.mf = true;

    sr::ProbeResult hardware{};
    if (!sr::EncoderProbe::run(hardware)) return 4;
    sr::EncoderProfile profile{};
    profile.width = kWidth;
    profile.height = kHeight;
    profile.fps = kFps;
    profile.bitrate_bps = kBitrate;
    profile.gop_seconds = 1;
    sr::VideoEncoder encoder;
    if (!encoder.initialize(profile, hardware.dxgi_device_manager.Get(),
                            hardware.d3d_device.Get(), hardware.d3d_context.Get()) ||
        encoder.mode() != sr::EncoderMode::HardwareMFT) {
        encoder.shutdown();
        return 5;
    }

    sr::MuxConfig mux_config{};
    mux_config.video_width = kWidth;
    mux_config.video_height = kHeight;
    mux_config.video_fps_num = kFps;
    mux_config.video_fps_den = 1;
    mux_config.video_bitrate = kBitrate;
    mux_config.audio_sample_rate = 48'000;
    mux_config.audio_channels = 2;
    mux_config.audio_bits_per_sample = 16;
    mux_config.audio_is_float = false;
    sr::MuxWriter muxer;
    if (!muxer.initialize(partial_path_for(output_path), output_path, mux_config)) {
        encoder.shutdown();
        return 6;
    }

    sr::AdaptiveFramePacer pacer({kFps, heartbeat_ticks});
    Coordinator coordinator({.max_pending_samples = 8,
                             .max_retained_bytes = 8 * 1024 * 1024,
                             .max_unresolved_age_100ns = kMaxUnresolvedAgeTicks,
                             .max_audio_lead_100ns = kAudioLeadLimitTicks});
    if (!pacer.valid() || !coordinator.valid()) {
        encoder.shutdown();
        muxer.abort();
        return 7;
    }

    Metrics metrics{};
    std::vector<SourceTexture> sources;
    SourceTexture opening_source{1, {}};
    bool ok = SUCCEEDED(create_nv12_texture(hardware.d3d_device.Get(),
        hardware.d3d_context.Get(), 64, opening_source.texture));
    sources.push_back(std::move(opening_source));
    metrics.source_texture_peak_count = sources.size();
    if (!ok) {
        encoder.shutdown();
        muxer.abort();
        return 8;
    }

    std::map<uint64_t, sr::AdaptiveVideoSampleTiming> encoder_id_to_timing;
    std::atomic<int64_t> audio_admit_through{kAudioLeadLimitTicks};
    std::atomic<int64_t> earliest_video_pts{0};
    std::atomic<uint64_t> audio_max_lead{0};
    std::atomic<uint64_t> pcm_submitted{0};
    std::atomic<bool> audio_failed{false};
    std::atomic<bool> audio_stop{false};
    std::mutex audio_gate_mutex;
    std::condition_variable audio_gate_cv;

    const auto timeline_start = std::chrono::steady_clock::now();
    auto refresh_audio_gate = [&] {
        const int64_t earliest = coordinator.earliest_unresolved_pts().value_or(-1);
        {
            // The gate predicate is checked while holding this same mutex.
            // Updating it under the mutex closes the notify-before-wait race.
            std::lock_guard lock(audio_gate_mutex);
            earliest_video_pts.store(earliest, std::memory_order_release);
            audio_admit_through.store(coordinator.audio_admission_limit_100ns(),
                                      std::memory_order_release);
        }
        audio_gate_cv.notify_all();
    };

    std::thread audio_producer([&] {
        const HRESULT thread_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(thread_co)) {
            audio_failed.store(true, std::memory_order_release);
            return;
        }
        for (int64_t pts = 0; pts < kTotalTicks; pts += kAudioBlockTicks) {
            const auto deadline = timeline_start + std::chrono::nanoseconds(pts * 100);
            std::this_thread::sleep_until(deadline);
            {
                std::unique_lock lock(audio_gate_mutex);
                audio_gate_cv.wait(lock, [&] {
                    return audio_stop.load(std::memory_order_acquire) ||
                           pts <= audio_admit_through.load(std::memory_order_acquire);
                });
            }
            if (audio_stop.load(std::memory_order_acquire)) break;
            ComPtr<IMFSample> sample;
            if (FAILED(create_silence_sample(pts, sample)) || !muxer.write_audio(sample.Get())) {
                audio_failed.store(true, std::memory_order_release);
                break;
            }
            pcm_submitted.fetch_add(1, std::memory_order_relaxed);
            const int64_t anchor = earliest_video_pts.load(std::memory_order_acquire);
            if (anchor >= 0 && pts > anchor) {
                update_atomic_max(audio_max_lead, static_cast<uint64_t>(pts - anchor));
            }
        }
        CoUninitialize();
    });

    uint64_t video_submitted = 0;
    uint64_t encoder_frame_id_expected = 0;
    uint64_t max_video_duration_ticks = 0;
    uint64_t captured_change_count = 0;
    std::wstring mft_name = encoder.active_mft_name_for_probe();
    std::wstring mft_clsid = encoder.active_mft_clsid_for_probe();

    auto write_ready_samples = [&]() -> bool {
        while (auto ready = coordinator.take_ready()) {
            if (!ready->timing.duration_100ns || *ready->timing.duration_100ns <= 0 ||
                !ready->payload || !ready->payload->sample) {
                metrics.error = "Coordinator released a sample without duration or ownership";
                return false;
            }
            const HRESULT time_hr = ready->payload->sample->SetSampleTime(ready->timing.pts_100ns);
            const HRESULT duration_hr = ready->payload->sample->SetSampleDuration(
                *ready->timing.duration_100ns);
            if (FAILED(time_hr) || FAILED(duration_hr) ||
                !muxer.write_video(ready->payload->sample.Get())) {
                metrics.error = "Finalized encoded video sample could not be submitted to writer";
                return false;
            }
            max_video_duration_ticks = (std::max)(max_video_duration_ticks,
                static_cast<uint64_t>(*ready->timing.duration_100ns));
            metrics.samples.push_back({ready->timing.submission_id,
                ready->timing.source_capture_id, ready->timing.pts_100ns,
                *ready->timing.duration_100ns, ready->timing.kind});
            if (ready->timing.kind == sr::AdaptiveFrameKind::StaticHeartbeat) {
                ++metrics.heartbeat_samples;
            }
            ready->payload.reset(); // MuxWriter has taken its own sample reference.
            ++video_submitted;
        }
        refresh_audio_gate();
        return true;
    };

    auto route_output = [&](sr::VideoEncoder::AsyncEncodedOutput&& encoded,
                            int64_t now_pts) -> bool {
        const auto mapping = encoder_id_to_timing.find(encoded.frame_id);
        if (mapping == encoder_id_to_timing.end()) {
            ++metrics.output_identity_errors;
            metrics.error = "Encoder output identity has no registered adaptive submission";
            return false;
        }
        const auto& timing = mapping->second;
        if (!coordinator.has_duration(timing.submission_id)) ++metrics.output_before_duration;
        DWORD bytes = 0;
        if (!encoded.sample || FAILED(encoded.sample->GetTotalLength(&bytes)) || bytes == 0) {
            metrics.error = "Encoder output was empty or had no measurable allocation";
            return false;
        }
        auto owner = std::make_shared<EncodedSampleOwner>();
        owner->sample = std::move(encoded.sample);
        const auto status = coordinator.accept_output(timing.submission_id, timing.epoch,
            encoded.pts, owner, bytes, now_pts);
        if (status != sr::AdaptiveSampleCoordinatorStatus::Accepted &&
            status != sr::AdaptiveSampleCoordinatorStatus::Ready) {
            ++metrics.output_identity_errors;
            metrics.error = "Coordinator rejected encoder output (status=" +
                std::to_string(static_cast<unsigned>(status)) + ")";
            return false;
        }
        encoder_id_to_timing.erase(mapping);
        coordinator.observe_time(now_pts);
        return write_ready_samples();
    };

    auto pump_encoder = [&](int64_t now_pts) -> bool {
        sr::VideoEncoder::AsyncEncodedOutput encoded;
        while (encoder.try_pop_async_output(encoded)) {
            if (!route_output(std::move(encoded), now_pts)) return false;
        }
        if (encoder.async_worker_failed()) {
            metrics.error = "Async encoder worker failed while draining output";
            return false;
        }
        if (coordinator.has_expired(now_pts)) {
            metrics.error = "Unresolved encoder output exceeded the configured age bound";
            return false;
        }
        return true;
    };

    auto submit_scheduled = [&](const sr::AdaptiveVideoSampleTiming& timing) -> bool {
        const auto source = std::find_if(sources.begin(), sources.end(), [&](const SourceTexture& item) {
            return item.capture_id == timing.source_capture_id;
        });
        if (source == sources.end() || !source->texture) {
            metrics.error = "Scheduled source capture texture is unavailable";
            return false;
        }
        const int64_t now_pts = (std::max)(timing.pts_100ns, media_pts_now(timeline_start));
        const auto registered = coordinator.register_submission(timing, now_pts);
        if (registered != sr::AdaptiveSampleCoordinatorStatus::Accepted) {
            metrics.error = "Coordinator rejected adaptive submission registration (status=" +
                std::to_string(static_cast<unsigned>(registered)) + ")";
            return false;
        }
        refresh_audio_gate();

        const uint64_t offered_before = encoder.diagnostics_snapshot().input_samples_offered;
        auto lease = std::make_shared<sr::TextureSurfaceLease>(
            std::make_shared<sr::TextureSurfaceSlot>());
        ComPtr<IMFSample> sync_output;
        if (!encoder.encode_frame_vfr_probe(source->texture.Get(), timing.pts_100ns,
                kMftDurationHintTicks, sync_output, std::move(lease))) {
            metrics.error = "Hardware encoder rejected adaptive sample submission";
            return false;
        }
        const uint64_t offered_after = encoder.diagnostics_snapshot().input_samples_offered;
        if (offered_after != offered_before + 1) {
            metrics.error = "Encoder input sequence changed unexpectedly; identity mapping is unsafe";
            return false;
        }
        encoder_frame_id_expected = offered_after;
        if (encoder_frame_id_expected != timing.submission_id) {
            metrics.error = "Encoder frame IDs diverged from adaptive submission IDs in probe";
            return false;
        }
        encoder_id_to_timing.emplace(encoder_frame_id_expected, timing);
        if (sync_output) {
            sr::VideoEncoder::AsyncEncodedOutput encoded{};
            encoded.sample = std::move(sync_output);
            encoded.frame_id = encoder_frame_id_expected;
            encoded.pts = timing.pts_100ns;
            if (!route_output(std::move(encoded), now_pts)) return false;
        }
        return pump_encoder(now_pts);
    };

    auto handle_update = [&](const sr::AdaptiveFrameUpdate& update, int64_t event_pts) -> bool {
        if (update.finalized) {
            if (!coordinator.has_output(update.finalized->submission_id)) {
                ++metrics.duration_before_output;
            }
            const auto status = coordinator.finalize_duration(
                update.finalized->submission_id, update.finalized->epoch,
                update.finalized->duration_100ns.value_or(0), event_pts);
            if (status != sr::AdaptiveSampleCoordinatorStatus::Accepted &&
                status != sr::AdaptiveSampleCoordinatorStatus::Ready) {
                metrics.error = "Coordinator rejected finalized duration (status=" +
                    std::to_string(static_cast<unsigned>(status)) + ")";
                return false;
            }
            if (!write_ready_samples()) return false;
        }
        if (update.scheduled) {
            if (update.scheduled->kind == sr::AdaptiveFrameKind::ContentChange) {
                ++metrics.content_changes;
            }
            if (!submit_scheduled(*update.scheduled)) return false;
            if (update.scheduled->kind == sr::AdaptiveFrameKind::ContentChange) {
                const uint64_t active_capture_id = update.scheduled->source_capture_id;
                sources.erase(std::remove_if(sources.begin(), sources.end(),
                    [active_capture_id](const SourceTexture& source) {
                        return source.capture_id != active_capture_id;
                    }), sources.end());
            }
        }
        coordinator.observe_time(event_pts);
        return !coordinator.has_expired(event_pts);
    };

    auto opening = pacer.observe_capture(1, 0, false);
    ok = opening.scheduled.has_value() && handle_update(opening, 0);
    refresh_audio_gate();

    size_t next_change = 0;
    while (ok) {
        const auto heartbeat = pacer.next_deadline_pts();
        const int64_t change_pts = next_change < std::size(kCaptureChangeTicks)
            ? kCaptureChangeTicks[next_change] : kTotalTicks + 1;
        const int64_t heartbeat_pts = heartbeat.value_or(kTotalTicks + 1);
        const int64_t next_event = (std::min)(change_pts, heartbeat_pts);
        if (next_event > kTotalTicks) break;
        std::this_thread::sleep_until(timeline_start + std::chrono::nanoseconds(next_event * 100));
        const int64_t actual_pts = (std::min)(kTotalTicks, (std::max)(next_event,
            media_pts_now(timeline_start)));
        ok = pump_encoder(actual_pts);
        if (!ok) break;

        if (change_pts <= heartbeat_pts) {
            SourceTexture source{kCaptureChangeIds[next_change], {}};
            if (FAILED(create_nv12_texture(hardware.d3d_device.Get(),
                    hardware.d3d_context.Get(), kCaptureChangeLuma[next_change], source.texture))) {
                metrics.error = "Could not create the synthetic changed frame";
                ok = false;
                break;
            }
            sources.push_back(std::move(source));
            metrics.source_texture_peak_count = (std::max)(metrics.source_texture_peak_count,
                static_cast<uint64_t>(sources.size()));
            const auto update = pacer.observe_capture(kCaptureChangeIds[next_change],
                                                       actual_pts, true);
            ++captured_change_count;
            ++next_change;
            ok = handle_update(update, actual_pts);
        } else {
            const auto update = pacer.advance(actual_pts);
            ok = handle_update(update, actual_pts);
        }
    }

    std::this_thread::sleep_until(timeline_start + std::chrono::nanoseconds(kTotalTicks * 100));
    int64_t stop_pts = kTotalTicks;
    ok = ok && pump_encoder(stop_pts);
    if (ok) {
        const auto stopped = pacer.stop(stop_pts);
        ok = handle_update(stopped, stop_pts);
    }

    std::vector<sr::VideoEncoder::AsyncEncodedOutput> drained;
    const bool encoder_drained = encoder.flush(drained);
    for (auto& encoded : drained) {
        if (ok && !route_output(std::move(encoded), kTotalTicks)) ok = false;
    }
    const bool hardware_encoder_mode = encoder.mode() == sr::EncoderMode::HardwareMFT;
    encoder.shutdown();
    if (!encoder_id_to_timing.empty() || coordinator.pending_samples() != 0) {
        ok = false;
        if (metrics.error.empty()) metrics.error = "Encoder drain left unresolved adaptive samples";
    }

    audio_admit_through.store(kTotalTicks, std::memory_order_release);
    audio_gate_cv.notify_all();
    audio_producer.join();
    const bool audio_ok = !audio_failed.load(std::memory_order_acquire);
    const bool finalized = muxer.finalize();
    const auto writer = muxer.snapshot();
    const uint64_t output_bytes = std::filesystem::exists(output_path, fs_error)
        ? std::filesystem::file_size(output_path, fs_error) : 0;

    const uint64_t expected_video_samples =
        static_cast<uint64_t>(std::count_if(metrics.samples.begin(), metrics.samples.end(),
            [](const SampleSummary& sample) { return sample.duration_100ns > 0; }));
    const bool timeline_contiguous = !metrics.samples.empty() &&
        metrics.samples.front().pts_100ns == 0 &&
        std::adjacent_find(metrics.samples.begin(), metrics.samples.end(),
            [](const SampleSummary& lhs, const SampleSummary& rhs) {
                return lhs.pts_100ns + lhs.duration_100ns != rhs.pts_100ns;
            }) == metrics.samples.end() &&
        metrics.samples.back().pts_100ns + metrics.samples.back().duration_100ns == kTotalTicks;

    const std::wstring report_path = output_path + L".live.json";
    std::ofstream report(report_path, std::ios::binary | std::ios::trunc);
    report << "{\n"
           << "  \"build_commit\": \"" << narrow(SR_BUILD_COMMIT) << "\",\n"
           << "  \"build_tree_state\": \"" << narrow(SR_BUILD_TREE_STATE) << "\",\n"
           << "  \"configuration\": \"" << narrow(SR_BUILD_CONFIGURATION) << "\",\n"
           << "  \"profile\": \"1280x720@60,5000000\",\n"
           << "  \"mode\": \"experimental-compressed-output-retention\",\n"
           << "  \"heartbeat_ms\": " << heartbeat_ms << ",\n"
           << "  \"timeline_duration_ms\": 4000,\n"
           << "  \"encoder_name\": \"" << narrow(mft_name) << "\",\n"
           << "  \"encoder_clsid\": \"" << narrow(mft_clsid) << "\",\n"
           << "  \"d3d_adapter\": \"" << narrow(hardware.adapter_name) << "\",\n"
           << "  \"hardware_encoder_mode\": "
           << (hardware_encoder_mode ? "true" : "false") << ",\n"
           << "  \"capture_changes\": " << captured_change_count << ",\n"
           << "  \"scheduled_content_changes\": " << metrics.content_changes << ",\n"
           << "  \"scheduled_heartbeats\": " << metrics.heartbeat_samples << ",\n"
           << "  \"scheduled_video_samples\": " << metrics.samples.size() << ",\n"
           << "  \"application_source_texture_peak_count\": "
           << metrics.source_texture_peak_count << ",\n"
           << "  \"video_samples_submitted_to_writer\": " << video_submitted << ",\n"
           << "  \"pcm_samples_submitted_to_sink_writer\": " << pcm_submitted.load() << ",\n"
           << "  \"pcm_samples_written_by_sink_writer\": " << writer.audio_samples_written << ",\n"
           << "  \"encoded_aac_packet_count\": null,\n"
           << "  \"output_before_duration_events\": " << metrics.output_before_duration << ",\n"
           << "  \"duration_before_output_events\": " << metrics.duration_before_output << ",\n"
           << "  \"output_identity_errors\": " << metrics.output_identity_errors << ",\n"
           << "  \"maximum_video_sample_duration_ms\": "
           << (max_video_duration_ticks / kTicksPerMillisecond) << ",\n"
           << "  \"maximum_audio_lead_ms\": "
           << ticks_to_ms(static_cast<int64_t>(audio_max_lead.load())) << ",\n"
           << "  \"coordinator_pending_high_watermark\": "
           << coordinator.pending_high_watermark() << ",\n"
           << "  \"coordinator_retained_encoded_bytes_high_watermark\": "
           << coordinator.retained_bytes_high_watermark() << ",\n"
           << "  \"coordinator_unresolved_age_high_watermark_ms\": "
           << ticks_to_ms(coordinator.unresolved_age_high_watermark_100ns()) << ",\n"
           << "  \"writer_queue_peak_packets\": " << writer.queue.packet_high_watermark << ",\n"
           << "  \"writer_queue_peak_bytes\": " << writer.queue.queued_bytes_high_watermark << ",\n"
           << "  \"writer_max_write_us\": " << writer.write_max_us << ",\n"
           << "  \"writer_losses\": " << writer.write_failures << ",\n"
           << "  \"encoder_drained\": " << (encoder_drained ? "true" : "false") << ",\n"
           << "  \"writer_finalized\": " << (finalized ? "true" : "false") << ",\n"
           << "  \"writer_video_written\": " << writer.video_samples_written << ",\n"
           << "  \"writer_audio_written\": " << writer.audio_samples_written << ",\n"
           << "  \"audio_producer_ok\": " << (audio_ok ? "true" : "false") << ",\n"
           << "  \"timeline_contiguous\": " << (timeline_contiguous ? "true" : "false") << ",\n"
           << "  \"output_bytes\": " << (fs_error ? 0 : output_bytes) << ",\n"
           << "  \"failure\": \"" << metrics.error << "\",\n"
           << "  \"samples\": [";
    for (size_t i = 0; i < metrics.samples.size(); ++i) {
        const auto& sample = metrics.samples[i];
        if (i) report << ',';
        report << "{\"submission_id\":" << sample.submission_id
               << ",\"source_capture_id\":" << sample.source_capture_id
               << ",\"kind\":" << static_cast<unsigned>(sample.kind)
               << ",\"pts_ms\":" << ticks_to_ms(sample.pts_100ns)
               << ",\"duration_ms\":" << ticks_to_ms(sample.duration_100ns) << '}';
    }
    report << "]\n}\n";

    const bool passed = report && ok && audio_ok && encoder_drained && finalized &&
        !writer.failed && writer.write_failures == 0 && timeline_contiguous &&
        metrics.output_identity_errors == 0 && !coordinator.has_expired(kTotalTicks) &&
        writer.video_samples_written == expected_video_samples &&
        writer.audio_samples_written == static_cast<uint64_t>(kTotalTicks / kAudioBlockTicks) &&
        metrics.samples.size() >= (heartbeat_ms == 500 ? 8u : 5u);
    if (!passed) {
        std::cerr << "Adaptive coordinator probe failed. " << metrics.error
                  << " See local JSON report.\n";
        return 9;
    }
    std::wcout << L"Adaptive coordinator probe passed: heartbeat_ms=" << heartbeat_ms
               << L" video_samples=" << metrics.samples.size()
               << L" PCM_samples=" << writer.audio_samples_written
               << L" output=" << output_path << L"\n";
    return 0;
}
