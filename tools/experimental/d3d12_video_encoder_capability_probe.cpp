#include <windows.h>
#include <d3d12.h>
#include <d3d12video.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <iostream>

#include "encoder/encoder_probe.h"

using Microsoft::WRL::ComPtr;

static HRESULT check_video_feature_safely(ID3D12VideoDevice* device,
                                          D3D12_FEATURE_VIDEO feature,
                                          void* data, UINT size,
                                          bool* seh_fault_caught) noexcept {
    __try {
        return device->CheckFeatureSupport(feature, data, size);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *seh_fault_caught = true;
        return E_UNEXPECTED;
    }
}

int wmain() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        std::wcerr << L"event=d3d12_probe_setup_failed stage=com hr=0x" << std::hex
                   << static_cast<unsigned>(hr) << std::endl;
        return 1;
    }
    const HRESULT mf_hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(mf_hr)) {
        std::wcerr << L"event=d3d12_probe_setup_failed stage=mf hr=0x" << std::hex
                   << static_cast<unsigned>(mf_hr) << std::endl;
        CoUninitialize();
        return 1;
    }
    sr::ProbeResult baseline{};
    if (!sr::EncoderProbe::run(baseline) || !baseline.d3d_device) {
        std::wcerr << L"event=d3d12_probe_setup_failed stage=d3d11_adapter_discovery" << std::endl;
        MFShutdown(); CoUninitialize();
        return 2;
    }
    std::wcout << L"event=d3d12_probe_stage stage=adapter_ready adapter="
               << baseline.adapter_name << std::endl;
    ComPtr<IDXGIDevice> dxgi_device;
    ComPtr<IDXGIAdapter> adapter;
    hr = baseline.d3d_device.As(&dxgi_device);
    if (SUCCEEDED(hr)) hr = dxgi_device->GetAdapter(&adapter);
    if (FAILED(hr) || !adapter) {
        std::wcerr << L"event=d3d12_probe_setup_failed stage=selected_adapter hr=0x"
                   << std::hex << static_cast<unsigned>(hr) << std::endl;
        MFShutdown(); CoUninitialize();
        return 3;
    }
    ComPtr<ID3D12Device> d3d12_device;
    hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                           IID_PPV_ARGS(&d3d12_device));
    if (FAILED(hr) || !d3d12_device) {
        std::wcout << L"event=d3d12_probe_unavailable adapter=" << baseline.adapter_name
                   << L" hr=0x" << std::hex << static_cast<unsigned>(hr) << std::endl;
        MFShutdown(); CoUninitialize();
        return 0;
    }
    std::wcout << L"event=d3d12_probe_stage stage=device_created" << std::endl;
    ComPtr<ID3D12VideoDevice> video_device;
    hr = d3d12_device.As(&video_device);
    if (FAILED(hr) || !video_device) {
        std::wcout << L"event=d3d12_video_interface_unavailable adapter="
                   << baseline.adapter_name << L" hr=0x" << std::hex
                   << static_cast<unsigned>(hr) << std::endl;
        MFShutdown(); CoUninitialize();
        return 0;
    }

    std::wcout << L"event=d3d12_video_adapter adapter=" << baseline.adapter_name
               << L" device_creation=ok video_interface=ok" << std::endl;

    constexpr std::array<D3D12_VIDEO_ENCODER_CODEC, 2> codecs{
        D3D12_VIDEO_ENCODER_CODEC_H264,
        D3D12_VIDEO_ENCODER_CODEC_HEVC
    };
    constexpr std::array<D3D12_VIDEO_ENCODER_RATE_CONTROL_MODE, 5> modes{
        D3D12_VIDEO_ENCODER_RATE_CONTROL_MODE_CBR,
        D3D12_VIDEO_ENCODER_RATE_CONTROL_MODE_VBR,
        D3D12_VIDEO_ENCODER_RATE_CONTROL_MODE_CQP,
        D3D12_VIDEO_ENCODER_RATE_CONTROL_MODE_QVBR,
        D3D12_VIDEO_ENCODER_RATE_CONTROL_MODE_ABSOLUTE_QP_MAP
    };
    for (const auto codec : codecs) {
        bool seh_fault_caught = false;
        D3D12_FEATURE_DATA_VIDEO_ENCODER_CODEC codec_support{};
        codec_support.NodeIndex = 0;
        codec_support.Codec = codec;
        const HRESULT codec_hr = check_video_feature_safely(video_device.Get(),
            D3D12_FEATURE_VIDEO_ENCODER_CODEC, &codec_support, sizeof(codec_support),
            &seh_fault_caught);
        if (seh_fault_caught) {
            std::wcout << L"event=d3d12_driver_fault stage=codec_query codec="
                       << (codec == D3D12_VIDEO_ENCODER_CODEC_H264 ? L"h264" : L"hevc")
                       << L" seh_fault_caught=1"
                       << L"; stopping further video feature queries" << std::endl;
            MFShutdown();
            CoUninitialize();
            return 4;
        }
        const wchar_t* codec_name = codec == D3D12_VIDEO_ENCODER_CODEC_H264 ? L"h264" : L"hevc";
        std::wcout << L"event=d3d12_codec codec=" << codec_name
                   << L" codec_query_hr=0x" << std::hex << static_cast<unsigned>(codec_hr)
                   << L" codec_supported=" << std::dec << (codec_support.IsSupported ? 1 : 0) << std::endl;
        for (const auto mode : modes) {
            D3D12_FEATURE_DATA_VIDEO_ENCODER_RATE_CONTROL_MODE support{};
            support.NodeIndex = 0;
            support.Codec = codec;
            support.RateControlMode = mode;
            const HRESULT query_hr = check_video_feature_safely(video_device.Get(),
                D3D12_FEATURE_VIDEO_ENCODER_RATE_CONTROL_MODE, &support, sizeof(support),
                &seh_fault_caught);
            if (seh_fault_caught) {
                std::wcout << L"event=d3d12_driver_fault stage=rate_control_query codec="
                           << codec_name << L" mode=" << static_cast<unsigned>(mode)
                           << L" seh_fault_caught=1"
                           << L"; stopping further video feature queries" << std::endl;
                MFShutdown();
                CoUninitialize();
                return 4;
            }
            std::wcout << L"event=d3d12_rate_control codec=" << codec_name
                       << L" mode=" << static_cast<unsigned>(mode)
                       << L" query_hr=0x" << std::hex << static_cast<unsigned>(query_hr)
                       << L" supported=" << std::dec << (support.IsSupported ? 1 : 0) << std::endl;
        }
        D3D12_FEATURE_DATA_VIDEO_ENCODER_INPUT_FORMAT format_support{};
        format_support.NodeIndex = 0;
        format_support.Codec = codec;
        format_support.Format = DXGI_FORMAT_NV12;
        seh_fault_caught = false;
        const HRESULT format_hr = check_video_feature_safely(video_device.Get(),
            D3D12_FEATURE_VIDEO_ENCODER_INPUT_FORMAT, &format_support, sizeof(format_support),
            &seh_fault_caught);
        if (seh_fault_caught) {
            std::wcout << L"event=d3d12_driver_fault stage=input_format_query codec="
                       << codec_name << L" seh_fault_caught=1"
                       << L"; stopping further video feature queries" << std::endl;
            MFShutdown();
            CoUninitialize();
            return 4;
        }
        std::wcout << L"event=d3d12_input_format codec=" << codec_name
                   << L" format=NV12 query_hr=0x" << std::hex << static_cast<unsigned>(format_hr)
                   << L" supported=" << std::dec << (format_support.IsSupported ? 1 : 0) << std::endl;
    }
    MFShutdown();
    CoUninitialize();
    return 0;
}
