#include "streaming/mf_aac_encoder.h"

#include <codecapi.h>
#include <mferror.h>
#include <wmcodecdsp.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <sstream>

namespace sr {
namespace {

constexpr int64_t kHnsPerSecond = 10'000'000;
constexpr uint32_t kAacSamplesPerFrame = 1024;

int64_t aac_packet_boundary_100ns(uint64_t packet_index, uint32_t sample_rate) {
    const uint64_t samples = packet_index * kAacSamplesPerFrame;
    const uint64_t whole_seconds = samples / sample_rate;
    const uint64_t remainder = samples % sample_rate;
    return static_cast<int64_t>(whole_seconds * kHnsPerSecond +
        remainder * kHnsPerSecond / sample_rate);
}

std::string hr_text(HRESULT hr) {
    std::ostringstream text;
    text << "HRESULT 0x" << std::hex << static_cast<uint32_t>(hr);
    return text.str();
}

} // namespace

MfAacEncoder::~MfAacEncoder() { abort(); }

bool MfAacEncoder::set_error(HRESULT hr, const char* operation,
                             std::string* error) const {
    if (error) *error = std::string(operation) + " failed: " + hr_text(hr);
    return false;
}

bool MfAacEncoder::initialize(uint32_t sample_rate, uint16_t channels,
                              uint32_t bitrate, std::string* error) {
    abort();
    const bool supported_bitrate = bitrate == 96'000 || bitrate == 128'000 ||
                                   bitrate == 160'000 || bitrate == 192'000;
    if ((sample_rate != 44100 && sample_rate != 48000) ||
        (channels != 1 && channels != 2) || !supported_bitrate) {
        if (error) *error = "Unsupported AAC sample rate, channel count, or bitrate";
        return false;
    }

    HRESULT hr = CoCreateInstance(CLSID_AACMFTEncoder, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&transform_));
    if (FAILED(hr)) return set_error(hr, "Create Media Foundation AAC encoder", error);

    ComPtr<IMFMediaType> input;
    hr = MFCreateMediaType(&input);
    if (SUCCEEDED(hr)) hr = input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = input->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    if (SUCCEEDED(hr)) hr = input->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (SUCCEEDED(hr)) hr = input->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sample_rate);
    if (SUCCEEDED(hr)) hr = input->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels);
    const uint32_t block_align = static_cast<uint32_t>(channels) * sizeof(int16_t);
    if (SUCCEEDED(hr)) hr = input->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, block_align);
    if (SUCCEEDED(hr)) hr = input->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                                              sample_rate * block_align);
    if (SUCCEEDED(hr)) hr = input->SetUINT32(MF_MT_AVG_BITRATE,
                                              sample_rate * block_align * 8);
    if (SUCCEEDED(hr)) hr = transform_->SetInputType(0, input.Get(), 0);
    if (FAILED(hr)) return set_error(hr, "Configure AAC PCM input", error);

    ComPtr<IMFMediaType> encoded;
    hr = MFCreateMediaType(&encoded);
    if (SUCCEEDED(hr)) hr = encoded->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = encoded->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    if (SUCCEEDED(hr)) hr = encoded->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (SUCCEEDED(hr)) hr = encoded->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sample_rate);
    if (SUCCEEDED(hr)) hr = encoded->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels);
    if (SUCCEEDED(hr)) hr = encoded->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                                                bitrate / 8);
    if (SUCCEEDED(hr)) hr = encoded->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 1);
    if (SUCCEEDED(hr)) hr = encoded->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
    if (SUCCEEDED(hr)) hr = encoded->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
    if (SUCCEEDED(hr)) hr = transform_->SetOutputType(0, encoded.Get(), 0);
    if (FAILED(hr)) return set_error(hr, "Configure raw AAC-LC output", error);

    ComPtr<IMFMediaType> actual_output;
    hr = transform_->GetOutputCurrentType(0, &actual_output);
    if (FAILED(hr)) return set_error(hr, "Read AAC output format", error);
    UINT32 payload_type = 0;
    hr = actual_output->GetUINT32(MF_MT_AAC_PAYLOAD_TYPE, &payload_type);
    if (FAILED(hr) || payload_type != 0) {
        return set_error(FAILED(hr) ? hr : MF_E_INVALIDMEDIATYPE,
                         "Verify raw AAC payload type", error);
    }
    UINT32 config_size = 0;
    hr = actual_output->GetBlobSize(MF_MT_USER_DATA, &config_size);
    if (FAILED(hr) || config_size <= 12) {
        return set_error(FAILED(hr) ? hr : MF_E_INVALIDMEDIATYPE,
                         "Read AAC AudioSpecificConfig", error);
    }
    std::vector<std::byte> user_data(config_size);
    hr = actual_output->GetBlob(MF_MT_USER_DATA,
                                reinterpret_cast<UINT8*>(user_data.data()),
                                config_size, nullptr);
    if (FAILED(hr)) return set_error(hr, "Copy AAC output configuration", error);

    auto asc = std::make_shared<std::vector<std::byte>>(
        user_data.begin() + 12, user_data.end());
    if (asc->size() < 2) {
        if (error) *error = "AAC AudioSpecificConfig is shorter than two bytes";
        return false;
    }

    format_ = {};
    format_.kind = EncodedTrackKind::Audio;
    format_.codec = EncodedCodec::AacLc;
    format_.framing = EncodedFraming::AacRaw;
    format_.codec_data = std::move(asc);
    format_.sample_rate = sample_rate;
    format_.channels = channels;
    if (!format_.is_valid()) {
        if (error) *error = "Media Foundation returned an invalid AAC track format";
        return false;
    }

    sample_rate_ = sample_rate;
    channels_ = channels;
    timeline_origin_pts_100ns_ = 0;
    next_sequence_ = 0;
    timeline_seeded_ = false;
    initialized_ = true;
    return true;
}

