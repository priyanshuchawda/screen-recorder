#include "EncoderAPI.h"
#include "Utils.h"

#include <dxgi1_6.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace DX12VideoEncoding;

namespace {

class SyntheticNv12Frame final : public IRawFrameData {
public:
    SyntheticNv12Frame(std::uint32_t width, std::uint32_t height, std::uint32_t frame_index)
        : width_(width), height_(height), y_(static_cast<std::size_t>(width) * height),
          uv_(static_cast<std::size_t>(width) * height / 2) {
        for (std::uint32_t y = 0; y < height_; ++y) {
            for (std::uint32_t x = 0; x < width_; ++x) {
                const auto gradient = static_cast<std::uint8_t>(16 + 200ull * x / width_);
                const bool moving_block = x >= (frame_index * 17u) % (width_ - 160u) &&
                    x < (frame_index * 17u) % (width_ - 160u) + 160u &&
                    y >= height_ / 3 && y < height_ / 3 + 120u;
                y_[static_cast<std::size_t>(y) * width_ + x] = moving_block ? 220 : gradient;
            }
        }
        for (std::uint32_t y = 0; y < height_ / 2; ++y) {
            for (std::uint32_t x = 0; x < width_; x += 2) {
                const auto offset = static_cast<std::size_t>(y) * width_ + x;
                uv_[offset] = static_cast<std::uint8_t>(96 + (frame_index % 16));
                uv_[offset + 1] = static_cast<std::uint8_t>(160 - (frame_index % 16));
            }
        }
    }

    void* GetY() const override { return const_cast<std::uint8_t*>(y_.data()); }
    void* GetUV() const override { return const_cast<std::uint8_t*>(uv_.data()); }
    std::size_t GetLinesizeY() const override { return width_; }
    std::size_t GetLinesizeUV() const override { return width_; }
    std::uint32_t GetWidth() const override { return width_; }
    std::uint32_t GetHeight() const override { return height_; }

private:
    std::uint32_t width_;
    std::uint32_t height_;
    std::vector<std::uint8_t> y_;
    std::vector<std::uint8_t> uv_;
};

ComPtr<ID3D12Device> create_device(std::wstring& adapter_name) {
    ComPtr<IDXGIFactory6> factory;
    ThrowIfFailed(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));

    for (UINT index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> adapter;
        const HRESULT enum_hr = factory->EnumAdapterByGpuPreference(
            index, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
        if (enum_hr == DXGI_ERROR_NOT_FOUND) break;
        ThrowIfFailed(enum_hr);

        DXGI_ADAPTER_DESC1 desc{};
        ThrowIfFailed(adapter->GetDesc1(&desc));
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;

        ComPtr<ID3D12Device> device;
        const HRESULT device_hr = D3D12CreateDevice(
            adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
        if (SUCCEEDED(device_hr)) {
            adapter_name = desc.Description;
            return device;
        }
    }
    throw std::runtime_error("No hardware adapter could create a D3D12 device at feature level 11_0");
}

void write_encoded_frames(IEncoder& encoder, std::ofstream& output, std::uint32_t& count) {
    EncodedFrame frame;
    while (encoder.StartEncodingPushedFrame()) {
        if (!encoder.WaitForEncodedFrame(frame)) break;
        if (frame.encodedData.empty()) throw std::runtime_error("encoder returned an empty access unit");
        output.write(reinterpret_cast<const char*>(frame.encodedData.data()),
                     static_cast<std::streamsize>(frame.encodedData.size()));
        if (!output) throw std::runtime_error("failed to write encoded H.264 access unit");
        ++count;
        std::cout << "frame=" << frame.pictureOrderCountNumber
                  << " keyframe=" << frame.isKeyFrame
                  << " bytes=" << frame.encodedData.size() << '\n';
    }
}

} // namespace

int main(int argc, char** argv) {
    constexpr std::uint32_t width = 1920;
    constexpr std::uint32_t height = 1080;
    constexpr std::uint32_t frame_rate = 30;
    std::uint32_t frame_count = 120;
    const std::string output_path = argc > 1 ? argv[1] : "native-d3d12-h264.h264";
    if (argc > 2) {
        const std::string count_text = argv[2];
        const auto result = std::from_chars(count_text.data(), count_text.data() + count_text.size(), frame_count);
        if (result.ec != std::errc{} || result.ptr != count_text.data() + count_text.size() || frame_count == 0) {
            std::cerr << "Usage: d3d12_native_h264_reference.exe [output.h264] [frame-count]\n";
            return 2;
        }
    }
    if (width % 2 || height % 2 || width <= 160 || height <= 120) return 2;

    try {
        std::wstring adapter_name;
        const auto device = create_device(adapter_name);
        std::wcout << L"adapter=" << adapter_name << L" feature_level=11_0\n";
        auto encoder = CreateH264Encoder(device, EncoderConfiguration{
            .width = width,
            .height = height,
            .fps = {.numerator = frame_rate, .denominator = 1},
            .keyFrameInterval = frame_rate * 2,
            .bFramesCount = 0,
            .maxReferenceFrameCount = 2,
        });

        std::ofstream output(output_path, std::ios::binary | std::ios::trunc);
        if (!output) throw std::runtime_error("could not create output bitstream");
        std::uint32_t encoded_count = 0;
        for (std::uint32_t index = 0; index < frame_count; ++index) {
            auto input = std::make_shared<SyntheticNv12Frame>(width, height, index);
            encoder->PushFrame(input);
            write_encoded_frames(*encoder, output, encoded_count);
        }
        encoder->Flush();
        write_encoded_frames(*encoder, output, encoded_count);
        encoder->Terminate();
        output.close();
        if (encoded_count != frame_count) {
            throw std::runtime_error("encoded frame count did not match submitted frame count");
        }
        std::cout << "output=" << output_path << " encoded_frames=" << encoded_count
                  << " width=" << width << " height=" << height << " fps=" << frame_rate
                  << " gop_frames=" << frame_rate * 2 << " b_frames=0\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "native D3D12 H.264 experiment failed: " << error.what() << '\n';
        return 1;
    }
}
