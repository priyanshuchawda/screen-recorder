#include "encoder/encoder_probe.h"
#include "utils/hardware_inventory.h"

#include <mfapi.h>
#include <cstdio>

int wmain() {
    const HRESULT mf_hr = MFStartup(MF_VERSION);
    if (FAILED(mf_hr)) {
        std::fwprintf(stderr, L"MFStartup failed: 0x%08X\n", static_cast<unsigned>(mf_hr));
        return 2;
    }

    sr::ProbeResult probe;
    if (!sr::EncoderProbe::run(probe)) {
        std::fwprintf(stderr, L"Could not initialize the app's D3D11 adapter-selection path.\n");
        MFShutdown();
        return 3;
    }

    std::wprintf(L"event=hardware_probe mode=read_only adapter_probe=%s encoder_candidate=%s\n",
                 probe.adapter_name.c_str(),
                 probe.hw_encoder_available ? probe.encoder_name.c_str() : L"none");
    for (const auto& line : sr::HardwareInventory::collect(probe.d3d_device.Get())) {
        std::wprintf(L"%s\n", line.c_str());
    }

    probe.dxgi_device_manager.Reset();
    probe.d3d_context.Reset();
    probe.d3d_device.Reset();
    probe.adapter.Reset();
    MFShutdown();
    return 0;
}
