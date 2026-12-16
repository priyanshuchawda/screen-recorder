#pragma once

#include <array>
#include <deque>

#include "EncoderAPI.h"
#include "InputFrameResources.h"
#include "Utils.h"
#include "ReferenceFramesManager.h"

namespace DX12VideoEncoding
{

class EncoderH264DX12;

class EncoderH264 : public IEncoder
{
public:
    static constexpr uint32_t kFrameSlotCount = kNativeEncoderFrameSlotCount;
    EncoderH264(
        std::unique_ptr<EncoderH264DX12> encoder,
        std::array<std::unique_ptr<InputFrameResources>, kFrameSlotCount> inputFrameResources,
        uint32_t keyFrameInterval,
        uint32_t bFramesCount,
        uint32_t maxReferenceFrameCount);

    void PushFrame(const RawFrameData& frameData) override;
    bool StartEncodingPushedFrame() override;
    bool WaitForEncodedFrame(EncodedFrame& encodedFrame) override;
    EncoderAsyncMetrics GetAsyncMetrics() const override;
    void Flush() override;
    void Terminate() override;

private:

    struct RawFrame
    {
        RawFrameData frameData;
        D3D12_VIDEO_ENCODER_FRAME_TYPE_H264 frameType{ D3D12_VIDEO_ENCODER_FRAME_TYPE_H264_IDR_FRAME };
        uint64_t frameOrderNumber{};
        uint32_t idrPicId{};
        uint64_t futureReferenceFrameOrderNumber{}; // Only valid for B-frames
        bool useAsReference{ false };
    };

    struct InFlightFrame
    {
        RawFrame frame;
        uint64_t decodingOrderNumber = 0;
        uint32_t slot = 0;
    };

    std::optional<RawFrame> GetNextFrameToEncode();
    D3D12_VIDEO_ENCODER_FRAME_TYPE_H264 GetFrameType(uint64_t pictureOrderCountNumber);
    uint64_t GetNextReferenceFrameNumber(uint64_t pictureOrderCountNumber);
    uint64_t GetNextIDRFrameNumber(uint64_t pictureOrderCountNumber);

private:

    std::unique_ptr<EncoderH264DX12> m_encoder;
    Microsoft::WRL::Wrappers::Event m_termintateEvent;

    const uint32_t m_keyFrameInterval; // 0 - inifinite GOP
    const uint32_t m_bFramesCount;
    const uint32_t m_maxReferenceFrameCount;

    uint64_t m_currentFrameOrderNumber = 0;
    uint64_t m_currentDecodingOrderNumber = 0;
    uint64_t m_lastIdrNumber = 0;
    uint32_t m_idrPicId = 0;
    std::vector<uint64_t> m_encodedReferenceFrameOrderNumberList;
    std::array<std::unique_ptr<InputFrameResources>, kFrameSlotCount> m_inputFrameResources;

    std::optional<RawFrame> m_currentFrame;
    std::vector<RawFrame> m_reorderingFrameBuffer;
    std::deque<InFlightFrame> m_inFlightFrames;
    uint32_t m_nextFrameSlot = 0;
};

} // namespace DX12VideoEncoding
