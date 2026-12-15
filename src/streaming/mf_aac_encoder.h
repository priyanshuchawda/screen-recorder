#pragma once

#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "streaming/encoded_packet.h"

namespace sr {

// Optional synchronous Media Foundation AAC-LC encoder for the cloud sink.
// Input is interleaved float PCM from AudioTimelineMixer; output packets are
// raw AAC access units with the ASC reported by the configured output type.
// COM must already be initialized and Media Foundation started. The owner must
// call this on one thread and finalize before releasing it.
class MfAacEncoder {
public:
    template <typename T>
    using ComPtr = Microsoft::WRL::ComPtr<T>;

    MfAacEncoder() = default;
    ~MfAacEncoder();
    MfAacEncoder(const MfAacEncoder&) = delete;
    MfAacEncoder& operator=(const MfAacEncoder&) = delete;

    bool initialize(uint32_t sample_rate, uint16_t channels,
                    uint32_t bitrate, std::string* error = nullptr);
    bool encode(std::span<const float> interleaved_pcm, int64_t pts_100ns,
                std::vector<EncodedPacket>& output,
                std::string* error = nullptr);
    bool finalize(std::vector<EncodedPacket>& output,
                  std::string* error = nullptr);
    void abort() noexcept;

    const EncodedTrackFormat& format() const noexcept { return format_; }

private:
    bool drain(std::vector<EncodedPacket>& output, std::string* error);
    bool make_input_sample(std::span<const float> pcm, int64_t pts_100ns,
                           ComPtr<IMFSample>& sample, std::string* error);
    bool set_error(HRESULT hr, const char* operation, std::string* error) const;

    ComPtr<IMFTransform> transform_;
    EncodedTrackFormat format_{};
    uint32_t sample_rate_ = 0;
    uint16_t channels_ = 0;
    int64_t timeline_origin_pts_100ns_ = 0;
    uint64_t next_sequence_ = 0;
    bool initialized_ = false;
    bool finalized_ = false;
    bool timeline_seeded_ = false;
};

} // namespace sr
