#include "encoder/encoder_probe.h"
#include "utils/hardware_inventory.h"
#include "build_info.h"

#include <mfapi.h>
#include <cstdio>

namespace {
struct ComApartment {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComApartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
    bool ok() const { return SUCCEEDED(hr); }
};

struct MediaFoundationRuntime {
    HRESULT hr = MFStartup(MF_VERSION);
    ~MediaFoundationRuntime() { if (SUCCEEDED(hr)) MFShutdown(); }
    bool ok() const { return SUCCEEDED(hr); }
};
}

int wmain() {
    std::wprintf(L"event=hardware_build commit=%s working_tree=%s compiler=%s configuration=%s windows_sdk=%s target_arch=%s configured_flags=%s binary_role=read_only_inventory_probe\n",
        SR_BUILD_COMMIT, SR_BUILD_TREE_STATE, SR_BUILD_COMPILER_TOKEN,
        SR_BUILD_CONFIGURATION, SR_WINDOWS_SDK, SR_BUILD_ARCH, SR_BUILD_FLAGS);
    ComApartment com;
    if (!com.ok()) {
        std::fwprintf(stderr, L"CoInitializeEx(MTA) failed: 0x%08X\n", static_cast<unsigned>(com.hr));
        return 2;
    }
    MediaFoundationRuntime media_foundation;
    if (!media_foundation.ok()) {
        std::fwprintf(stderr, L"MFStartup failed: 0x%08X\n", static_cast<unsigned>(media_foundation.hr));
        return 2;
    }

    sr::ProbeResult probe;
    if (!sr::EncoderProbe::run(probe)) {
        std::fwprintf(stderr, L"Could not initialize the app's D3D11 adapter-selection path.\n");
        return 3;
    }

    std::wprintf(L"event=hardware_probe mode=read_only adapter_probe=%s h264_candidate=%s h264_candidate_clsid=%s h264_candidate_count=%u h264_adapter_association=%s h264_adapter_query_hr=0x%08X h264_adapter_enum_hr=0x%08X h264_global_fallback_used=%u h264_global_enum_hr=0x%08X hevc_candidate=%s hevc_candidate_clsid=%s hevc_candidate_count=%u hevc_adapter_association=%s hevc_adapter_query_hr=0x%08X hevc_adapter_enum_hr=0x%08X hevc_global_fallback_used=%u hevc_global_enum_hr=0x%08X evidence=enumerated_not_profile_negotiated\n",
                 probe.adapter_name.c_str(),
                 probe.hw_encoder_available ? probe.encoder_name.c_str() : L"none",
                 probe.encoder_candidate_clsid.empty() ? L"unavailable" : probe.encoder_candidate_clsid.c_str(),
                 probe.h264_candidate_count,
                 probe.encoder_adapter_associated ? L"matched" : L"unknown_global_fallback",
                 static_cast<unsigned>(probe.h264_adapter_query_hr),
                 static_cast<unsigned>(probe.h264_adapter_enum_hr),
                 probe.h264_global_fallback_used ? 1u : 0u,
                 static_cast<unsigned>(probe.h264_global_enum_hr),
                 probe.hevc_encoder_available ? probe.hevc_encoder_name.c_str() : L"none",
                 probe.hevc_encoder_candidate_clsid.empty() ? L"unavailable" : probe.hevc_encoder_candidate_clsid.c_str(),
                 probe.hevc_candidate_count,
                 probe.hevc_encoder_adapter_associated ? L"matched" : L"unknown_global_fallback",
                 static_cast<unsigned>(probe.hevc_adapter_query_hr),
                 static_cast<unsigned>(probe.hevc_adapter_enum_hr),
                 probe.hevc_global_fallback_used ? 1u : 0u,
                 static_cast<unsigned>(probe.hevc_global_enum_hr));
    for (const auto& line : sr::HardwareInventory::collect(probe.d3d_device.Get())) {
        std::wprintf(L"%s\n", line.c_str());
    }

    probe.dxgi_device_manager.Reset();
    probe.d3d_context.Reset();
    probe.d3d_device.Reset();
    probe.adapter.Reset();
    return 0;
}