bool MfAacEncoder::make_input_sample(std::span<const float> pcm,
                                    int64_t pts_100ns,
                                    ComPtr<IMFSample>& sample,
                                    std::string* error) {
    if (pcm.empty() || pcm.size() % channels_ != 0 || pts_100ns < 0 ||
        pcm.size() / channels_ > (std::numeric_limits<DWORD>::max)() /
                                     (channels_ * sizeof(int16_t))) {
        if (error) *error = "Invalid interleaved PCM block or timestamp";
        return false;
    }
    const size_t frames = pcm.size() / channels_;
    const size_t bytes = frames * channels_ * sizeof(int16_t);
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = MFCreateMemoryBuffer(static_cast<DWORD>(bytes), &buffer);
    if (FAILED(hr)) return set_error(hr, "Allocate AAC PCM input buffer", error);
    BYTE* data = nullptr;
    hr = buffer->Lock(&data, nullptr, nullptr);
    if (FAILED(hr) || !data) {
        if (SUCCEEDED(hr)) buffer->Unlock();
        return set_error(FAILED(hr) ? hr : E_POINTER,
                         "Lock AAC PCM input buffer", error);
    }
    auto* pcm16 = reinterpret_cast<int16_t*>(data);
    for (size_t i = 0; i < pcm.size(); ++i) {
        const float value = std::isfinite(pcm[i])
            ? std::clamp(pcm[i], -1.0f, 1.0f) : 0.0f;
        const float scaled = value < 0.0f ? value * 32768.0f : value * 32767.0f;
        pcm16[i] = static_cast<int16_t>(std::lrint(scaled));
    }
    hr = buffer->Unlock();
    if (FAILED(hr)) return set_error(hr, "Unlock AAC PCM input buffer", error);
    hr = buffer->SetCurrentLength(static_cast<DWORD>(bytes));
    if (FAILED(hr)) return set_error(hr, "Set AAC PCM input length", error);
    hr = MFCreateSample(&sample);
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
    const int64_t duration = static_cast<int64_t>(frames) * kHnsPerSecond / sample_rate_;
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(pts_100ns);
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(duration);
    if (FAILED(hr)) return set_error(hr, "Create timestamped AAC PCM sample", error);
    return true;
}

bool MfAacEncoder::encode(std::span<const float> interleaved_pcm,
                          int64_t pts_100ns,
                          std::vector<EncodedPacket>& output,
                          std::string* error) {
    if (!initialized_ || finalized_) {
        if (error) *error = "AAC encoder is not accepting input";
        return false;
    }
    ComPtr<IMFSample> sample;
    if (!make_input_sample(interleaved_pcm, pts_100ns, sample, error)) return false;
    if (!timeline_seeded_) {
        // MF AAC normally stamps output access units. If it omits the first
        // stamp, preserve the real mixed-stream origin rather than inventing 0.
        timeline_origin_pts_100ns_ = pts_100ns;
        timeline_seeded_ = true;
    }
    HRESULT hr = transform_->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        if (!drain(output, error)) return false;
        hr = transform_->ProcessInput(0, sample.Get(), 0);
    }
    if (FAILED(hr)) return set_error(hr, "Submit AAC PCM input", error);
    return drain(output, error);
}

