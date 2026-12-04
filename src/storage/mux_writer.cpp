// mux_writer.cpp — MP4 muxer using IMFSinkWriter
// T015: Writes to .partial.mp4, renames to .mp4 on successful finalize

#include "storage/mux_writer.h"
#include "storage/h264_sequence_header.h"
#include "storage/probe_fault_injection.h"
#include "utils/logging.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <codecapi.h>   // eAVEncH264VProfile_Main
#include <memory>
#include <algorithm>
#include <limits>
#include <chrono>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

namespace sr {

HRESULT configure_mux_writer_attributes(IMFAttributes* attrs) {
    if (!attrs) return E_POINTER;

    HRESULT hr = attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    if (FAILED(hr)) return hr;

    // Keep Sink Writer throttling enabled. Its default WriteSample backpressure
    // prevents real-time recordings from accumulating large internal buffers.
    return S_OK;
}

bool MuxWriter::initialize(const std::wstring& partial_path,
                            const std::wstring& final_path,
                            const MuxConfig& cfg)
{
    abort();
    partial_path_ = partial_path;
    final_path_   = final_path;
    try {
        cfg_ = cfg;
    } catch (...) {
        last_error_.store(E_OUTOFMEMORY, std::memory_order_release);
        SR_LOG_ERROR(L"Could not copy mux configuration");
        return false;
    }
    last_video_pts_.store(-1, std::memory_order_relaxed);
    last_audio_pts_.store(-1, std::memory_order_relaxed);
    bytes_written_.store(0, std::memory_order_relaxed);
    final_file_bytes_.store(0, std::memory_order_relaxed);
    video_samples_written_.store(0, std::memory_order_relaxed);
    audio_samples_written_.store(0, std::memory_order_relaxed);
    video_samples_enqueued_.store(0, std::memory_order_relaxed);
    audio_samples_enqueued_.store(0, std::memory_order_relaxed);
    video_queue_rejections_.store(0, std::memory_order_relaxed);
    audio_queue_rejections_.store(0, std::memory_order_relaxed);
    video_sink_write_failures_.store(0, std::memory_order_relaxed);
    audio_sink_write_failures_.store(0, std::memory_order_relaxed);
    write_total_us_.store(0, std::memory_order_relaxed);
    write_max_us_.store(0, std::memory_order_relaxed);
    write_latency_.reset();
    active_sample_bytes_.store(0, std::memory_order_relaxed);
    active_sample_allocated_bytes_.store(0, std::memory_order_relaxed);
    writer_drain_ms_.store(0, std::memory_order_relaxed);
    sink_finalize_ms_.store(0, std::memory_order_relaxed);
    invalid_sample_rejections_.store(0, std::memory_order_relaxed);
    last_error_.store(S_OK, std::memory_order_relaxed);
    sink_finalize_result_.store(E_PENDING, std::memory_order_relaxed);
    finalize_requested_.store(false, std::memory_order_relaxed);
    fragmented_video_accepted_.store(false, std::memory_order_relaxed);
    initialized_.store(true, std::memory_order_release);
    if (!initialize_writer_worker()) {
        initialized_.store(false, std::memory_order_release);
        SR_LOG_ERROR(L"Could not start independent media writer worker");
        return false;
    }
    if (cfg_.container_format == MuxConfig::ContainerFormat::FragmentedMp4Experimental) {
        writer_.block_stream(MediaStream::Audio);
    }
    SR_LOG_INFO(L"MuxWriter: writing to '%s'", partial_path.c_str());
    return true;
}

bool MuxWriter::write_video(IMFSample* sample) {
    const bool accepted = enqueue_sample(MediaStream::Video, sample);
    if (accepted && cfg_.container_format == MuxConfig::ContainerFormat::FragmentedMp4Experimental) {
        fragmented_video_accepted_.store(true, std::memory_order_release);
    }
    return accepted;
}

bool MuxWriter::write_audio(IMFSample* sample) {
    return enqueue_sample(MediaStream::Audio, sample);
}

bool MuxWriter::initialize_writer_worker() {
    auto com_initialized = std::make_shared<bool>(false);
    const bool started = writer_.start(
        [this](AsyncWriter::Packet& packet) { return write_sample(packet); },
        [this, com_initialized] {
            const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (FAILED(hr)) {
                last_error_.store(hr, std::memory_order_release);
                SR_LOG_ERROR(L"Media writer worker COM initialization failed: 0x%08X", hr);
                return false;
            }
            *com_initialized = true;
            if (!create_sink_writer_on_worker()) {
                worker_sink_writer_.Reset();
                CoUninitialize();
                *com_initialized = false;
                return false;
            }
            return true;
        },
        [this, com_initialized] {
            shutdown_sink_writer_on_worker();
            if (*com_initialized) CoUninitialize();
        });
    if (!started && last_error_.load(std::memory_order_acquire) == S_OK) {
        last_error_.store(HRESULT_FROM_WIN32(ERROR_NOT_ENOUGH_MEMORY),
                          std::memory_order_release);
    }
    return started;
}

bool MuxWriter::create_sink_writer_on_worker() {
    if (cfg_.container_format == MuxConfig::ContainerFormat::FragmentedMp4Experimental) {
        // The native fragmented sink requires actual H.264 codec configuration.
        // It is initialized lazily from negotiated metadata or the first sample.
        return true;
    }

    ComPtr<IMFAttributes> attrs;
    HRESULT hr = MFCreateAttributes(&attrs, 4);
    if (FAILED(hr)) {
        last_error_.store(hr, std::memory_order_release);
        SR_LOG_ERROR(L"MFCreateAttributes failed: 0x%08X", hr);
        return false;
    }
    hr = configure_mux_writer_attributes(attrs.Get());
    if (FAILED(hr)) {
        last_error_.store(hr, std::memory_order_release);
        SR_LOG_ERROR(L"MuxWriter attribute setup failed: 0x%08X", hr);
        return false;
    }
    hr = MFCreateSinkWriterFromURL(partial_path_.c_str(), nullptr, attrs.Get(),
                                   worker_sink_writer_.GetAddressOf());
    if (FAILED(hr)) {
        last_error_.store(hr, std::memory_order_release);
        SR_LOG_ERROR(L"MFCreateSinkWriterFromURL('%s') failed: 0x%08X",
                     partial_path_.c_str(), hr);
        return false;
    }

    ComPtr<IMFMediaType> video_out;
    hr = MFCreateMediaType(&video_out);
    if (SUCCEEDED(hr)) hr = video_out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = video_out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    if (SUCCEEDED(hr)) hr = video_out->SetUINT32(MF_MT_AVG_BITRATE, cfg_.video_bitrate);
    if (SUCCEEDED(hr)) hr = video_out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(video_out.Get(), MF_MT_FRAME_SIZE,
                                                cfg_.video_width, cfg_.video_height);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(video_out.Get(), MF_MT_FRAME_RATE,
                                                 cfg_.video_fps_num, cfg_.video_fps_den);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(video_out.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (SUCCEEDED(hr)) hr = video_out->SetUINT32(MF_MT_MPEG2_PROFILE,
                                                  eAVEncH264VProfile_Main);
    if (SUCCEEDED(hr)) hr = worker_sink_writer_->AddStream(video_out.Get(), &video_stream_index_);
    if (SUCCEEDED(hr)) hr = worker_sink_writer_->SetInputMediaType(
        video_stream_index_, video_out.Get(), nullptr);
    if (FAILED(hr)) {
        last_error_.store(hr, std::memory_order_release);
        SR_LOG_ERROR(L"SinkWriter video stream setup failed: 0x%08X", hr);
        return false;
    }

    ComPtr<IMFMediaType> audio_out;
    hr = MFCreateMediaType(&audio_out);
    if (SUCCEEDED(hr)) hr = audio_out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = audio_out->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND,
                                                  cfg_.audio_sample_rate);
    if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS,
                                                  cfg_.audio_channels);
    if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                                                  cfg_.audio_bitrate / 8);
    if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
    if (SUCCEEDED(hr)) hr = worker_sink_writer_->AddStream(audio_out.Get(), &audio_stream_index_);
    if (FAILED(hr)) {
        last_error_.store(hr, std::memory_order_release);
        SR_LOG_ERROR(L"SinkWriter audio output stream setup failed: 0x%08X", hr);
        return false;
    }

    ComPtr<IMFMediaType> audio_in;
    hr = MFCreateMediaType(&audio_in);
    if (SUCCEEDED(hr)) hr = audio_in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = audio_in->SetGUID(
        MF_MT_SUBTYPE, cfg_.audio_is_float ? MFAudioFormat_Float : MFAudioFormat_PCM);
    if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND,
                                                 cfg_.audio_sample_rate);
    if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS,
                                                 cfg_.audio_channels);
    if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE,
                                                 cfg_.audio_bits_per_sample);
    const uint32_t block_align = cfg_.audio_channels * (cfg_.audio_bits_per_sample / 8);
    if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, block_align);
    if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                                                 cfg_.audio_sample_rate * block_align);
    if (SUCCEEDED(hr)) hr = worker_sink_writer_->SetInputMediaType(
        audio_stream_index_, audio_in.Get(), nullptr);
    if (SUCCEEDED(hr)) hr = worker_sink_writer_->BeginWriting();
    if (FAILED(hr)) {
        last_error_.store(hr, std::memory_order_release);
        SR_LOG_ERROR(L"SinkWriter audio input setup/BeginWriting failed: 0x%08X", hr);
        return false;
    }
    return true;
}

