#include <gtest/gtest.h>

#include <mfapi.h>
#include <objbase.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include "streaming/mf_h264_packetizer.h"

namespace {

class MfH264PacketizerTest : public ::testing::Test {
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

std::vector<std::byte> sequence_header() {
    return {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
            std::byte{0x67}, std::byte{0x4d}, std::byte{0}, std::byte{0x1f},
            std::byte{0x96}, std::byte{0}, std::byte{0}, std::byte{1},
            std::byte{0x68}, std::byte{0xee}, std::byte{0x3c}, std::byte{0x80}};
}

Microsoft::WRL::ComPtr<IMFSample> make_sample(
    const std::vector<std::byte>& bytes, int64_t pts, int64_t duration) {
    Microsoft::WRL::ComPtr<IMFSample> sample;
    Microsoft::WRL::ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(MFCreateSample(&sample)) ||
        FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(bytes.size()), &buffer))) return {};
    BYTE* target = nullptr;
    if (FAILED(buffer->Lock(&target, nullptr, nullptr)) || !target) return {};
    std::memcpy(target, bytes.data(), bytes.size());
    if (FAILED(buffer->Unlock()) ||
        FAILED(buffer->SetCurrentLength(static_cast<DWORD>(bytes.size()))) ||
        FAILED(sample->AddBuffer(buffer.Get())) ||
        FAILED(sample->SetSampleTime(pts)) ||
        FAILED(sample->SetSampleDuration(duration))) return {};
    return sample;
}

TEST_F(MfH264PacketizerTest, ConvertsAnnexBSequenceHeaderAndIdrSampleToAvcc) {
    sr::EncodedTrackFormat format;
    const auto header = sequence_header();
    std::string error;
    ASSERT_TRUE(sr::make_h264_avcc_format(header, 1280, 720, 30, 1, format, &error)) << error;
    ASSERT_TRUE(format.is_valid());
    ASSERT_EQ(format.framing, sr::EncodedFraming::H264Avcc);
    ASSERT_EQ(format.codec_data->at(0), std::byte{1});
    ASSERT_EQ(format.codec_data->at(4), std::byte{0xff});

    const std::vector<std::byte> annex_b{
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
        std::byte{0x65}, std::byte{0x88}, std::byte{0x84},
        std::byte{0}, std::byte{0}, std::byte{1},
        std::byte{0x41}, std::byte{0x9a}};
    auto sample = make_sample(annex_b, 1'250'000, 333'333);
    ASSERT_NE(sample, nullptr);
    sr::EncodedPacket packet;
    ASSERT_TRUE(sr::packetize_mf_h264_sample(sample.Get(), format,
                                             sr::MfH264SampleFraming::AnnexB,
                                             0, 333'333, 7,
                                             packet, &error)) << error;
    EXPECT_TRUE(packet.keyframe);
    EXPECT_EQ(packet.pts_100ns, 1'250'000);
    EXPECT_EQ(packet.dts_100ns, packet.pts_100ns);
    EXPECT_EQ(packet.sequence, 7u);
    ASSERT_EQ(packet.payload->size(), annex_b.size() + 1u);
    EXPECT_EQ(packet.payload->at(3), std::byte{3});
    EXPECT_EQ(packet.payload->at(4), std::byte{0x65});
    EXPECT_TRUE(format.accepts(packet));
}

TEST_F(MfH264PacketizerTest, ConvertsFourByteLengthPrefixedSample) {
    sr::EncodedTrackFormat format;
    const auto header = sequence_header();
    ASSERT_TRUE(sr::make_h264_avcc_format(header, 640, 360, 30, 1, format));
    const std::vector<std::byte> length_prefixed{
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{2},
        std::byte{0x41}, std::byte{0x9a}};
    auto sample = make_sample(length_prefixed, 0, 333'333);
    ASSERT_NE(sample, nullptr);
    sr::EncodedPacket packet;
    ASSERT_TRUE(sr::packetize_mf_h264_sample(sample.Get(), format,
                                             sr::MfH264SampleFraming::LengthPrefixed4,
                                             0, 333'333,
                                             0, packet));
    EXPECT_FALSE(packet.keyframe);
    EXPECT_EQ(packet.payload->size(), length_prefixed.size());
    EXPECT_EQ(*packet.payload, length_prefixed);
}

TEST_F(MfH264PacketizerTest, LengthPrefixContainingStartCodeBytesIsNotAutoDetected) {
    sr::EncodedTrackFormat format;
    ASSERT_TRUE(sr::make_h264_avcc_format(sequence_header(), 640, 360, 30, 1, format));
    std::vector<std::byte> bytes{std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x2c}};
    bytes.resize(4 + 300, std::byte{0x5a});
    bytes[4] = std::byte{0x41};
    auto sample = make_sample(bytes, 0, 333'333);
    ASSERT_NE(sample, nullptr);
    sr::EncodedPacket packet;
    std::string error;
    ASSERT_TRUE(sr::packetize_mf_h264_sample(sample.Get(), format,
        sr::MfH264SampleFraming::LengthPrefixed4, 0, 333'333, 0, packet, &error)) << error;
    EXPECT_EQ(packet.payload->size(), bytes.size());
    EXPECT_EQ(packet.payload->at(3), std::byte{0x2c});
    EXPECT_EQ(packet.payload->at(4), std::byte{0x41});
}

TEST_F(MfH264PacketizerTest, RejectsBytesThatContradictDeclaredFraming) {
    sr::EncodedTrackFormat format;
    ASSERT_TRUE(sr::make_h264_avcc_format(sequence_header(), 640, 360, 30, 1, format));
    const std::vector<std::byte> annex_b{std::byte{0}, std::byte{0}, std::byte{0},
        std::byte{1}, std::byte{0x65}, std::byte{0x88}};
    auto sample = make_sample(annex_b, 0, 333'333);
    ASSERT_NE(sample, nullptr);
    sr::EncodedPacket packet;
    EXPECT_FALSE(sr::packetize_mf_h264_sample(sample.Get(), format,
        sr::MfH264SampleFraming::LengthPrefixed4, 0, 333'333, 0, packet));
}

TEST_F(MfH264PacketizerTest, RejectsMissingSpsOrPps) {
    const std::array<std::byte, 6> only_sps{
        std::byte{0}, std::byte{0}, std::byte{1},
        std::byte{0x67}, std::byte{0x4d}, std::byte{0x1f}};
    sr::EncodedTrackFormat format;
    std::string error;
    EXPECT_FALSE(sr::make_h264_avcc_format(only_sps, 640, 360, 30, 1,
                                            format, &error));
    EXPECT_FALSE(error.empty());
}

} // namespace
