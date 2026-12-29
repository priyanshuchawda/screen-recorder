#pragma once

#include "encoder_policy.h"

#include <cstdint>
#include <string_view>

namespace sr::fedora {

constexpr bool encoder_accepts_va_surfaces(EncoderKind encoder) {
    return encoder == EncoderKind::VaLowPower || encoder == EncoderKind::VaApi;
}

constexpr bool should_use_experimental_va_camera_compositor(
    bool requested, bool camera_enabled, EncoderKind encoder) {
    return requested && camera_enabled && encoder_accepts_va_surfaces(encoder);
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
