#pragma once
// encoder_probe.h — D3D11 device creation and hardware H.264 encoder enumeration
// T008: Setup D3D11 device and HW Encoder enumeration

#include <d3d11.h>
#include <d3d11_1.h>   // ID3D11Multithread
#include <dxgi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <wrl/client.h>
#include <string>

namespace sr {

using Microsoft::WRL::ComPtr;

struct ProbeResult {
    ComPtr<ID3D11Device>         d3d_device;
    ComPtr<ID3D11DeviceContext>  d3d_context;
    ComPtr<IDXGIAdapter>         adapter;
    ComPtr<IMFDXGIDeviceManager> dxgi_device_manager;
    UINT                         reset_token = 0;
    bool                         hw_encoder_available = false;
    bool                         encoder_adapter_associated = false;
    bool                         hevc_encoder_available = false;
    bool                         hevc_encoder_adapter_associated = false;
    HRESULT                      h264_adapter_query_hr = E_PENDING;
    HRESULT                      h264_adapter_enum_hr = E_NOTIMPL;
    HRESULT                      h264_global_enum_hr = E_PENDING;
    HRESULT                      hevc_adapter_query_hr = E_PENDING;
    HRESULT                      hevc_adapter_enum_hr = E_NOTIMPL;
    HRESULT                      hevc_global_enum_hr = E_PENDING;
    UINT32                       h264_candidate_count = 0;
    UINT32                       hevc_candidate_count = 0;
    bool                         h264_global_fallback_used = false;
    bool                         hevc_global_fallback_used = false;
    std::wstring                 encoder_name;
    std::wstring                 hevc_encoder_name;
    std::wstring                 encoder_candidate_clsid;
    std::wstring                 hevc_encoder_candidate_clsid;
    std::wstring                 adapter_name;
};

class EncoderProbe {
public:
    // Create D3D11 device + enumerate hardware H.264 encoders
    // Returns false if D3D11 device creation fails
    static bool run(ProbeResult& result);

    // Adapter selection policy used before D3D11 device creation.
    // Higher score wins; software adapters are always below hardware adapters.
    static int adapter_preference_score(UINT vendor_id, bool is_software) noexcept;
};

} // namespace sr
