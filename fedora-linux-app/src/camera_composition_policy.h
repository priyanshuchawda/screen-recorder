#pragma once

#include "encoder_policy.h"

#include <cstdint>
#include <string_view>

namespace sr::fedora {

constexpr bool encoder_accepts_va_surfaces(EncoderKind encoder) {
    return encoder == EncoderKind::VaLowPower || encoder == EncoderKind::VaApi ||
           encoder == EncoderKind::VaH265LowPower;
}

constexpr bool va_camera_compositor_enabled_by_default(std::string_view disable_value) {
    return disable_value != "1";
}

constexpr bool should_use_va_camera_compositor(
    bool enabled, bool camera_enabled, EncoderKind encoder) {
    return enabled && camera_enabled && encoder_accepts_va_surfaces(encoder);
}

constexpr std::string_view camera_software_flip_fragment(bool horizontal_flip) {
    return horizontal_flip ? "! videoflip method=horizontal-flip " : "";
}

constexpr bool should_retry_software_camera_compositor(
    bool va_compositor_active, std::uint64_t encoded_frames,
    std::string_view failed_source) {
    const bool va_composition_element_failed = failed_source == "screen_vpp" ||
        failed_source == "camera_vpp" || failed_source == "camera_compositor" ||
        failed_source == "screen_gpu_queue" || failed_source == "camera_record_gpu_queue";
    return va_compositor_active && encoded_frames == 0 && va_composition_element_failed;
}

}  // namespace sr::fedora