HRESULT MuxWriter::initialize_fragmented_writer_on_worker(IMFSample* first_video_sample) {
    if (!first_video_sample) return E_POINTER;
    if (worker_sink_writer_) return S_OK;

    std::vector<BYTE> sequence_header;
    try {
        sequence_header = cfg_.h264_sequence_header;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    if (sequence_header.empty()) {
        const HRESULT header_hr = extract_h264_sequence_header_from_sample(
            first_video_sample, sequence_header);
        if (FAILED(header_hr)) return header_hr;
    }
    if (sequence_header.size() > (std::numeric_limits<UINT32>::max)()) {
        return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
    }

    ComPtr<IMFMediaType> video_out;
    HRESULT hr = MFCreateMediaType(&video_out);
    if (SUCCEEDED(hr)) hr = video_out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = video_out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    if (SUCCEEDED(hr)) hr = video_out->SetUINT32(MF_MT_AVG_BITRATE, cfg_.video_bitrate);
    if (SUCCEEDED(hr)) hr = video_out->SetUINT32(MF_MT_INTERLACE_MODE,
                                                  MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(video_out.Get(), MF_MT_FRAME_SIZE,
                                                cfg_.video_width, cfg_.video_height);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(video_out.Get(), MF_MT_FRAME_RATE,
                                                 cfg_.video_fps_num, cfg_.video_fps_den);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(video_out.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (SUCCEEDED(hr) && cfg_.h264_profile_available) {
        hr = video_out->SetUINT32(MF_MT_MPEG2_PROFILE, cfg_.h264_profile);
    }
    if (SUCCEEDED(hr) && cfg_.h264_level_available) {
        hr = video_out->SetUINT32(MF_MT_MPEG2_LEVEL, cfg_.h264_level);
    }
    if (SUCCEEDED(hr)) hr = video_out->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER,
        sequence_header.data(), static_cast<UINT32>(sequence_header.size()));

    ComPtr<IMFMediaType> audio_out;
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(&audio_out);
    if (SUCCEEDED(hr)) hr = audio_out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = audio_out->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND,
                                                  cfg_.audio_sample_rate);
    if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS,
                                                  cfg_.audio_channels);
    if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                                                  cfg_.audio_bitrate / 8);
    if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (SUCCEEDED(hr)) hr = audio_out->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);

    if (SUCCEEDED(hr)) hr = MFCreateFile(MF_ACCESSMODE_READWRITE,
        MF_OPENMODE_FAIL_IF_EXIST, MF_FILEFLAGS_NONE, partial_path_.c_str(),
        &worker_byte_stream_);
    if (SUCCEEDED(hr)) hr = MFCreateFMPEG4MediaSink(worker_byte_stream_.Get(),
        video_out.Get(), audio_out.Get(), &worker_media_sink_);
    if (SUCCEEDED(hr)) {
        DWORD stream_count = 0;
        hr = worker_media_sink_->GetStreamSinkCount(&stream_count);
        if (SUCCEEDED(hr) && stream_count < 2) hr = MF_E_INVALIDSTREAMNUMBER;
    }
    if (SUCCEEDED(hr)) hr = MFCreateSinkWriterFromMediaSink(
        worker_media_sink_.Get(), nullptr, &worker_sink_writer_);
    // The native sink exposes the configured H.264 and AAC streams. Sink Writer
    // passes H.264 through and encodes the existing float32/PCM audio input.
    if (SUCCEEDED(hr)) hr = worker_sink_writer_->SetInputMediaType(
        0, video_out.Get(), nullptr);

    ComPtr<IMFMediaType> audio_in;
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(&audio_in);
    if (SUCCEEDED(hr)) hr = audio_in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = audio_in->SetGUID(MF_MT_SUBTYPE,
        cfg_.audio_is_float ? MFAudioFormat_Float : MFAudioFormat_PCM);
    if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND,
                                                 cfg_.audio_sample_rate);
    if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS,
                                                 cfg_.audio_channels);
    if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE,
                                                 cfg_.audio_bits_per_sample);
    const uint32_t block_align = cfg_.audio_channels * (cfg_.audio_bits_per_sample / 8);
    if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, block_align);
    if (SUCCEEDED(hr)) hr = audio_in->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
        cfg_.audio_sample_rate * block_align);
    if (SUCCEEDED(hr)) hr = worker_sink_writer_->SetInputMediaType(
        1, audio_in.Get(), nullptr);
    if (SUCCEEDED(hr)) hr = worker_sink_writer_->BeginWriting();

    if (FAILED(hr)) {
        last_error_.store(hr, std::memory_order_release);
        worker_sink_writer_.Reset();
        if (worker_media_sink_) (void)worker_media_sink_->Shutdown();
        worker_media_sink_.Reset();
        worker_byte_stream_.Reset();
        SR_LOG_ERROR(L"Fragmented MP4 writer initialization failed: 0x%08X", hr);
        return hr;
    }

    SR_LOG_INFO(L"Fragmented MP4 experimental writer initialized from H.264 sequence header (%zu bytes)",
                sequence_header.size());
    return S_OK;
}

