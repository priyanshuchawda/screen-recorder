#include "sync/adaptive_probe_config.h"

#include <gtest/gtest.h>

#include <array>
#include <string>
#include <vector>

namespace {
bool parse(std::vector<std::wstring> arguments, sr::AdaptiveProbeConfig* result) {
    std::vector<wchar_t*> argv;
    argv.reserve(arguments.size());
    for (auto& argument : arguments) argv.push_back(argument.data());
    return sr::parse_adaptive_probe_config(static_cast<int>(argv.size()), argv.data(), result);
}
}

TEST(AdaptiveProbeConfig, AcceptsMatchedStaticLoopbackProfile) {
    sr::AdaptiveProbeConfig config;
    ASSERT_TRUE(parse({L"probe", L"--output", L"run.mp4", L"--scenario", L"static",
        L"--duration-seconds", L"60", L"--workload-fps", L"0", L"--max-fps", L"60",
        L"--bitrate-bps", L"5000000", L"--heartbeat-ms", L"500",
        L"--audio-mode", L"loopback-only", L"--continuous-pcm", L"--validate-only"}, &config));
    EXPECT_EQ(config.scenario, L"static");
    EXPECT_EQ(config.duration_seconds, 60U);
    EXPECT_EQ(config.workload_fps, 0U);
    EXPECT_EQ(config.max_fps, 60U);
    EXPECT_EQ(config.bitrate_bps, 5'000'000U);
    EXPECT_EQ(config.heartbeat_ms, 500U);
    EXPECT_TRUE(config.continuous_pcm);
    EXPECT_TRUE(config.validate_only);
}

TEST(AdaptiveProbeConfig, RejectsUnsupportedAudioModeAndBadCadence) {
    sr::AdaptiveProbeConfig config;
    EXPECT_FALSE(parse({L"probe", L"--output", L"run.mp4", L"--scenario", L"motion",
        L"--workload-fps", L"0", L"--audio-mode", L"both"}, &config));
    EXPECT_FALSE(parse({L"probe", L"--output", L"run.mp4", L"--scenario", L"static",
        L"--workload-fps", L"30"}, &config));
    EXPECT_FALSE(parse({L"probe", L"--output", L"run.mp4", L"--scenario", L"motion",
        L"--workload-fps", L"60", L"--heartbeat-ms", L"0"}, &config));
}
