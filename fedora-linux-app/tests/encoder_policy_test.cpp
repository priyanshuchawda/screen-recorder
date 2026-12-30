#include "encoder_policy.h"

#include <gtest/gtest.h>

TEST(EncoderPolicy, PrefersHardwareAndKeepsSoftwareAsTheFinalFallback) {
    const auto candidates = sr::fedora::encoder_candidates({true, true, true, true});
    ASSERT_EQ(candidates.size(), 4U);
    EXPECT_EQ(candidates[0], sr::fedora::EncoderKind::VaLowPower);
    EXPECT_EQ(candidates[1], sr::fedora::EncoderKind::QuickSync);
    EXPECT_EQ(candidates[2], sr::fedora::EncoderKind::VaApi);
    EXPECT_EQ(candidates[3], sr::fedora::EncoderKind::OpenH264);
}

TEST(EncoderPolicy, UsesSoftwareWhenItIsTheOnlyAvailableEncoder) {
    const auto candidates = sr::fedora::encoder_candidates({false, false, false, true});
    ASSERT_EQ(candidates.size(), 1U);
    EXPECT_EQ(candidates.front(), sr::fedora::EncoderKind::OpenH264);
}

TEST(EncoderPolicy, RetriesOnlyBeforeTheFirstEncodedFrame) {
    EXPECT_TRUE(sr::fedora::should_retry_encoder_startup(0, 0, 2));
    EXPECT_FALSE(sr::fedora::should_retry_encoder_startup(1, 0, 2));
    EXPECT_FALSE(sr::fedora::should_retry_encoder_startup(0, 1, 2));
}

TEST(EncoderPipelineConfig, UsesCbrAndTwoSecondGopForVaLowPower) {
    EXPECT_EQ(sr::fedora::encoder_pipeline_fragment(sr::fedora::EncoderKind::VaLowPower, 6000, 30),
              "vah264lpenc rate-control=cbr bitrate=6000 key-int-max=60");
}

TEST(EncoderPipelineConfig, UsesHardwareHevcCbrAndTwoSecondGop) {
    EXPECT_EQ(sr::fedora::encoder_pipeline_fragment(
                  sr::fedora::EncoderKind::VaH265LowPower, 3200, 30),
              "vah265lpenc rate-control=cbr bitrate=3200 key-int-max=60");
    EXPECT_EQ(sr::fedora::encoder_parser_fragment(sr::fedora::EncoderKind::VaH265LowPower),
              "h265parse config-interval=-1");
    EXPECT_EQ(sr::fedora::encoder_codec_name(sr::fedora::EncoderKind::VaH265LowPower), "hevc");
}

TEST(EncoderPipelineConfig, KeepsHevcHardwareOnlyAndOptIn) {
    EXPECT_EQ(sr::fedora::hevc_encoder_candidates(true),
              (std::vector<sr::fedora::EncoderKind>{sr::fedora::EncoderKind::VaH265LowPower}));
    EXPECT_TRUE(sr::fedora::hevc_encoder_candidates(false).empty());
    EXPECT_EQ(sr::fedora::encoder_parser_fragment(sr::fedora::EncoderKind::VaLowPower),
              "h264parse config-interval=-1");
    EXPECT_EQ(sr::fedora::encoder_codec_name(sr::fedora::EncoderKind::VaLowPower), "h264");
}

TEST(EncoderPipelineConfig, UsesCbrAndTwoSecondGopForQuickSync) {
    EXPECT_EQ(sr::fedora::encoder_pipeline_fragment(sr::fedora::EncoderKind::QuickSync, 8000, 60),
              "qsvh264enc rate-control=cbr bitrate=8000 gop-size=120");
}

TEST(EncoderPipelineConfig, UsesCbrAndTwoSecondGopForVaApi) {
    EXPECT_EQ(sr::fedora::encoder_pipeline_fragment(sr::fedora::EncoderKind::VaApi, 4000, 30),
              "vah264enc rate-control=cbr bitrate=4000 key-int-max=60");
}

TEST(EncoderPipelineConfig, UsesBitrateModeAndBitPerSecondForOpenH264) {
    EXPECT_EQ(sr::fedora::encoder_pipeline_fragment(sr::fedora::EncoderKind::OpenH264, 1500, 30),
              "openh264enc rate-control=bitrate bitrate=1500000 gop-size=60 complexity=low");
}
