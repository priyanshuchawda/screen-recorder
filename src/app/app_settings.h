#pragma once
// Application settings stored at %APPDATA%\ScreenRecorder\settings.ini.

#include <windows.h>
#include <shlobj.h>
#include <cstdint>
#include <filesystem>
#include <string>

#include "utils/logging.h"
#include "utils/render_frame.h"

namespace sr {

inline std::wstring format_bitrate_mbps(uint32_t bitrate_bps) {
    // Round to the nearest tenth so low-resolution presets such as 1.5 Mbps
    // remain distinguishable from a true 1 Mbps profile in the UI.
    const uint64_t tenths = (static_cast<uint64_t>(bitrate_bps) + 50'000u) / 100'000u;
    return std::to_wstring(tenths / 10u) + L"." +
           std::to_wstring(tenths % 10u) + L" Mbps";
}

struct AppSettings {
    uint32_t fps = 30;
    uint32_t resolution_height = 480;
    uint32_t bitrate_bps = 4'000'000;
    std::wstring output_dir;
    bool camera_overlay_enabled = false;
    // Experimental adaptive cadence is opt-in; fixed FPS remains the default.
    bool adaptive_recording_enabled = false;
    // Opt-in cloud destination preference. The existing manual RTMPS launcher
    // remains the active streaming credential path while API integration is
    // developed separately.
    bool youtube_destination = false;
    bool both_destination = false;
    // Optional local English ASR after the recording has been finalized.
    bool automatic_transcription_enabled = false;

    bool is_high_quality() const noexcept { return resolution_height >= 720; }

    bool load() {
        return load_from_path(ini_path());
    }

    // Explicit-path variants keep persistence behavior testable without
    // duplicating the production INI parsing and serialization in tests.
    bool load_from_path(const std::wstring& ini) {
        if (ini.empty()) return false;

        fps = static_cast<uint32_t>(GetPrivateProfileIntW(L"Video", L"fps", 30, ini.c_str()));
        if (fps != 30 && fps != 60) fps = 30;

        const uint32_t stored_height = static_cast<uint32_t>(
            GetPrivateProfileIntW(L"Video", L"resolution_height", 0, ini.c_str()));
        if (is_supported_resolution(stored_height)) {
            resolution_height = stored_height;
        } else {
            // Migrate settings from releases that stored only a High Quality flag.
            resolution_height = GetPrivateProfileIntW(
                L"Video", L"high_quality", 0, ini.c_str()) != 0 ? 1080u : 480u;
        }
        bitrate_bps = compute_bitrate(fps, resolution_height);
#if defined(SR_LOCAL_DESKTOP_PERF_TEST)
        const uint32_t local_test_bitrate = static_cast<uint32_t>(
            GetPrivateProfileIntW(L"Video", L"bitrate_bps", 0, ini.c_str()));
        if (local_test_bitrate >= 100'000 && local_test_bitrate <= 50'000'000) {
            bitrate_bps = local_test_bitrate;
        }
#endif

        wchar_t buf[MAX_PATH]{};
        GetPrivateProfileStringW(L"Storage", L"output_dir", L"", buf, MAX_PATH, ini.c_str());
        output_dir = buf;
        camera_overlay_enabled = GetPrivateProfileIntW(
            L"Camera", L"overlay_enabled", 0, ini.c_str()) != 0;
        adaptive_recording_enabled = GetPrivateProfileIntW(
            L"Video", L"adaptive_recording", 0, ini.c_str()) != 0;
        youtube_destination = GetPrivateProfileIntW(
            L"Recording", L"youtube_destination", 0, ini.c_str()) != 0;
        both_destination = GetPrivateProfileIntW(
            L"Recording", L"both_destination", 0, ini.c_str()) != 0;
        automatic_transcription_enabled = GetPrivateProfileIntW(
            L"AI", L"automatic_transcription_enabled", 0, ini.c_str()) != 0;

        SR_LOG_INFO(L"Settings loaded: fps=%u, resolution=%up, bitrate=%u, output_dir=%s, camera_overlay=%s",
                    fps, resolution_height, bitrate_bps,
                    output_dir.empty() ? L"(default)" : output_dir.c_str(),
                    camera_overlay_enabled ? L"on" : L"off");
        return true;
    }

    bool save() const {
        return save_to_path(ini_path());
    }

    bool save_to_path(const std::wstring& ini) const {
        if (ini.empty()) return false;

        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(ini).parent_path(), ec);
        if (ec) {
            SR_LOG_ERROR(L"Cannot create settings directory");
            return false;
        }

        wchar_t buf[16]{};
        _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%u", fps);
        WritePrivateProfileStringW(L"Video", L"fps", buf, ini.c_str());
        _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%u", resolution_height);
        WritePrivateProfileStringW(L"Video", L"resolution_height", buf, ini.c_str());
        WritePrivateProfileStringW(L"Storage", L"output_dir", output_dir.c_str(), ini.c_str());
        WritePrivateProfileStringW(L"Camera", L"overlay_enabled",
                                   camera_overlay_enabled ? L"1" : L"0", ini.c_str());
        WritePrivateProfileStringW(L"Video", L"adaptive_recording",
                                   adaptive_recording_enabled ? L"1" : L"0", ini.c_str());
        WritePrivateProfileStringW(L"Recording", L"youtube_destination",
                                   youtube_destination ? L"1" : L"0", ini.c_str());
        WritePrivateProfileStringW(L"Recording", L"both_destination",
                                   both_destination ? L"1" : L"0", ini.c_str());
        WritePrivateProfileStringW(L"AI", L"automatic_transcription_enabled",
                                   automatic_transcription_enabled ? L"1" : L"0", ini.c_str());

        SR_LOG_INFO(L"Settings saved: fps=%u, resolution=%up, output_dir=%s, camera_overlay=%s",
                    fps, resolution_height,
                    output_dir.empty() ? L"(default)" : output_dir.c_str(),
                    camera_overlay_enabled ? L"on" : L"off");
        return true;
    }

    static std::wstring ini_path() {
#if defined(SR_LOCAL_DESKTOP_PERF_TEST)
        // Local performance runs use an isolated settings file so Normal and
        // adaptive profiles never modify the user's persistent configuration.
        wchar_t test_settings[MAX_PATH]{};
        const DWORD test_settings_length = GetEnvironmentVariableW(
            L"SR_LOCAL_SETTINGS_FILE", test_settings, _countof(test_settings));
        if (test_settings_length > 0 && test_settings_length < _countof(test_settings)) {
            return test_settings;
        }
#endif
        wchar_t appdata[MAX_PATH]{};
        if (!SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appdata))) {
            GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
        }
        if (appdata[0] == L'\0') return {};
        return std::wstring(appdata) + L"\\ScreenRecorder\\settings.ini";
    }

    static bool is_supported_resolution(uint32_t height) noexcept {
        return height == 360 || height == 480 || height == 720 || height == 1080;
    }

    static uint32_t compute_bitrate(uint32_t fps, uint32_t height) noexcept {
        const bool sixty_fps = fps == 60;
        switch (height) {
            case 360: return sixty_fps ? 2'500'000 : 1'500'000;
            case 720: return sixty_fps ? 8'000'000 : 5'000'000;
            case 1080: return sixty_fps ? 10'000'000 : 8'000'000;
            case 480:
            default: return sixty_fps ? 6'000'000 : 4'000'000;
        }
    }

    void set_resolution(uint32_t height) noexcept {
        if (!is_supported_resolution(height)) return;
        resolution_height = height;
        bitrate_bps = compute_bitrate(fps, resolution_height);
    }
};

} // namespace sr
