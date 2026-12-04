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

TEST(AudioPathTraceBufferTest, KeepsStartupAndNewestRollingWindowInSequence) {
    sr::AudioPathTraceBuffer trace;
    ASSERT_TRUE(trace.configure(2, 3));
    for (uint64_t sequence = 0; sequence < 7; ++sequence) {
        sr::AudioPathPacketTrace record;
        record.arrival_qpc_ticks = static_cast<int64_t>(100 + sequence);
        trace.append(record);
    }

    const auto snapshot = trace.snapshot();
    ASSERT_EQ(snapshot.size(), 5u);
    EXPECT_EQ(snapshot[0].sequence, 0u);
    EXPECT_EQ(snapshot[1].sequence, 1u);
    EXPECT_EQ(snapshot[2].sequence, 4u);
    EXPECT_EQ(snapshot[3].sequence, 5u);
    EXPECT_EQ(snapshot[4].sequence, 6u);
    EXPECT_EQ(trace.overwritten(), 2u);
    EXPECT_EQ(trace.storage_capacity(), 5u);
}

TEST(AudioPathTraceBufferTest, DoesNotCountEventsAsOverwrittenUntilStorageIsExceeded) {
    sr::AudioPathTraceBuffer trace;
    ASSERT_TRUE(trace.configure(2, 3));
    for (uint64_t sequence = 0; sequence < 5; ++sequence) {
        sr::AudioPathPacketTrace record;
        record.sequence = 999; // append assigns the authoritative sequence.
        trace.append(record);
    }
    const auto snapshot = trace.snapshot();
    ASSERT_EQ(snapshot.size(), 5u);
    for (size_t i = 0; i < snapshot.size(); ++i)
        EXPECT_EQ(snapshot[i].sequence, i);
    EXPECT_EQ(trace.overwritten(), 0u);
}

TEST(AudioPathTraceBufferTest, RejectsUnboundedOrZeroRollingConfiguration) {
    sr::AudioPathTraceBuffer trace;
    EXPECT_FALSE(trace.configure(2, 0));
    EXPECT_EQ(trace.storage_capacity(), 0u);
}
