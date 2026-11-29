#pragma once

#include <string>
#include <vector>

struct ID3D11Device;

namespace sr {

// Best-effort snapshot of capabilities and budgets exposed by this Windows
// installation. Missing values are omitted or explicitly marked unavailable;
// model-spec claims are never used as runtime evidence.
class HardwareInventory {
public:
    static std::vector<std::wstring> collect(ID3D11Device* active_device);
};

} // namespace sr
