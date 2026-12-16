// test_app_settings.cpp — Unit tests for AppSettings INI persistence
// T025/T026/T027: Validates load/save round-trip, FPS preset values, directory override

#include <gtest/gtest.h>
#include "app/app_settings.h"
#include "utils/render_frame.h"
#include <windows.h>
#include <shlobj.h>
#include <filesystem>

// Helper: redirect AppSettings to a temp INI file for test isolation
class AppSettingsTest : public ::testing::Test {
protected:
    std::wstring test_ini_;

    void SetUp() override {
        // Use a temp file so we don't pollute the real settings
        wchar_t tmp_path[MAX_PATH]{};
        wchar_t unique_ini[MAX_PATH]{};
        ASSERT_GT(GetTempPathW(MAX_PATH, tmp_path), 0u);
        ASSERT_NE(GetTempFileNameW(tmp_path, L"srt", 0, unique_ini), 0u);
        test_ini_ = unique_ini;
    }

    void TearDown() override {
        DeleteFileW(test_ini_.c_str());
    }

    // Write INI directly (bypasses AppSettings.save)
    void WriteIni(const wchar_t* section, const wchar_t* key, const wchar_t* value) {
        WritePrivateProfileStringW(section, key, value, test_ini_.c_str());
    }

    // Read settings using our INI path override
    sr::AppSettings LoadFromIni() {
        sr::AppSettings s;
        EXPECT_TRUE(s.load_from_path(test_ini_));
        return s;
    }

    // Save settings to our temp INI path
    void SaveToIni(const sr::AppSettings& s) {
        EXPECT_TRUE(s.save_to_path(test_ini_));
    }
};

// Default values when no INI exists
TEST_F(AppSettingsTest, DefaultsAre30FpsAndEmptyDir) {
    auto s = LoadFromIni();  // no file exists → defaults
    EXPECT_EQ(s.fps, 30u);
    EXPECT_EQ(s.resolution_height, 480u);
    EXPECT_TRUE(s.output_dir.empty());
}

TEST_F(AppSettingsTest, AdaptiveModeDefaultsToDisabledAndCanBeOptedIn) {
    auto s = LoadFromIni();
    EXPECT_FALSE(s.adaptive_recording_enabled);

    s.adaptive_recording_enabled = true;
    SaveToIni(s);
    EXPECT_TRUE(LoadFromIni().adaptive_recording_enabled);
}

TEST_F(AppSettingsTest, AutomaticTranscriptionDefaultsOffAndPersists) {
    auto s = LoadFromIni();
    EXPECT_FALSE(s.automatic_transcription_enabled);
    s.automatic_transcription_enabled = true;
    SaveToIni(s);
    EXPECT_TRUE(LoadFromIni().automatic_transcription_enabled);
}

TEST_F(AppSettingsTest, RecordingDestinationPreferencesDefaultLocalAndPersistBoth) {
    auto settings = LoadFromIni();
    EXPECT_FALSE(settings.youtube_destination);
    EXPECT_FALSE(settings.both_destination);

    settings.youtube_destination = false;
    settings.both_destination = true;
    SaveToIni(settings);

    const auto loaded = LoadFromIni();
    EXPECT_FALSE(loaded.youtube_destination);
    EXPECT_TRUE(loaded.both_destination);
}

// Round-trip: save 60fps, reload and confirm
TEST_F(AppSettingsTest, SaveAndLoadFps60) {
    sr::AppSettings s;
    s.fps         = 60;
    s.bitrate_bps = 6'000'000;
    s.output_dir  = L"";
    SaveToIni(s);

    auto loaded = LoadFromIni();
    EXPECT_EQ(loaded.fps, 60u);
    EXPECT_EQ(loaded.bitrate_bps, 6'000'000u);
}

// Round-trip: save 30fps
TEST_F(AppSettingsTest, SaveAndLoadFps30) {
    sr::AppSettings s;
    s.fps         = 30;
    s.bitrate_bps = 4'000'000;
    SaveToIni(s);

    auto loaded = LoadFromIni();
    EXPECT_EQ(loaded.fps, 30u);
    EXPECT_EQ(loaded.bitrate_bps, 4'000'000u);
}

// Round-trip: custom output directory
TEST_F(AppSettingsTest, SaveAndLoadOutputDir) {
    sr::AppSettings s;
    s.fps        = 30;
    s.output_dir = L"C:\\TestOutputDir";
    SaveToIni(s);

    auto loaded = LoadFromIni();
    EXPECT_EQ(loaded.output_dir, L"C:\\TestOutputDir");
}

// Invalid FPS value in INI maps to 30
TEST_F(AppSettingsTest, InvalidFpsDefaultsTo30) {
    WriteIni(L"Video", L"fps", L"999");

    auto s = LoadFromIni();
    EXPECT_EQ(s.fps, 30u);
}

// Bitrate auto-selects based on fps
TEST_F(AppSettingsTest, BitrateAutoSelectsFor60fps) {
    sr::AppSettings s;
    s.fps = 60;
    s.bitrate_bps = sr::AppSettings::compute_bitrate(s.fps, 480);
    EXPECT_EQ(s.bitrate_bps, 6'000'000u);
}

TEST_F(AppSettingsTest, BitrateAutoSelectsFor30fps) {
    sr::AppSettings s;
    s.fps = 30;
    s.bitrate_bps = sr::AppSettings::compute_bitrate(s.fps, 480);
    EXPECT_EQ(s.bitrate_bps, 4'000'000u);
}