void MuxWriter::shutdown_sink_writer_on_worker() {
    if (worker_sink_writer_ &&
        (finalize_requested_.load(std::memory_order_acquire) || writer_.failed())) {
        const ULONGLONG started_ms = GetTickCount64();
        const HRESULT hr = worker_sink_writer_->Finalize();
        sink_finalize_ms_.store(GetTickCount64() - started_ms, std::memory_order_relaxed);
        sink_finalize_result_.store(hr, std::memory_order_release);
        if (FAILED(hr)) {
            last_error_.store(hr, std::memory_order_release);
            SR_LOG_ERROR(L"SinkWriter::Finalize failed: 0x%08X", hr);
        }
    }
    worker_sink_writer_.Reset();
    if (worker_media_sink_) {
        const HRESULT shutdown_hr = worker_media_sink_->Shutdown();
        if (FAILED(shutdown_hr) && shutdown_hr != MF_E_SHUTDOWN) {
            SR_LOG_WARN(L"Fragmented media sink Shutdown failed: 0x%08X", shutdown_hr);
            if (SUCCEEDED(last_error_.load(std::memory_order_acquire))) {
                last_error_.store(shutdown_hr, std::memory_order_release);
            }
        }
    }
    worker_media_sink_.Reset();
    worker_byte_stream_.Reset();
}