bool MfAacEncoder::drain(std::vector<EncodedPacket>& output, std::string* error) {
    MFT_OUTPUT_STREAM_INFO info{};
    HRESULT hr = transform_->GetOutputStreamInfo(0, &info);
    if (FAILED(hr)) return set_error(hr, "Get AAC output buffer requirements", error);
    for (;;) {
        MFT_OUTPUT_DATA_BUFFER output_buffer{};
        DWORD status = 0;
        if ((info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) == 0) {
            ComPtr<IMFMediaBuffer> storage;
            const DWORD alignment = info.cbAlignment == 0
                ? MF_1_BYTE_ALIGNMENT : info.cbAlignment;
            hr = MFCreateAlignedMemoryBuffer(info.cbSize, alignment, &storage);
            if (SUCCEEDED(hr)) hr = MFCreateSample(&output_buffer.pSample);
            if (SUCCEEDED(hr)) hr = output_buffer.pSample->AddBuffer(storage.Get());
            if (FAILED(hr)) {
                if (output_buffer.pSample) output_buffer.pSample->Release();
                return set_error(hr, "Allocate AAC output sample", error);
            }
        }
        hr = transform_->ProcessOutput(0, 1, &output_buffer, &status);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (output_buffer.pSample) output_buffer.pSample->Release();
            if (output_buffer.pEvents) output_buffer.pEvents->Release();
            return true;
        }
        if (FAILED(hr) || !output_buffer.pSample) {
            if (output_buffer.pSample) output_buffer.pSample->Release();
            if (output_buffer.pEvents) output_buffer.pEvents->Release();
            return set_error(FAILED(hr) ? hr : E_UNEXPECTED,
                             "Read AAC output packet", error);
        }
        if ((status & MFT_PROCESS_OUTPUT_STATUS_NEW_STREAMS) != 0 ||
            (output_buffer.dwStatus & (MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE |
                                       MFT_OUTPUT_DATA_BUFFER_STREAM_END)) != 0) {
            output_buffer.pSample->Release();
            if (output_buffer.pEvents) output_buffer.pEvents->Release();
            if (error) *error = "AAC encoder reported an unsupported output format change";
            return false;
        }
        ComPtr<IMFSample> encoded;
        encoded.Attach(output_buffer.pSample);
        if (output_buffer.pEvents) output_buffer.pEvents->Release();
        ComPtr<IMFMediaBuffer> buffer;
        hr = encoded->ConvertToContiguousBuffer(&buffer);
        BYTE* data = nullptr;
        DWORD length = 0;
        if (SUCCEEDED(hr)) hr = buffer->Lock(&data, nullptr, &length);
        if (FAILED(hr) || !data || length == 0) {
            if (buffer && data) buffer->Unlock();
            return set_error(FAILED(hr) ? hr : E_UNEXPECTED,
                             "Access AAC output packet", error);
        }
        auto payload = std::make_shared<std::vector<std::byte>>(length);
        std::memcpy(payload->data(), data, length);
        const HRESULT unlock_hr = buffer->Unlock();
        if (FAILED(unlock_hr)) return set_error(unlock_hr, "Unlock AAC output packet", error);

        LONGLONG pts = 0;
        LONGLONG duration = 0;
        const HRESULT pts_hr = encoded->GetSampleTime(&pts);
        const HRESULT duration_hr = encoded->GetSampleDuration(&duration);
        if (FAILED(pts_hr)) {
            const int64_t offset = aac_packet_boundary_100ns(next_sequence_, sample_rate_);
            if (timeline_origin_pts_100ns_ >
                (std::numeric_limits<int64_t>::max)() - offset) {
                if (error) *error = "AAC fallback timestamp exceeds the media timeline range";
                return false;
            }
            pts = timeline_origin_pts_100ns_ + offset;
        }
        if (FAILED(duration_hr) || duration <= 0) {
            const int64_t start = aac_packet_boundary_100ns(next_sequence_, sample_rate_);
            const int64_t end = aac_packet_boundary_100ns(next_sequence_ + 1, sample_rate_);
            duration = end - start;
        }
        if (pts < 0 || duration <= 0 ||
            pts > (std::numeric_limits<int64_t>::max)() - duration) {
            if (error) *error = "AAC encoder produced invalid packet timestamps";
            return false;
        }
        EncodedPacket packet{};
        packet.kind = EncodedTrackKind::Audio;
        packet.codec = EncodedCodec::AacLc;
        packet.pts_100ns = pts;
        packet.dts_100ns = pts;
        packet.duration_100ns = duration;
        packet.sequence = next_sequence_++;
        packet.payload = std::move(payload);
        if (!format_.accepts(packet)) {
            if (error) *error = "AAC encoder produced a packet inconsistent with its format";
            return false;
        }
        output.push_back(std::move(packet));
    }
}

bool MfAacEncoder::finalize(std::vector<EncodedPacket>& output,
                            std::string* error) {
    if (!initialized_ || finalized_) return true;
    HRESULT hr = transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    if (FAILED(hr)) return set_error(hr, "Drain AAC encoder", error);
    if (!drain(output, error)) return false;
    finalized_ = true;
    transform_.Reset();
    return true;
}

void MfAacEncoder::abort() noexcept {
    transform_.Reset();
    format_ = {};
    sample_rate_ = 0;
    channels_ = 0;
    timeline_origin_pts_100ns_ = 0;
    next_sequence_ = 0;
    initialized_ = false;
    finalized_ = false;
    timeline_seeded_ = false;
}

} // namespace sr
