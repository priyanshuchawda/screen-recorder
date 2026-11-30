#pragma once

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <d3d11.h>

namespace sr {

struct HardwareMftEnumerationEvidence {
    HRESULT adapter_query_hr = E_PENDING;
    HRESULT adapter_enumeration_hr = E_NOTIMPL;
    HRESULT global_fallback_hr = E_PENDING;
    bool global_fallback_used = false;
    bool adapter_associated = false;
};

// Enumerates hardware video encoders associated with the D3D11 device's
// adapter when MFTEnum2 is available. Falls back to global MFTEnumEx and
// reports adapter_associated=false so callers do not overstate the evidence.
HRESULT EnumerateHardwareVideoEncoders(
    ID3D11Device* device,
    REFGUID output_subtype,
    IMFActivate*** activations,
    UINT32* count,
    HardwareMftEnumerationEvidence* evidence);

void ReleaseMftActivations(IMFActivate** activations, UINT32 count) noexcept;

} // namespace sr
