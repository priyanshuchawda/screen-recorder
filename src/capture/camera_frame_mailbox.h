#pragma once

#include <d3d11.h>
#include <mfobjects.h>
#include <wrl/client.h>
#include <cstdint>
#include <memory>
#include <mutex>

namespace sr {

// One-frame, latest-wins handoff from the asynchronous camera reader to the
// recorder GPU callback. Holding only the current sample avoids retaining the
// camera decoder's finite surface pool during preview or recording stalls.
class CameraFrameMailbox {
public:
    struct Snapshot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<IMFMediaBuffer> sample_lease;
        uint32_t width = 0;
        uint32_t height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        uint32_t subresource = 0;
        uint64_t sequence = 0;
        bool gpu_composition_active = false;
    };

    void publish(ID3D11Texture2D* texture, IMFMediaBuffer* sample_lease,
                 uint32_t width, uint32_t height, DXGI_FORMAT format,
                 uint32_t subresource = 0) {
        if (!texture || !sample_lease || !width || !height) return;
        std::lock_guard<std::mutex> lock(mutex_);
        texture_ = texture;
        sample_lease_ = sample_lease;
        width_ = width;
        height_ = height;
        format_ = format;
        subresource_ = subresource;
        ++sequence_;
    }

    Snapshot snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return { texture_, sample_lease_, width_, height_, format_, subresource_, sequence_,
                 gpu_composition_active_ };
    }

    void set_gpu_composition_active(bool active) {
        std::lock_guard<std::mutex> lock(mutex_);
        gpu_composition_active_ = active;
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        texture_.Reset();
        sample_lease_.Reset();
        width_ = height_ = 0;
        format_ = DXGI_FORMAT_UNKNOWN;
        subresource_ = 0;
        ++sequence_;
        gpu_composition_active_ = false;
    }

private:
    mutable std::mutex mutex_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture_;
    Microsoft::WRL::ComPtr<IMFMediaBuffer> sample_lease_;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    uint32_t subresource_ = 0;
    uint64_t sequence_ = 0;
    bool gpu_composition_active_ = false;
};

} // namespace sr
