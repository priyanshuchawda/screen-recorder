#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <algorithm>

namespace sr {

// Tone metrics used only by opt-in audio-path diagnosis.
struct AudioToneMetrics {
    float rms = 0.0f;
    float amplitude_200_hz = 0.0f;
    float amplitude_440_hz = 0.0f;
    float amplitude_1000_hz = 0.0f;
};

struct AudioToneWindowMatch {
    uint32_t offset_frames = UINT32_MAX;
    AudioToneMetrics metrics{};
};

inline bool is_dominant_1khz_marker(const AudioToneMetrics& metrics) noexcept;

template <typename SampleAt>
inline AudioToneMetrics measure_audio_tones_impl(size_t count, uint32_t sample_rate,
                                                  SampleAt sample_at) noexcept {
    AudioToneMetrics result;
    if (!count || !sample_rate) return result;
    double sum_sq = 0.0;
    for (size_t frame = 0; frame < count; ++frame) {
        const double value = sample_at(frame);
        sum_sq += value * value;
    }
    const auto amplitude = [count, sample_rate, &sample_at](double frequency) {
        const double coefficient = 2.0 * std::cos(
            2.0 * 3.14159265358979323846 * frequency / sample_rate);
        double previous = 0.0, previous2 = 0.0;
        for (size_t frame = 0; frame < count; ++frame) {
            const double current = sample_at(frame) + coefficient * previous - previous2;
            previous2 = previous;
            previous = current;
        }
        const double power = (std::max)(0.0, previous * previous + previous2 * previous2 -
                                               coefficient * previous * previous2);
        return 2.0 * std::sqrt(power) / static_cast<double>(count);
    };
    result.rms = static_cast<float>(std::sqrt(sum_sq / count));
    result.amplitude_200_hz = static_cast<float>(amplitude(200.0));
    result.amplitude_440_hz = static_cast<float>(amplitude(440.0));
    result.amplitude_1000_hz = static_cast<float>(amplitude(1000.0));
    return result;
}

struct AudioPathPacketTrace {
    int64_t arrival_qpc_ticks = 0;
    int64_t device_qpc_100ns = 0;
    uint64_t device_position = 0;
    int64_t mapped_session_pts_100ns = -1;
    int64_t resampler_output_pts_100ns = -1;
    uint32_t flags = 0;
    uint32_t input_frames = 0;
    uint32_t output_frames = 0;
    uint32_t input_sample_rate = 0;
    uint32_t output_sample_rate = 0;
    bool timestamp_valid = false;
    bool timestamp_mapped = false;
    uint32_t input_tone_offset_frames = UINT32_MAX;
    uint32_t output_tone_offset_frames = UINT32_MAX;
    AudioToneMetrics input_tone{};
    AudioToneMetrics output_tone{};
};

struct AudioPathMixedTrace {
    int64_t block_pts_100ns = 0;
    int64_t tone_offset_frames = -1;
    AudioToneMetrics metrics{};
};

struct AudioPathRebaseTrace {
    int64_t input_pts_100ns = 0;
    int64_t media_origin_pts_100ns = -1;
    int64_t rebased_pts_100ns = -1;
    uint32_t frames = 0;
    uint32_t trimmed_frames = 0;
    uint32_t discarded_frames = 0;
    bool microphone = false;
};

// Compute 1 kHz and interference reference amplitudes in one complete 10 ms
// window of interleaved PCM. No allocation or logging occurs here.
inline AudioToneMetrics measure_audio_tones_10ms(
    const float* interleaved, size_t frames, uint32_t sample_rate,
    uint16_t channels) noexcept {
    AudioToneMetrics result;
    if (!interleaved || !sample_rate || !channels || frames < sample_rate / 100) return result;
    const size_t count = sample_rate / 100;
    return measure_audio_tones_impl(count, sample_rate, [&](size_t frame) {
        double value = 0.0;
        for (uint16_t channel = 0; channel < channels; ++channel)
            value += interleaved[frame * channels + channel];
        return value / channels;
    });
}

inline AudioToneMetrics measure_audio_tones_10ms(
    const uint8_t* bytes, size_t byte_count, uint32_t sample_rate,
    uint16_t channels, uint16_t bits_per_sample, bool is_float) noexcept {
    AudioToneMetrics result;
    if (!bytes || !sample_rate || !channels ||
        (bits_per_sample != 16 && !(bits_per_sample == 32 && is_float))) return result;
    const size_t bytes_per_frame = static_cast<size_t>(channels) * (bits_per_sample / 8);
    const size_t frames = bytes_per_frame ? byte_count / bytes_per_frame : 0;
    const size_t count = sample_rate / 100;
    if (frames < count) return result;
    return measure_audio_tones_impl(count, sample_rate, [&](size_t frame) {
        double value = 0.0;
        for (uint16_t channel = 0; channel < channels; ++channel) {
            const size_t index = frame * channels + channel;
            if (bits_per_sample == 32) {
                float sample = 0.0f;
                std::memcpy(&sample, bytes + index * sizeof(float), sizeof(float));
                value += sample;
            } else {
                int16_t sample = 0;
                std::memcpy(&sample, bytes + index * sizeof(int16_t), sizeof(int16_t));
                value += static_cast<double>(sample) / 32768.0;
            }
        }
        return value / channels;
    });
}

template <typename MetricsAt>
inline AudioToneWindowMatch find_audio_tone_window_10ms(
    size_t frames, uint32_t sample_rate, MetricsAt metrics_at) noexcept {
    AudioToneWindowMatch result;
    const size_t window_frames = sample_rate / 100;
    if (window_frames == 0 || frames < window_frames) return result;
    for (size_t offset = 0; offset + window_frames <= frames; offset += window_frames) {
        const auto metrics = metrics_at(offset, window_frames);
        if (is_dominant_1khz_marker(metrics)) {
            result.offset_frames = static_cast<uint32_t>(offset);
            result.metrics = metrics;
            return result;
        }
    }
    result.metrics = metrics_at(0, window_frames);
    return result;
}

inline AudioToneWindowMatch find_audio_tone_window_10ms(
    const float* interleaved, size_t frames, uint32_t sample_rate,
    uint16_t channels) noexcept {
    if (!interleaved || !channels) return {};
    return find_audio_tone_window_10ms(frames, sample_rate,
        [=](size_t offset, size_t count) {
            return measure_audio_tones_impl(count, sample_rate, [&](size_t frame) {
                double value = 0.0;
                for (uint16_t channel = 0; channel < channels; ++channel)
                    value += interleaved[(offset + frame) * channels + channel];
                return value / channels;
            });
        });
}

inline AudioToneWindowMatch find_audio_tone_window_10ms(
    const uint8_t* bytes, size_t byte_count, uint32_t sample_rate,
    uint16_t channels, uint16_t bits_per_sample, bool is_float) noexcept {
    if (!bytes || !channels ||
        (bits_per_sample != 16 && !(bits_per_sample == 32 && is_float))) return {};
    const size_t bytes_per_frame = static_cast<size_t>(channels) * (bits_per_sample / 8);
    if (!bytes_per_frame) return {};
    const size_t frames = byte_count / bytes_per_frame;
    return find_audio_tone_window_10ms(frames, sample_rate,
        [=](size_t offset, size_t count) {
            return measure_audio_tones_impl(count, sample_rate, [&](size_t frame) {
                double value = 0.0;
                for (uint16_t channel = 0; channel < channels; ++channel) {
                    const size_t index = (offset + frame) * channels + channel;
                    if (bits_per_sample == 32) {
                        float sample = 0.0f;
                        std::memcpy(&sample, bytes + index * sizeof(float), sizeof(float));
                        value += sample;
                    } else {
                        int16_t sample = 0;
                        std::memcpy(&sample, bytes + index * sizeof(int16_t), sizeof(int16_t));
                        value += static_cast<double>(sample) / 32768.0;
                    }
                }
                return value / channels;
            });
        });
}

inline bool is_dominant_1khz_marker(const AudioToneMetrics& metrics) noexcept {
    return metrics.amplitude_1000_hz >= 0.012f && metrics.rms > 0.0f &&
           metrics.amplitude_1000_hz >= metrics.rms * 0.55f;
}

} // namespace sr
