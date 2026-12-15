#include <gtest/gtest.h>

#include <mfapi.h>
#include <objbase.h>

#include <cmath>
#include <vector>

#include "streaming/mf_aac_encoder.h"

namespace {

int64_t expected_boundary(uint64_t packet_index) {
    return static_cast<int64_t>(packet_index * 1024ULL * 10'000'000ULL / 48'000ULL);
}

class MfAacEncoderTest : public ::testing::Test {
protected:
    void SetUp() override {
        com_hr_ = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ASSERT_TRUE(SUCCEEDED(com_hr_));
        ASSERT_TRUE(SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET)));
    }
    void TearDown() override {
        MFShutdown();
        if (SUCCEEDED(com_hr_)) CoUninitialize();
    }
    HRESULT com_hr_ = E_PENDING;
};

TEST_F(MfAacEncoderTest, RejectsUnsupportedConfiguration) {
    sr::MfAacEncoder encoder;
    std::string error;
    EXPECT_FALSE(encoder.initialize(48000, 2, 144000, &error));
    EXPECT_FALSE(error.empty());
}

TEST_F(MfAacEncoderTest, EmitsRawAacFramesWithCodecConfigurationAndTimeline) {
    sr::MfAacEncoder encoder;
    std::string error;
    ASSERT_TRUE(encoder.initialize(48000, 2, 192000, &error)) << error;

    constexpr size_t frames = 48'000;
    std::vector<float> pcm(frames * 2);
    for (size_t frame = 0; frame < frames; ++frame) {
        const float value = static_cast<float>(0.25 * std::sin(
            2.0 * 3.141592653589793 * 440.0 * static_cast<double>(frame) / 48000.0));
        pcm[frame * 2] = value;
        pcm[frame * 2 + 1] = value;
    }

    std::vector<sr::EncodedPacket> packets;
    constexpr int64_t input_origin_100ns = 15'000'000LL;
    ASSERT_TRUE(encoder.encode(pcm, input_origin_100ns, packets, &error)) << error;
    ASSERT_TRUE(encoder.finalize(packets, &error)) << error;
    ASSERT_TRUE(encoder.format().is_valid());
    EXPECT_EQ(encoder.format().framing, sr::EncodedFraming::AacRaw);
    EXPECT_EQ(encoder.format().codec_data->size(), 2u);
    ASSERT_GE(packets.size(), 40u);

    int64_t previous_pts = -1;
    int64_t last_end = 0;
    ASSERT_FALSE(packets.empty());
    EXPECT_GE(packets.front().pts_100ns, input_origin_100ns);
    const int64_t first_packet_pts = packets.front().pts_100ns;
    for (size_t index = 0; index < packets.size(); ++index) {
        const auto& packet = packets[index];
        ASSERT_TRUE(encoder.format().accepts(packet));
        EXPECT_GT(packet.pts_100ns, previous_pts);
        EXPECT_EQ(packet.dts_100ns, packet.pts_100ns);
        EXPECT_GT(packet.duration_100ns, 0);
        EXPECT_GT(packet.payload->size(), 0u);
        const int64_t expected_pts = first_packet_pts + expected_boundary(index);
        const int64_t expected_duration = expected_boundary(index + 1) -
                                          expected_boundary(index);
        EXPECT_LE(std::llabs(packet.pts_100ns - expected_pts), 1);
        EXPECT_LE(std::llabs(packet.duration_100ns - expected_duration), 1);
        previous_pts = packet.pts_100ns;
        last_end = packet.pts_100ns + packet.duration_100ns;
    }
    EXPECT_GE(last_end, input_origin_100ns + 9'500'000LL);
    EXPECT_LE(last_end, input_origin_100ns + 11'000'000LL);
}

} // namespace
