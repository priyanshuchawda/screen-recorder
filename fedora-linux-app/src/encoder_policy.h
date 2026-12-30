#pragma once

#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <vector>

namespace sr::fedora {

enum class EncoderKind {
    VaLowPower,
    QuickSync,
    VaApi,
    OpenH264,
    VaH265LowPower,
};

struct EncoderAvailability {
    bool va_low_power{};
    bool quick_sync{};
    bool va_api{};
    bool openh264{};
    bool va_h265_low_power{};
};

inline std::vector<EncoderKind> encoder_candidates(const EncoderAvailability& availability,
                                                    bool prefer_h265 = true) {
    std::vector<EncoderKind> candidates;
    if (prefer_h265 && availability.va_h265_low_power)
        candidates.push_back(EncoderKind::VaH265LowPower);
    if (availability.va_low_power) candidates.push_back(EncoderKind::VaLowPower);
    if (availability.quick_sync) candidates.push_back(EncoderKind::QuickSync);
    if (availability.va_api) candidates.push_back(EncoderKind::VaApi);
    if (availability.openh264) candidates.push_back(EncoderKind::OpenH264);
    return candidates;
}

inline std::string encoder_pipeline_fragment(EncoderKind kind, int bitrate_kbps, int fps,
                                             bool local_quality_based_hevc = false) {
    const int keyframe_interval = fps * 2;
    switch (kind) {
    case EncoderKind::VaLowPower:
        return std::format("vah264lpenc rate-control=cbr bitrate={} key-int-max={}",
                           bitrate_kbps, keyframe_interval);
    case EncoderKind::QuickSync:
        return std::format("qsvh264enc rate-control=cbr bitrate={} gop-size={}",
                           bitrate_kbps, keyframe_interval);
    case EncoderKind::VaApi:
        return std::format("vah264enc rate-control=cbr bitrate={} key-int-max={}",
                           bitrate_kbps, keyframe_interval);
    case EncoderKind::OpenH264:
        return std::format("openh264enc rate-control=bitrate bitrate={} gop-size={} complexity=low",
                           bitrate_kbps * 1000, keyframe_interval);
    case EncoderKind::VaH265LowPower:
        if (local_quality_based_hevc)
            return std::format("vah265lpenc rate-control=qvbr bitrate={} qpi=20 key-int-max={}",
                               bitrate_kbps, keyframe_interval);
        return std::format("vah265lpenc rate-control=cbr bitrate={} key-int-max={}",
                           bitrate_kbps, keyframe_interval);
    }
    return {};
}

inline std::vector<EncoderKind> hevc_encoder_candidates(bool va_low_power_available) {
    return va_low_power_available
        ? std::vector<EncoderKind>{EncoderKind::VaH265LowPower}
        : std::vector<EncoderKind>{};
}

inline constexpr std::string_view encoder_parser_fragment(EncoderKind kind) {
    return kind == EncoderKind::VaH265LowPower
        ? "h265parse config-interval=-1 ! video/x-h265,stream-format=hvc1,alignment=au"
        : "h264parse config-interval=-1";
}

inline constexpr std::string_view encoder_codec_name(EncoderKind kind) {
    return kind == EncoderKind::VaH265LowPower ? "hevc" : "h264";
}

constexpr bool should_retry_encoder_startup(std::uint64_t encoded_frames,
                                            std::size_t candidate_index,
                                            std::size_t candidate_count) {
    return encoded_frames == 0 && candidate_index + 1 < candidate_count;
}

}  // namespace sr::fedora
