#include "audio/audio_mixer.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace {

using sr::AudioPacket;
using sr::AudioTimelineMixer;

struct PacketSpec {
    int64_t pts = 0;
    float value = 0.0f;
    bool microphone = true;
};

AudioPacket make_packet(int64_t pts, float value) {
    AudioPacket packet;
    packet.pts = pts;
    packet.frame_count = AudioTimelineMixer::kBlockFrames;
    packet.sample_rate = AudioTimelineMixer::kOutputRate;
    packet.channels = 2;
    packet.bits_per_sample = 32;
    packet.is_float = true;
    packet.buffer.resize(static_cast<size_t>(packet.frame_count) * 2 * sizeof(float));
    for (size_t i = 0; i < static_cast<size_t>(packet.frame_count) * 2; ++i)
        std::memcpy(packet.buffer.data() + i * sizeof(float), &value, sizeof(value));
    return packet;
}

std::vector<PacketSpec> scenario_packets(const char* name) {
    std::vector<PacketSpec> packets;
    if (std::strcmp(name, "silence") == 0) return packets;
    const bool mic = std::strcmp(name, "microphone") == 0;
    const bool loop = std::strcmp(name, "loopback") == 0;
    const bool clipped = std::strcmp(name, "clipping") == 0;
    const bool overlap = std::strcmp(name, "overlap_out_of_order") == 0;
    for (int block = 0; block < 100; ++block) {
        const int64_t pts = static_cast<int64_t>(block) * 100'000;
        const float value = clipped ? 0.96f : 0.17f + static_cast<float>(block % 7) * 0.01f;
        if (!loop) packets.push_back({pts, value, true});
        if (!mic) packets.push_back({pts, value * 0.72f, false});
        if (overlap) {
            packets.push_back({pts + 50'000, value * 0.5f, true});
            packets.push_back({pts + 50'000, value * 0.4f, false});
        }
    }
    return packets;
}

struct CapturedBlock {
    int64_t pts = 0;
    uint32_t frames = 0;
    bool has_source_audio = false;
    std::vector<float> samples;
};

struct MixerResult {
    std::vector<CapturedBlock> blocks;
    sr::AudioMixerStats stats;
};

template <typename Storage>
MixerResult run_storage_scenario(const char* scenario) {
    AudioTimelineMixer mixer;
    mixer.begin_timeline();
    auto packets = scenario_packets(scenario);
    std::reverse(packets.begin(), packets.end()); // exercise timestamp-sorted insertion
    for (const auto& spec : packets) {
        if (!mixer.push(make_packet(spec.pts, spec.value), spec.microphone).accepted)
            throw std::runtime_error("scenario packet rejected by mixer");
    }

    MixerResult result;
    constexpr int64_t watermark = 10'000'000; // 1 s, 100 blocks
    Storage block{};
    while (mixer.take_until_into(watermark, block)) {
        std::vector<float> samples;
        if constexpr (std::is_same_v<decltype(block.stereo), std::array<float, sr::kMixedAudioSamplesPerBlock>>) {
            samples.assign(block.stereo.begin(), block.stereo.end());
        } else {
            samples = block.stereo;
        }
        result.blocks.push_back({block.pts, block.frames, block.has_source_audio,
                                 std::move(samples)});
    }
    result.stats = mixer.stats();
    return result;
}

MixerResult run_baseline_scenario(const char* scenario) {
    AudioTimelineMixer mixer;
    mixer.begin_timeline();
    auto packets = scenario_packets(scenario);
    std::reverse(packets.begin(), packets.end());
    for (const auto& spec : packets) {
        if (!mixer.push(make_packet(spec.pts, spec.value), spec.microphone).accepted)
            throw std::runtime_error("scenario packet rejected by mixer");
    }

    MixerResult result;
    constexpr int64_t watermark = 10'000'000;
    while (auto block = mixer.take_until(watermark)) {
        result.blocks.push_back({block->pts, block->frames, block->has_source_audio,
                                 block->stereo});
    }
    result.stats = mixer.stats();
    return result;
}

void expect_equivalent(const MixerResult& baseline, const MixerResult& candidate) {
    ASSERT_EQ(baseline.blocks.size(), candidate.blocks.size());
    for (size_t i = 0; i < baseline.blocks.size(); ++i) {
        const auto& a = baseline.blocks[i];
        const auto& b = candidate.blocks[i];
        EXPECT_EQ(a.pts, b.pts) << "block " << i;
        EXPECT_EQ(a.frames, b.frames) << "block " << i;
        EXPECT_EQ(a.has_source_audio, b.has_source_audio) << "block " << i;
        ASSERT_EQ(a.samples.size(), b.samples.size()) << "block " << i;
        EXPECT_TRUE(std::equal(a.samples.begin(), a.samples.end(), b.samples.begin()))
            << "sample mismatch in block " << i;
    }
    EXPECT_EQ(baseline.stats.dropped_packets, candidate.stats.dropped_packets);
    EXPECT_EQ(baseline.stats.rejected_packets, candidate.stats.rejected_packets);
    EXPECT_EQ(baseline.stats.generated_silence_blocks, candidate.stats.generated_silence_blocks);
    EXPECT_EQ(baseline.stats.generated_silence_frames, candidate.stats.generated_silence_frames);
    EXPECT_EQ(baseline.stats.late_packet_frames, candidate.stats.late_packet_frames);
    EXPECT_EQ(baseline.stats.microphone_packets, candidate.stats.microphone_packets);
    EXPECT_EQ(baseline.stats.loopback_packets, candidate.stats.loopback_packets);
}

class AudioMixerStorageEquivalence : public testing::TestWithParam<const char*> {};

TEST_P(AudioMixerStorageEquivalence, CallerOwnedVectorMatchesFreshVectorBaseline) {
    expect_equivalent(run_baseline_scenario(GetParam()),
                      run_storage_scenario<sr::MixedAudioBlock>(GetParam()));
}

TEST_P(AudioMixerStorageEquivalence, InlineArrayMatchesFreshVectorBaseline) {
    expect_equivalent(run_baseline_scenario(GetParam()),
                      run_storage_scenario<sr::InlineMixedAudioBlock>(GetParam()));
}

INSTANTIATE_TEST_SUITE_P(RepresentativeInputs, AudioMixerStorageEquivalence,
    testing::Values("silence", "microphone", "loopback", "simultaneous",
                    "overlap_out_of_order", "clipping"));

TEST(AudioMixerStorage, CallerOwnedVectorRetainsItsAllocationAcrossBlocks) {
    AudioTimelineMixer mixer;
    mixer.begin_timeline();
    sr::MixedAudioBlock block;
    for (int i = 0; i < 20; ++i) {
        ASSERT_TRUE(mixer.take_until_into((i + 1) * AudioTimelineMixer::kBlock100ns, block));
        EXPECT_EQ(block.stereo.size(), sr::kMixedAudioSamplesPerBlock);
        EXPECT_GE(block.stereo.capacity(), sr::kMixedAudioSamplesPerBlock);
    }
}

} // namespace
