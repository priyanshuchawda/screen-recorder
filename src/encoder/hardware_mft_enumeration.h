#pragma once

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <d3d11.h>

namespace sr {

// Enumerates hardware video encoders associated with the D3D11 device's
// adapter when MFTEnum2 is available. Falls back to global MFTEnumEx and
// reports adapter_associated=false so callers do not overstate the evidence.
HRESULT EnumerateHardwareVideoEncoders(
    ID3D11Device* device,
    REFGUID output_subtype,
    IMFActivate*** activations,
    UINT32* count,
    bool* adapter_associated);

void ReleaseMftActivations(IMFActivate** activations, UINT32 count) noexcept;

} // namespace sr
