#pragma once
// render_frame.h — Core data types for the recording pipeline
// Definitions from data-model.md

#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstddef>
#include <atomic>
#include <memory>
#include <utility>
#include <vector>
#include <string>

namespace sr {

using Microsoft::WRL::ComPtr;

struct Nv12SurfacePoolTelemetry {
    std::atomic<size_t> capacity{0};
    std::atomic<size_t> leased{0};
    std::atomic<size_t> leased_high_water{0};
    std::atomic<bool> active{false};

    void acquire() noexcept {
        const size_t now = leased.fetch_add(1, std::memory_order_acq_rel) + 1;
        size_t high = leased_high_water.load(std::memory_order_relaxed);
        while (now > high && !leased_high_water.compare_exchange_weak(
                   high, now, std::memory_order_relaxed, std::memory_order_relaxed)) {}
    }
    void release() noexcept { leased.fetch_sub(1, std::memory_order_acq_rel); }
};

struct TextureSurfaceSlot {
    explicit TextureSurfaceSlot(std::shared_ptr<Nv12SurfacePoolTelemetry> owner = {})
        : telemetry(std::move(owner)) {}

    std::atomic<bool> available{ true };
    std::shared_ptr<Nv12SurfacePoolTelemetry> telemetry;

    bool try_acquire() noexcept {
        bool expected = true;
        if (!available.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) return false;
        if (telemetry) telemetry->acquire();
        return true;
    }
    void release() noexcept {
        if (!available.exchange(true, std::memory_order_acq_rel) && telemetry) telemetry->release();
    }
};

struct TextureSurfaceLease {
    explicit TextureSurfaceLease(std::shared_ptr<TextureSurfaceSlot> owner_slot)
        : slot(std::move(owner_slot)) {}
    ~TextureSurfaceLease() {
        if (slot) slot->release();
    }
    TextureSurfaceLease(const TextureSurfaceLease&) = delete;
    TextureSurfaceLease& operator=(const TextureSurfaceLease&) = delete;
    std::shared_ptr<TextureSurfaceSlot> slot;
};

// A surface is reserved before the D3D video-processor blit. If creating the
// shared lease record then fails, release that reservation so the pool cannot
// leak a slot permanently. Factory injection keeps the failure path testable.
template <typename LeaseFactory>
std::shared_ptr<TextureSurfaceLease> try_make_texture_surface_lease(
    const std::shared_ptr<TextureSurfaceSlot>& slot, LeaseFactory&& factory) noexcept {
    if (!slot) return {};
    try {
        auto lease = std::forward<LeaseFactory>(factory)(slot);
        if (lease) return lease;
    } catch (...) {
    }
    slot->release();
    return {};
}

inline std::shared_ptr<TextureSurfaceLease> make_texture_surface_lease(
    const std::shared_ptr<TextureSurfaceSlot>& slot) noexcept {
    return try_make_texture_surface_lease(slot,
        [](const std::shared_ptr<TextureSurfaceSlot>& owner) {
            return std::make_shared<TextureSurfaceLease>(owner);
        });
}

// Video frame from capture engine, GPU-backed
struct RenderFrame {
    ComPtr<ID3D11Texture2D> texture;
    // Experimental D3D11 -> D3D12 shared-fence handoff. The native D3D12
    // encoder waits on this fence in its queue, without blocking the CPU.
    // Set only by the opt-in native D3D12 capture experiment; the fence itself
    // is owned by CaptureEngine and shared across all frames.
    uint64_t                producer_fence_value = 0;
    std::shared_ptr<TextureSurfaceLease> surface_lease;
    int64_t                 pts = 0;          // QPC ticks mapped to 100ns units
    uint32_t                width = 0;
    uint32_t                height = 0;
    bool                    is_duplicate = false;

    RenderFrame() = default;
    RenderFrame(RenderFrame&&) noexcept = default;
    RenderFrame& operator=(RenderFrame&&) noexcept = default;
    RenderFrame(const RenderFrame&) = delete;
    RenderFrame& operator=(const RenderFrame&) = delete;
};

// Audio packet from WASAPI or silence injector
struct AudioPacket {
    std::vector<uint8_t> buffer;
    uint32_t             frame_count = 0;
    int64_t              pts = 0;             // 100ns units
    bool                 is_silence = false;
    uint32_t             sample_rate = 48000;
    uint16_t             channels = 2;
    uint16_t             bits_per_sample = 16;
    bool                 is_float = false;
    // Frames already reported late by AudioTimelineMixer. This prevents a
    // later queue eviction from counting the same leading frames twice.
    uint64_t             mixer_late_frames_accounted = 0;
    // Source frames already represented in emitted mixer blocks. Used to avoid
    // counting an evicted packet's consumed prefix as additional loss.
    uint64_t             mixer_consumed_frames_accounted = 0;
    int64_t              capture_arrival_qpc_ticks = 0;
    int64_t              wasapi_qpc_position_100ns = 0;
    uint64_t             wasapi_device_position = 0;
    uint32_t             wasapi_buffer_flags = 0;

    AudioPacket() = default;
    AudioPacket(AudioPacket&&) noexcept = default;
    AudioPacket& operator=(AudioPacket&&) noexcept = default;
    AudioPacket(const AudioPacket&) = default;
    AudioPacket& operator=(const AudioPacket&) = default;
};

// File context for storage manager
struct FileContext {
    std::wstring active_path;   // .partial.mp4
    std::wstring final_path;    // .mp4
    HANDLE       file_handle = INVALID_HANDLE_VALUE;
    uint64_t     bytes_written = 0;

    FileContext() = default;
    FileContext(FileContext&&) noexcept = default;
    FileContext& operator=(FileContext&&) noexcept = default;
    FileContext(const FileContext&) = delete;
    FileContext& operator=(const FileContext&) = delete;
};

// Encoder configuration profile
struct EncoderProfile {
    uint32_t fps = 30;
    uint32_t bitrate_bps = 4'000'000;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t gop_seconds = 2;
    bool     low_latency = true;
    uint32_t b_frames = 0;
    // CBR by default, Baseline/Main profile
};

struct RecordingResolution {
    uint32_t width = 848;
    uint32_t height = 480;
};

inline constexpr RecordingResolution kEfficiencyRecordingResolution{848, 480};
inline constexpr RecordingResolution kHighQualityRecordingResolution{1920, 1080};

constexpr RecordingResolution recording_resolution_for_height(uint32_t height) noexcept {
    switch (height) {
        case 360: return {640, 360};
        case 720: return {1280, 720};
        case 1080: return kHighQualityRecordingResolution;
        case 480:
        default: return kEfficiencyRecordingResolution;
    }
}

constexpr RecordingResolution clamp_recording_resolution(
    uint32_t source_width,
    uint32_t source_height,
    RecordingResolution requested) noexcept
{
    return {
        source_width < requested.width ? source_width : requested.width,
        source_height < requested.height ? source_height : requested.height
    };
}

} // namespace sr
