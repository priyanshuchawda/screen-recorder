#include <gtest/gtest.h>

#include <cmath>
#include <atomic>
#include <cstdint>
#include <thread>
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

TEST(AudioPathTraceBufferTest, SnapshotHandlesEmptyAndStartupOnlyRanges) {
    sr::AudioPathTraceBuffer trace;
    ASSERT_TRUE(trace.configure(128, 16));
    EXPECT_TRUE(trace.snapshot().empty());
    for (uint64_t i = 0; i < 127; ++i) trace.append({});
    EXPECT_EQ(trace.snapshot().size(), 127u);
    trace.append({});
    const auto exact_startup = trace.snapshot();
    ASSERT_EQ(exact_startup.size(), 128u);
    EXPECT_EQ(exact_startup.front().sequence, 0u);
    EXPECT_EQ(exact_startup.back().sequence, 127u);
    trace.append({});
    const auto first_rolling = trace.snapshot();
    ASSERT_EQ(first_rolling.size(), 129u);
    EXPECT_EQ(first_rolling.back().sequence, 128u);
}

TEST(AudioPathTraceBufferTest, FirstIncidentFreezesRecentHistoryAndCountsLaterRecords) {
    sr::AudioPathTraceBuffer trace;
    ASSERT_TRUE(trace.configure(2, 3));
    for (int i = 0; i < 7; ++i) trace.append({});
    ASSERT_TRUE(trace.freeze_first_incident());
    EXPECT_FALSE(trace.freeze_first_incident());
    for (int i = 0; i < 5; ++i) trace.append({});
    const auto snapshot = trace.snapshot();
    ASSERT_EQ(snapshot.size(), 5u);
    EXPECT_EQ(snapshot[0].sequence, 0u);
    EXPECT_EQ(snapshot[2].sequence, 4u);
    EXPECT_EQ(snapshot.back().sequence, 6u);
    EXPECT_EQ(trace.discarded_after_incident(), 5u);
}

TEST(AudioPathTraceBufferTest, ZeroGapStartupDiscontinuityKeepsRollingHistory) {
    EXPECT_FALSE(sr::audio_discontinuity_has_traceable_gap(0));
    EXPECT_FALSE(sr::audio_discontinuity_has_traceable_gap(-1));
    EXPECT_TRUE(sr::audio_discontinuity_has_traceable_gap(1));

    sr::AudioPathTraceBuffer trace;
    ASSERT_TRUE(trace.configure(2, 2));
    trace.append({}); // Startup evidence, including a zero-gap discontinuity.
    if (sr::audio_discontinuity_has_traceable_gap(0)) trace.freeze_first_incident();
    trace.append({});
    trace.append({});
    trace.append({});
    EXPECT_EQ(trace.total(), 4u);
    EXPECT_EQ(trace.discarded_after_incident(), 0u);
}

TEST(AudioPathTraceBufferTest, SnapshotIsSafeWhileCaptureAppends) {
    sr::AudioPathTraceBuffer trace;
    ASSERT_TRUE(trace.configure(8, 64));
    std::atomic<bool> finished{false};
    std::thread producer([&] {
        for (int i = 0; i < 10'000; ++i) trace.append({});
        finished.store(true, std::memory_order_release);
    });
    while (!finished.load(std::memory_order_acquire)) {
        const auto snapshot = trace.snapshot();
        EXPECT_LE(snapshot.size(), 72u);
    }
    producer.join();
    EXPECT_EQ(trace.total(), 10'000u);
}
