#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <vector>

#include "audio/audio_path_trace.h"

namespace {
std::vector<float> make_signal(double frequency, double amplitude,
                               uint32_t rate = 48'000, size_t frames = 480) {
    std::vector<float> stereo(frames * 2);
    for (size_t i = 0; i < frames; ++i) {
        const float value = static_cast<float>(amplitude * std::sin(
            2.0 * 3.14159265358979323846 * frequency * i / rate));
        stereo[i * 2] = value;
        stereo[i * 2 + 1] = value;
    }
    return stereo;
}
}

TEST(AudioPathTraceTest, RejectsLowFrequencyInterferenceAndContinuousFourFortyHz) {
    const auto low = make_signal(200.0, 0.10);
    const auto continuous = make_signal(440.0, 0.005);
    EXPECT_FALSE(sr::is_dominant_1khz_marker(
        sr::measure_audio_tones_10ms(low.data(), 480, 48'000, 2)));
    EXPECT_FALSE(sr::is_dominant_1khz_marker(
        sr::measure_audio_tones_10ms(continuous.data(), 480, 48'000, 2)));
}

TEST(AudioPathTraceTest, AcceptsGenuineAndQuantizedDecodedOneKilohertzTone) {
    const auto tone = make_signal(1'000.0, 0.04);
    EXPECT_TRUE(sr::is_dominant_1khz_marker(
        sr::measure_audio_tones_10ms(tone.data(), 480, 48'000, 2)));

    std::vector<int16_t> quantized(tone.size());
    for (size_t i = 0; i < tone.size(); ++i)
        quantized[i] = static_cast<int16_t>(std::lround(tone[i] * 32767.0f));
    EXPECT_TRUE(sr::is_dominant_1khz_marker(sr::measure_audio_tones_10ms(
        reinterpret_cast<const uint8_t*>(quantized.data()), quantized.size() * sizeof(int16_t),
        48'000, 2, 16, false)));
}

TEST(AudioPathTraceTest, SilenceDoesNotProduceMarkerMetrics) {
    std::vector<float> silence(480 * 2, 0.0f);
    EXPECT_FALSE(sr::is_dominant_1khz_marker(
        sr::measure_audio_tones_10ms(silence.data(), 480, 48'000, 2)));

}

TEST(AudioPathTraceTest, FindsMarkerOffsetWithinLargerCapturePacket) {
    constexpr size_t silence_frames = 2'400;
    constexpr size_t tone_frames = 4'800;
    std::vector<float> packet((silence_frames + tone_frames) * 2, 0.0f);
    for (size_t i = 0; i < tone_frames; ++i) {
        const float value = static_cast<float>(0.04 * std::sin(
            2.0 * 3.14159265358979323846 * 1'000.0 * i / 48'000.0));
        packet[(silence_frames + i) * 2] = value;
        packet[(silence_frames + i) * 2 + 1] = value;
    }

    const auto found = sr::find_audio_tone_window_10ms(
        packet.data(), silence_frames + tone_frames, 48'000, 2);
    EXPECT_EQ(found.offset_frames, silence_frames);
    EXPECT_TRUE(sr::is_dominant_1khz_marker(found.metrics));
}
