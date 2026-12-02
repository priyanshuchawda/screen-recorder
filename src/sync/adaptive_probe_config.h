#pragma once

#include <cstdint>
#include <cwchar>
#include <string>
#include <string_view>
#include <utility>

namespace sr {

struct AdaptiveProbeConfig {
    std::wstring output;
    std::wstring scenario = L"av-sync";
    std::wstring audio_mode = L"loopback-only";
    uint32_t duration_seconds = 6;
    uint32_t workload_fps = 10;
    uint32_t max_fps = 60;
    uint32_t bitrate_bps = 5'000'000;
    uint32_t heartbeat_ms = 500;
    bool continuous_pcm = false;
    bool validate_only = false;
};

inline bool parse_adaptive_probe_config(int argc, wchar_t** argv,
                                        AdaptiveProbeConfig* config) {
    if (!config || argc < 2 || !argv) return false;
    AdaptiveProbeConfig parsed;
    const auto number = [](const wchar_t* text, uint32_t min, uint32_t max,
                           uint32_t* value) {
        if (!text || !*text || !value) return false;
        wchar_t* end = nullptr;
        const unsigned long long candidate = std::wcstoull(text, &end, 10);
        if (end == text || !end || *end != L'\0' || candidate < min || candidate > max) return false;
        *value = static_cast<uint32_t>(candidate);
        return true;
    };
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view option(argv[i] ? argv[i] : L"");
        if (option == L"--continuous-pcm") { parsed.continuous_pcm = true; continue; }
        if (option == L"--validate-only") { parsed.validate_only = true; continue; }
        if (option == L"--report-dirty-regions" || option == L"--skip-empty-dirty-regions" ||
            option == L"--stop-while-paused" || option.starts_with(L"--pause-after-ms=") ||
            option.starts_with(L"--pause-duration-ms=")) continue;
        if (i + 1 >= argc || !argv[i + 1]) return false;
        const wchar_t* value = argv[++i];
        if (option == L"--output") parsed.output = value;
        else if (option == L"--scenario") parsed.scenario = value;
        else if (option == L"--audio-mode") parsed.audio_mode = value;
        else if (option == L"--duration-seconds") {
            if (!number(value, 2, 3600, &parsed.duration_seconds)) return false;
        } else if (option == L"--workload-fps") {
            if (!number(value, 0, 120, &parsed.workload_fps)) return false;
        } else if (option == L"--max-fps") {
            if (!number(value, 1, 60, &parsed.max_fps)) return false;
        } else if (option == L"--bitrate-bps") {
            if (!number(value, 100'000, 50'000'000, &parsed.bitrate_bps)) return false;
        } else if (option == L"--heartbeat-ms") {
            if (!number(value, 100, 10'000, &parsed.heartbeat_ms)) return false;
        } else return false;
    }
    const bool static_scenario = parsed.scenario == L"static" || parsed.scenario == L"fine-text";
    const bool known_scenario = static_scenario || parsed.scenario == L"cursor" ||
        parsed.scenario == L"scrolling" || parsed.scenario == L"coding" ||
        parsed.scenario == L"motion" || parsed.scenario == L"av-sync";
    if (parsed.output.empty() || !known_scenario || parsed.audio_mode != L"loopback-only" ||
        (static_scenario ? parsed.workload_fps != 0 : parsed.workload_fps == 0)) return false;
    *config = std::move(parsed);
    return true;
}

} // namespace sr
