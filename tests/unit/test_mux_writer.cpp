#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <windows.h>
#include <mfapi.h>
#include <vector>

#include "storage/mux_writer.h"
#include "storage/h264_sequence_header.h"

TEST(MuxWriterConfigTest, KeepsConventionalMp4AsTheDefaultFormat) {
    const sr::MuxConfig config;
    EXPECT_EQ(config.container_format,
              sr::MuxConfig::ContainerFormat::ConventionalMp4);
}

TEST(H264SequenceHeaderTest, ExtractsSpsAndPpsFromAnnexBAccessUnit) {
    // Mix four-byte and three-byte Annex-B start codes and include a non-header
    // IDR NAL to ensure only codec initialization data is copied.
    const std::vector<BYTE> access_unit = {
        0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1f,
        0, 0, 1, 0x68, 0xce, 0x06, 0xe2,
        0, 0, 0, 1, 0x65, 0x88, 0x84
    };
    const std::vector<BYTE> expected = {
        0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1f,
        0, 0, 1, 0x68, 0xce, 0x06, 0xe2
    };
    std::vector<BYTE> header;

    ASSERT_TRUE(sr::extract_h264_sequence_header_from_annex_b(
        access_unit.data(), access_unit.size(), header));
    EXPECT_EQ(header, expected);
}

TEST(H264SequenceHeaderTest, RejectsMissingSpsOrPpsAndClearsOutput) {
    const std::vector<BYTE> only_sps = {0, 0, 0, 1, 0x67, 0x42};
    const std::vector<BYTE> only_pps = {0, 0, 1, 0x68, 0xce};
    std::vector<BYTE> header = {0xff};

    EXPECT_FALSE(sr::extract_h264_sequence_header_from_annex_b(
        only_sps.data(), only_sps.size(), header));
    EXPECT_TRUE(header.empty());
    EXPECT_FALSE(sr::extract_h264_sequence_header_from_annex_b(
        only_pps.data(), only_pps.size(), header));
    EXPECT_TRUE(header.empty());
}

TEST(MuxWriterConfigTest, KeepsSinkWriterThrottlingEnabled) {
    Microsoft::WRL::ComPtr<IMFAttributes> attrs;
    ASSERT_TRUE(SUCCEEDED(MFCreateAttributes(&attrs, 4)));

    ASSERT_TRUE(SUCCEEDED(sr::configure_mux_writer_attributes(attrs.Get())));

    UINT32 hardware_transforms = FALSE;
    EXPECT_TRUE(SUCCEEDED(attrs->GetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS,
                                           &hardware_transforms)));
    EXPECT_EQ(hardware_transforms, TRUE);

    UINT32 disable_throttling = TRUE;
    const HRESULT hr = attrs->GetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING,
                                        &disable_throttling);
    if (SUCCEEDED(hr)) {
        EXPECT_EQ(disable_throttling, FALSE);
    }
}

TEST(MuxWriterStartupTest, CreatesSinkWriterOnItsDedicatedWorker) {
    ASSERT_TRUE(SUCCEEDED(MFStartup(MF_VERSION)));

    wchar_t temp_dir[MAX_PATH]{};
    ASSERT_NE(GetTempPathW(MAX_PATH, temp_dir), 0u);
    const std::wstring partial_path = std::wstring(temp_dir) +
        L"ScreenRecorder-M3-" + std::to_wstring(GetCurrentProcessId()) + L".partial.mp4";
    const std::wstring final_path = partial_path.substr(0, partial_path.size() -
        std::wstring(L".partial.mp4").size()) + L".mp4";
    DeleteFileW(partial_path.c_str());
    DeleteFileW(final_path.c_str());

    sr::MuxWriter writer;
    sr::MuxConfig config;
    config.video_width = 640;
    config.video_height = 360;
    config.video_fps_num = 30;
    config.video_fps_den = 1;
    config.video_bitrate = 1'000'000;
    config.audio_sample_rate = 48'000;
    config.audio_channels = 2;
    config.audio_bits_per_sample = 32;
    config.audio_is_float = true;

    const bool initialized = writer.initialize(partial_path, final_path, config);
    EXPECT_TRUE(initialized);
    EXPECT_TRUE(writer.initialized());
    writer.abort();

    DeleteFileW(partial_path.c_str());
    EXPECT_TRUE(SUCCEEDED(MFShutdown()));
}