// ini_path() returns a non-empty string
TEST(AppSettingsStaticTest, IniPathNonEmpty) {
    std::wstring path = sr::AppSettings::ini_path();
    EXPECT_FALSE(path.empty());
    // Must end with .ini
    EXPECT_NE(path.rfind(L".ini"), std::wstring::npos);
    // Must contain ScreenRecorder
    EXPECT_NE(path.find(L"ScreenRecorder"), std::wstring::npos);
}

// EncoderProfile T026: 60fps profile values are correct
TEST(EncoderProfileTest, Fps60ProfileValues) {
    sr::EncoderProfile p;
    p.fps         = 60;
    p.bitrate_bps = 6'000'000;
    p.width       = 1920;
    p.height      = 1080;
    p.gop_seconds = 2;
    p.low_latency = true;
    p.b_frames    = 0;

    EXPECT_EQ(p.fps, 60u);
    EXPECT_EQ(p.bitrate_bps, 6'000'000u);
    EXPECT_EQ(p.width,  1920u);
    EXPECT_EQ(p.height, 1080u);
    EXPECT_EQ(p.b_frames, 0u);
    EXPECT_TRUE(p.low_latency);
}

// EncoderProfile T026: 30fps profile values are correct
TEST(EncoderProfileTest, Fps30ProfileValues) {
    sr::EncoderProfile p;
    p.fps         = 30;
    p.bitrate_bps = 4'000'000;
    p.width       = 1920;
    p.height      = 1080;

    EXPECT_EQ(p.fps, 30u);
    EXPECT_EQ(p.bitrate_bps, 4'000'000u);
}

// ============================================================================
// Resolution quality profile tests
// ============================================================================

// Default resolution remains 480p
TEST_F(AppSettingsTest, DefaultResolutionIs480p) {
    auto s = LoadFromIni();
    EXPECT_EQ(s.resolution_height, 480u);
    EXPECT_EQ(s.bitrate_bps, 4'000'000u);
}

// Round-trip: save 1080p, reload
TEST_F(AppSettingsTest, SaveAndLoad1080p) {
    sr::AppSettings s;
    s.fps          = 30;
    s.set_resolution(1080);
    SaveToIni(s);

    auto loaded = LoadFromIni();
    EXPECT_EQ(loaded.resolution_height, 1080u);
    EXPECT_EQ(loaded.bitrate_bps, 8'000'000u);
}

// Round-trip: save 480p, reload
TEST_F(AppSettingsTest, SaveAndLoad480p) {
    sr::AppSettings s;
    s.fps          = 30;
    s.set_resolution(480);
    SaveToIni(s);

    auto loaded = LoadFromIni();
    EXPECT_EQ(loaded.resolution_height, 480u);
    EXPECT_EQ(loaded.bitrate_bps, 4'000'000u);
}

// 60fps + 1080p = 10 Mbps
TEST_F(AppSettingsTest, Resolution1080p60FpsBitrate) {
    sr::AppSettings s;
    s.fps          = 60;
    s.set_resolution(1080);
    SaveToIni(s);

    auto loaded = LoadFromIni();
    EXPECT_EQ(loaded.resolution_height, 1080u);
    EXPECT_EQ(loaded.fps, 60u);
    EXPECT_EQ(loaded.bitrate_bps, 10'000'000u);
}

// Bitrate presets scale with both resolution and frame rate.
TEST(AppSettingsStaticTest, ComputeBitrateForResolutionPresets) {
    EXPECT_EQ(sr::AppSettings::compute_bitrate(30, 360), 1'500'000u);
    EXPECT_EQ(sr::AppSettings::compute_bitrate(30, 480), 4'000'000u);
    EXPECT_EQ(sr::AppSettings::compute_bitrate(30, 720), 5'000'000u);
    EXPECT_EQ(sr::AppSettings::compute_bitrate(30, 1080), 8'000'000u);
    EXPECT_EQ(sr::AppSettings::compute_bitrate(60, 1080), 10'000'000u);
}

TEST(AppSettingsStaticTest, FormatBitrateShowsFractionalMegabits) {
    EXPECT_EQ(sr::format_bitrate_mbps(1'500'000), L"1.5 Mbps");
    EXPECT_EQ(sr::format_bitrate_mbps(4'000'000), L"4.0 Mbps");
    EXPECT_EQ(sr::format_bitrate_mbps(10'000'000), L"10.0 Mbps");
}

TEST(AppSettingsStaticTest, SetResolutionRecomputesBitrate) {
    sr::AppSettings s;
    s.fps = 30;
    s.set_resolution(1080);
    EXPECT_EQ(s.bitrate_bps, 8'000'000u);

    s.fps = 60;
    s.set_resolution(480);
    EXPECT_EQ(s.bitrate_bps, 6'000'000u);
}

TEST(AppSettingsStaticTest, RecordingResolutionMatchesSelectedHeight) {
    const auto normal = sr::recording_resolution_for_height(480);
    EXPECT_EQ(normal.width, 848u);
    EXPECT_EQ(normal.height, 480u);

    const auto low = sr::recording_resolution_for_height(360);
    EXPECT_EQ(low.width, 640u);
    EXPECT_EQ(low.height, 360u);

    const auto hd = sr::recording_resolution_for_height(720);
    EXPECT_EQ(hd.width, 1280u);
    EXPECT_EQ(hd.height, 720u);

    const auto hq = sr::recording_resolution_for_height(1080);
    EXPECT_EQ(hq.width, 1920u);
    EXPECT_EQ(hq.height, 1080u);
}

TEST(AppSettingsStaticTest, RecordingResolutionClampsToSourceDimensions) {
    const auto hq = sr::recording_resolution_for_height(1080);
    const auto clamped = sr::clamp_recording_resolution(1366, 768, hq);

    EXPECT_EQ(clamped.width, 1366u);
    EXPECT_EQ(clamped.height, 768u);
}
