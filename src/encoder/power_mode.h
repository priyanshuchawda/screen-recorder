#pragma once
// power_mode.h — T042: Dynamic power-mode encoder adjustment
// Reads GetSystemPowerStatus; base mode on battery clamps to 15fps/1.5Mbps/480p.
// High Quality uses the requested profile on AC and battery.

#include <windows.h>
#include <algorithm>
#include "utils/render_frame.h"     // EncoderProfile
#include "utils/logging.h"
#include "encoder/power_state_monitor.h"

namespace sr {

class PowerModeDetector {
public:
    static constexpr uint32_t kBatteryMaxFps = 15;
    static constexpr uint32_t kBatteryMaxBitrate = 1'500'000;
    // Keep battery 480p dimensions aligned for hardware H.264 encoders.
    static constexpr uint32_t kBatteryMaxWidth = 848;
    static constexpr uint32_t kBatteryMaxHeight = 480;

    static PowerSource detect_power_source() {
        SYSTEM_POWER_STATUS sps{};
        if (!GetSystemPowerStatus(&sps)) return PowerSource::Unknown;
        if (sps.ACLineStatus == 0) return PowerSource::Battery;
        if (sps.ACLineStatus == 1) return PowerSource::Ac;
        return PowerSource::Unknown;
    }

    // Compatibility helper: true means an affirmative AC observation only.
    static bool is_on_ac_power() {
        return detect_power_source() == PowerSource::Ac;
    }

    static EncoderProfile clamp_for_battery(const EncoderProfile& requested) {
        EncoderProfile throttled = requested;
        throttled.fps         = (std::min)(requested.fps,         kBatteryMaxFps);
        throttled.bitrate_bps = (std::min)(requested.bitrate_bps, kBatteryMaxBitrate);
        throttled.width       = (std::min)(requested.width,       kBatteryMaxWidth);
        throttled.height      = (std::min)(requested.height,      kBatteryMaxHeight);
        return throttled;
    }

    static EncoderProfile clamp_for_power_state(const EncoderProfile& requested, bool on_ac) {
        if (on_ac) {
            SR_LOG_INFO(L"[PowerMode] AC — profile: %u fps / %u bps / %ux%u",
                        requested.fps, requested.bitrate_bps,
                        requested.width, requested.height);
            return requested;
        }

        EncoderProfile throttled = clamp_for_battery(requested);
        SR_LOG_INFO(L"[PowerMode] Battery — throttling to %u fps / %u bps / %ux%u "
                    L"(requested: %u fps / %u bps / %ux%u)",
                    throttled.fps, throttled.bitrate_bps,
                    throttled.width, throttled.height,
                    requested.fps, requested.bitrate_bps,
                    requested.width, requested.height);
        return throttled;
    }

    static EncoderProfile clamp_for_quality_and_power_state(const EncoderProfile& requested,
                                                            bool on_ac,
                                                            bool high_quality) {
        if (high_quality) {
            SR_LOG_INFO(L"[PowerMode] HQ — profile: %u fps / %u bps / %ux%u "
                        L"(%s power; requested HQ profile preserved)",
                        requested.fps, requested.bitrate_bps,
                        requested.width, requested.height,
                        on_ac ? L"AC" : L"Battery");
            return requested;
        }

        return clamp_for_power_state(requested, on_ac);
    }

    // Clamp the requested EncoderProfile for the current power state.
    //   AC power  → unchanged (use requested profile)
    //   Battery   → aggressive: 15fps / 1.5Mbps / 848x480
    static EncoderProfile clamp_for_power(const EncoderProfile& requested) {
        return detect_power_source() == PowerSource::Battery
            ? clamp_for_battery(requested) : requested;
    }
};

// Shared recording policy. Unknown, AC and UPS states preserve the requested
// profile; the legacy battery clamp applies only to a confirmed battery state.
class RecordingPowerPolicy {
public:
    static EncoderProfile apply_startup_profile(const EncoderProfile& requested,
                                                PowerSource source,
                                                bool high_quality) {
        if (!high_quality && source == PowerSource::Battery)
            return PowerModeDetector::clamp_for_battery(requested);
        return requested;
    }

    static uint32_t capture_target_fps(uint32_t encoder_fps,
                                       PowerSource source,
                                       bool high_quality) {
        if (!high_quality && source == PowerSource::Battery)
            return (std::min)(encoder_fps, PowerModeDetector::kBatteryMaxFps);
        return encoder_fps;
    }
};

} // namespace sr
