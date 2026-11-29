#include "encoder/hardware_mft_enumeration.h"

#include <dxgi.h>
#include <wrl/client.h>

namespace sr {

HRESULT EnumerateHardwareVideoEncoders(
    ID3D11Device* device,
    REFGUID output_subtype,
    IMFActivate*** activations,
    UINT32* count,
    HardwareMftEnumerationEvidence* evidence) {
    if (!activations || !count || !evidence) return E_POINTER;
    *activations = nullptr;
    *count = 0;
    *evidence = {};

    MFT_REGISTER_TYPE_INFO output_type{ MFMediaType_Video, output_subtype };
    LUID adapter_luid{};
    if (device) {
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
        evidence->adapter_query_hr = device->QueryInterface(IID_PPV_ARGS(&dxgi_device));
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(evidence->adapter_query_hr)) evidence->adapter_query_hr = dxgi_device->GetAdapter(&adapter);
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(evidence->adapter_query_hr)) evidence->adapter_query_hr = adapter->GetDesc(&desc);
        if (SUCCEEDED(evidence->adapter_query_hr)) adapter_luid = desc.AdapterLuid;
    } else { evidence->adapter_query_hr = E_POINTER; }

#if defined(NTDDI_VERSION) && defined(NTDDI_WIN10_RS1) && NTDDI_VERSION >= NTDDI_WIN10_RS1
    if (SUCCEEDED(evidence->adapter_query_hr)) {
        Microsoft::WRL::ComPtr<IMFAttributes> attributes;
        HRESULT hr = MFCreateAttributes(&attributes, 1);
        if (SUCCEEDED(hr)) {
            hr = attributes->SetBlob(MFT_ENUM_ADAPTER_LUID,
                reinterpret_cast<const UINT8*>(&adapter_luid), sizeof(adapter_luid));
        }
        if (SUCCEEDED(hr)) {
            hr = MFTEnum2(MFT_CATEGORY_VIDEO_ENCODER,
                MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                nullptr, &output_type, attributes.Get(), activations, count);
        }
        evidence->adapter_enumeration_hr = hr;
        if (SUCCEEDED(hr) && *count > 0) {
            evidence->adapter_associated = true;
            return S_OK;
        }
        ReleaseMftActivations(*activations, *count);
        *activations = nullptr;
        *count = 0;
    }
#endif

    // The fallback is useful on older Windows builds and vendor drivers that
    // do not register adapter association. Callers must preserve that fact.
    evidence->global_fallback_used = true;
    evidence->global_fallback_hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
        MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
        nullptr, &output_type, activations, count);
    return evidence->global_fallback_hr;
}

void ReleaseMftActivations(IMFActivate** activations, UINT32 count) noexcept {
    if (!activations) return;
    for (UINT32 i = 0; i < count; ++i) {
        if (activations[i]) activations[i]->Release();
    }
    CoTaskMemFree(activations);
}

} // namespace sr