bool MuxWriter::enqueue_sample(MediaStream stream, IMFSample* sample) {
    if (!initialized_.load(std::memory_order_acquire) || !healthy() || !sample) {
        invalid_sample_rejections_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    LONGLONG pts = -1;
    DWORD bytes = 0;
    HRESULT hr = sample->GetSampleTime(&pts);
    if (FAILED(hr) || FAILED(hr = sample->GetTotalLength(&bytes)) || bytes == 0) {
        invalid_sample_rejections_.fetch_add(1, std::memory_order_relaxed);
        last_error_.store(FAILED(hr) ? hr : E_INVALIDARG, std::memory_order_release);
        SR_LOG_ERROR(L"Rejecting invalid media sample before queueing: 0x%08X", last_error_.load());
        return false;
    }

    DWORD buffer_count = 0;
    hr = sample->GetBufferCount(&buffer_count);
    if (FAILED(hr) || buffer_count == 0) {
        invalid_sample_rejections_.fetch_add(1, std::memory_order_relaxed);
        last_error_.store(FAILED(hr) ? hr : E_INVALIDARG, std::memory_order_release);
        SR_LOG_ERROR(L"Could not inspect media sample buffers for allocation accounting: 0x%08X",
                     last_error_.load(std::memory_order_acquire));
        return false;
    }
    uint64_t allocated_bytes = 0;
    for (DWORD index = 0; index < buffer_count; ++index) {
        ComPtr<IMFMediaBuffer> buffer;
        DWORD capacity = 0;
        hr = sample->GetBufferByIndex(index, &buffer);
        if (SUCCEEDED(hr)) hr = buffer->GetMaxLength(&capacity);
        if (FAILED(hr) || capacity > (std::numeric_limits<uint64_t>::max)() - allocated_bytes) {
            invalid_sample_rejections_.fetch_add(1, std::memory_order_relaxed);
            last_error_.store(FAILED(hr) ? hr : E_INVALIDARG, std::memory_order_release);
            SR_LOG_ERROR(L"Could not measure allocated media sample capacity: 0x%08X",
                         last_error_.load(std::memory_order_acquire));
            return false;
        }
        allocated_bytes += capacity;
    }

    LONGLONG duration = 0;
    hr = sample->GetSampleDuration(&duration);
    if (FAILED(hr) || duration <= 0) {
        if (stream == MediaStream::Video && cfg_.video_fps_num != 0) {
            duration = 10'000'000LL * cfg_.video_fps_den / cfg_.video_fps_num;
        } else {
            invalid_sample_rejections_.fetch_add(1, std::memory_order_relaxed);
            last_error_.store(FAILED(hr) ? hr : E_INVALIDARG, std::memory_order_release);
            SR_LOG_ERROR(L"Rejecting media sample with unavailable duration: 0x%08X", last_error_.load());
            return false;
        }
    }
    if (pts < 0 || duration <= 0 || pts > (std::numeric_limits<int64_t>::max)() - duration) {
        invalid_sample_rejections_.fetch_add(1, std::memory_order_relaxed);
        last_error_.store(E_INVALIDARG, std::memory_order_release);
        return false;
    }

    QueuedSample queued;
    queued.sample = sample;
    AsyncWriter::Packet packet{stream, std::move(queued), bytes, pts, duration};
    packet.allocated_bytes = (std::max<uint64_t>)(allocated_bytes, bytes);
    const auto result = writer_.enqueue(std::move(packet));
    if (result == MediaQueueResult::Accepted) {
        if (stream == MediaStream::Video) {
            video_samples_enqueued_.fetch_add(1, std::memory_order_relaxed);
        } else {
            audio_samples_enqueued_.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    }

    if (result == MediaQueueResult::AllocationFailure) {
        last_error_.store(E_OUTOFMEMORY, std::memory_order_release);
    } else if (result != MediaQueueResult::Closed) {
        last_error_.store(HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW), std::memory_order_release);
    }
    if (stream == MediaStream::Video) {
        video_queue_rejections_.fetch_add(1, std::memory_order_relaxed);
    } else {
        audio_queue_rejections_.fetch_add(1, std::memory_order_relaxed);
    }
    SR_LOG_ERROR(L"Media writer queue rejected %s packet (bytes=%u pts_100ns=%lld reason=%u)",
        stream == MediaStream::Video ? L"video" : L"audio", bytes, pts,
        static_cast<unsigned>(result));
    return false;
}

bool MuxWriter::write_sample(AsyncWriter::Packet& packet) {
    if (cfg_.container_format == MuxConfig::ContainerFormat::FragmentedMp4Experimental &&
        !worker_sink_writer_) {
        if (packet.stream != MediaStream::Video) {
            last_error_.store(MF_E_INVALIDREQUEST, std::memory_order_release);
            return false;
        }
        const HRESULT init_hr = initialize_fragmented_writer_on_worker(
            packet.payload.sample.Get());
        if (FAILED(init_hr)) {
            last_error_.store(init_hr, std::memory_order_release);
            return false;
        }
    }

    const ULONGLONG active_started_ms = GetTickCount64();
    const auto started = std::chrono::steady_clock::now();
    const LONGLONG pts = packet.pts_100ns;
    active_write_started_ms_.store(active_started_ms, std::memory_order_release);
    active_sample_bytes_.store(packet.bytes, std::memory_order_release);
    active_sample_allocated_bytes_.store(packet.allocated_bytes, std::memory_order_release);
#ifdef SR_LOCAL_RECORDING_PROBE
    if (packet.stream == MediaStream::Audio &&
        try_trigger_probe_audio_stall(++audio_write_count_)) {
        const uint32_t delay_ms = probe_audio_stall_duration_ms();
        SR_LOG_WARN(L"[ProbeFault] Injecting requested audio writer stall: %u ms", delay_ms);
        Sleep(delay_ms);
    }
#endif
    const DWORD stream_index = packet.stream == MediaStream::Video
        ? video_stream_index_ : audio_stream_index_;
    const HRESULT hr = worker_sink_writer_->WriteSample(stream_index, packet.payload.sample.Get());
    active_write_started_ms_.store(0, std::memory_order_release);
    active_sample_bytes_.store(0, std::memory_order_release);
    active_sample_allocated_bytes_.store(0, std::memory_order_release);
    const uint64_t elapsed_us = static_cast<uint64_t>(std::chrono::duration_cast<
        std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
    const uint64_t elapsed_ms = elapsed_us / 1000;
    write_total_us_.fetch_add(elapsed_us, std::memory_order_relaxed);
    write_latency_.record(elapsed_us);
    uint64_t previous = write_max_us_.load(std::memory_order_relaxed);
    while (elapsed_us > previous && !write_max_us_.compare_exchange_weak(
               previous, elapsed_us, std::memory_order_relaxed)) {}

    if (elapsed_ms >= 250) {
        MF_SINK_WRITER_STATISTICS sink_stats{};
        sink_stats.cb = sizeof(sink_stats);
        const HRESULT stats_hr = worker_sink_writer_->GetStatistics(stream_index, &sink_stats);
        const int64_t other_stream_pts = packet.stream == MediaStream::Video
            ? last_audio_pts() : last_video_pts();
        const int64_t stream_skew_100ns = other_stream_pts >= 0 ? pts - other_stream_pts : 0;
        if (SUCCEEDED(stats_hr)) {
            SR_LOG_WARN(L"Slow %s WriteSample: elapsed_ms=%llu pts_100ns=%lld last_video_pts_100ns=%lld last_audio_pts_100ns=%lld other_stream_skew_100ns=%lld sink_last_received_100ns=%lld sink_last_processed_100ns=%lld sink_queued_bytes=%u sink_outstanding_requests=%u hr=0x%08X",
                packet.stream == MediaStream::Video ? L"video" : L"audio", elapsed_ms, pts,
                last_video_pts(), last_audio_pts(), stream_skew_100ns,
                sink_stats.llLastTimestampReceived, sink_stats.llLastTimestampProcessed,
                sink_stats.dwByteCountQueued, sink_stats.dwNumOutstandingSinkSampleRequests, hr);
        } else {
            SR_LOG_WARN(L"Slow %s WriteSample: elapsed_ms=%llu pts_100ns=%lld last_video_pts_100ns=%lld last_audio_pts_100ns=%lld other_stream_skew_100ns=%lld statistics_hr=0x%08X write_hr=0x%08X",
                packet.stream == MediaStream::Video ? L"video" : L"audio", elapsed_ms, pts,
                last_video_pts(), last_audio_pts(), stream_skew_100ns, stats_hr, hr);
        }
    }
    if (FAILED(hr)) {
        if (packet.stream == MediaStream::Video) {
            video_sink_write_failures_.fetch_add(1, std::memory_order_relaxed);
        } else {
            audio_sink_write_failures_.fetch_add(1, std::memory_order_relaxed);
        }
        last_error_.store(hr, std::memory_order_release);
        SR_LOG_ERROR(L"WriteSample (%s) failed: 0x%08X",
            packet.stream == MediaStream::Video ? L"video" : L"audio", hr);
        return false;
    }

    if (packet.stream == MediaStream::Video) {
        last_video_pts_.store(pts, std::memory_order_relaxed);
        video_samples_written_.fetch_add(1, std::memory_order_relaxed);
        if (cfg_.container_format == MuxConfig::ContainerFormat::FragmentedMp4Experimental) {
            writer_.unblock_stream(MediaStream::Audio);
        }
    } else {
        last_audio_pts_.store(pts, std::memory_order_relaxed);
        audio_samples_written_.fetch_add(1, std::memory_order_relaxed);
    }
    bytes_written_.fetch_add(packet.bytes, std::memory_order_relaxed);
    return true;
}

MuxWriter::StatsSnapshot MuxWriter::snapshot() const {
    const auto state = writer_.snapshot();
    return {state.queue, state.samples_accepted, state.samples_written,
            video_samples_enqueued_.load(std::memory_order_relaxed),
            audio_samples_enqueued_.load(std::memory_order_relaxed),
            video_samples_written_.load(std::memory_order_relaxed),
            audio_samples_written_.load(std::memory_order_relaxed),
            video_queue_rejections_.load(std::memory_order_relaxed),
            audio_queue_rejections_.load(std::memory_order_relaxed),
            video_sink_write_failures_.load(std::memory_order_relaxed),
            audio_sink_write_failures_.load(std::memory_order_relaxed),
            state.write_failures,
            invalid_sample_rejections_.load(std::memory_order_relaxed),
            bytes_written_.load(std::memory_order_relaxed),
            final_file_bytes_.load(std::memory_order_relaxed),
            write_total_us_.load(std::memory_order_relaxed),
            write_max_us_.load(std::memory_order_relaxed),
            writer_drain_ms_.load(std::memory_order_relaxed),
            state.drain_timed_out,
            sink_finalize_ms_.load(std::memory_order_relaxed),
            write_latency_.snapshot(),
            active_sample_bytes_.load(std::memory_order_acquire),
            active_sample_allocated_bytes_.load(std::memory_order_acquire),
            active_write_started_ms_.load(std::memory_order_acquire),
            last_video_pts(), last_audio_pts(),
            last_error_.load(std::memory_order_acquire), state.failed};
}

bool MuxWriter::finalize() {
    if (!initialized_.load(std::memory_order_acquire)) return true;
    initialized_.store(false, std::memory_order_release);
    finalize_requested_.store(true, std::memory_order_release);

    if (cfg_.container_format == MuxConfig::ContainerFormat::FragmentedMp4Experimental &&
        !fragmented_video_accepted_.load(std::memory_order_acquire)) {
        last_error_.store(MF_E_INVALIDMEDIATYPE, std::memory_order_release);
        sink_finalize_result_.store(MF_E_INVALIDMEDIATYPE, std::memory_order_release);
        // No video sample means no H.264 initialization metadata. Discard only
        // the still-queued startup audio, retain any partial file, and never
        // claim a finalized recording.
        writer_.abort();
        SR_LOG_ERROR(L"Fragmented MP4 session ended before its first encoded video sample; preserving partial artifact");
        return false;
    }

    const bool packets_drained = writer_.finish(std::chrono::seconds(15),
        [this](uint64_t written, uint64_t accepted) {
            const auto state = writer_.snapshot();
            const ULONGLONG active_started = active_write_started_ms_.load(std::memory_order_acquire);
            const uint64_t active_age_ms = active_started == 0 ? 0 : GetTickCount64() - active_started;
            SR_LOG_WARN(L"Media writer drain progress: written=%llu accepted=%llu queued=%zu active_write_age_ms=%llu",
                static_cast<unsigned long long>(written),
                static_cast<unsigned long long>(accepted), state.queue.packet_count,
                static_cast<unsigned long long>(active_age_ms));
        });
    writer_drain_ms_.store(writer_.snapshot().drain_ms, std::memory_order_relaxed);
    const auto writer_state = snapshot();

    const HRESULT hr = sink_finalize_result_.load(std::memory_order_acquire);

    if (!packets_drained || FAILED(hr)) {
        const auto async_state = writer_.snapshot();
        if (!packets_drained) {
            SR_LOG_ERROR(L"Media writer did not drain all accepted samples: accepted=%llu written=%llu discarded=%llu drain_timeout=%u partial='%s'",
                writer_state.samples_enqueued, writer_state.samples_written,
                writer_state.queue.discarded_packets, async_state.drain_timed_out ? 1u : 0u,
                partial_path_.c_str());
        }
        if (FAILED(hr)) SR_LOG_ERROR(L"SinkWriter::Finalize failed: 0x%08X", hr);
        SR_LOG_WARN(L"Keeping partial file (not renaming to .mp4): %s", partial_path_.c_str());
        return false;
    }

    // Rename .partial.mp4 -> .mp4
    if (!partial_path_.empty() && !final_path_.empty()) {
        // Do not replace an existing recording if another process created
        // the destination after StorageManager chose this filename.
        if (!MoveFileW(partial_path_.c_str(), final_path_.c_str())) {
            DWORD err = GetLastError();
            SR_LOG_ERROR(L"MoveFile '%s' -> '%s' failed: %u; keeping partial recording",
                         partial_path_.c_str(), final_path_.c_str(), err);
            return false;
        }
        WIN32_FILE_ATTRIBUTE_DATA file_data{};
        if (GetFileAttributesExW(final_path_.c_str(), GetFileExInfoStandard, &file_data)) {
            final_file_bytes_.store(
                (static_cast<uint64_t>(file_data.nFileSizeHigh) << 32) | file_data.nFileSizeLow,
                std::memory_order_relaxed);
        }
        SR_LOG_INFO(L"Recording saved: %s", final_path_.c_str());
    }

    return SUCCEEDED(hr);
}

void MuxWriter::abort() {
    initialized_.store(false, std::memory_order_release);
    writer_.abort();
    active_write_started_ms_.store(0, std::memory_order_release);
    active_sample_bytes_.store(0, std::memory_order_release);
    active_sample_allocated_bytes_.store(0, std::memory_order_release);
    worker_sink_writer_.Reset();
    worker_media_sink_.Reset();
    worker_byte_stream_.Reset();
    sink_finalize_result_.store(E_PENDING, std::memory_order_relaxed);
    finalize_requested_.store(false, std::memory_order_relaxed);
    fragmented_video_accepted_.store(false, std::memory_order_relaxed);
    video_stream_index_ = 0;
    audio_stream_index_ = 1;
    bytes_written_.store(0, std::memory_order_relaxed);
    final_file_bytes_.store(0, std::memory_order_relaxed);
    audio_write_count_ = 0;
    last_video_pts_.store(-1, std::memory_order_relaxed);
    last_audio_pts_.store(-1, std::memory_order_relaxed);
    video_samples_written_.store(0, std::memory_order_relaxed);
    audio_samples_written_.store(0, std::memory_order_relaxed);
    video_samples_enqueued_.store(0, std::memory_order_relaxed);
    audio_samples_enqueued_.store(0, std::memory_order_relaxed);
    write_total_us_.store(0, std::memory_order_relaxed);
    write_max_us_.store(0, std::memory_order_relaxed);
    write_latency_.reset();
    active_sample_bytes_.store(0, std::memory_order_relaxed);
    writer_drain_ms_.store(0, std::memory_order_relaxed);
    sink_finalize_ms_.store(0, std::memory_order_relaxed);
    invalid_sample_rejections_.store(0, std::memory_order_relaxed);
    last_error_.store(S_OK, std::memory_order_relaxed);
    partial_path_.clear();
    final_path_.clear();
}

} // namespace sr
