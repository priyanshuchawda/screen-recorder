#include "utils/hardware_inventory.h"

#include <gtest/gtest.h>
#include <algorithm>

namespace {

bool has_event(const std::vector<std::wstring>& lines, const wchar_t* prefix) {
    return std::any_of(lines.begin(), lines.end(), [prefix](const std::wstring& line) {
        return line.find(prefix) == 0;
    });
}

TEST(HardwareInventory, MissingGraphicsDeviceIsReportedWithoutInventingCapabilities) {
    const auto lines = sr::HardwareInventory::collect(nullptr);

    EXPECT_TRUE(has_event(lines, L"event=hardware_os "));
    EXPECT_TRUE(has_event(lines, L"event=hardware_memory "));
    EXPECT_TRUE(has_event(lines, L"event=hardware_power "));
    EXPECT_TRUE(has_event(lines, L"event=hardware_cpu "));
    EXPECT_TRUE(has_event(lines, L"event=hardware_cpu_isa "));
    EXPECT_TRUE(has_event(lines, L"event=hardware_dxgi status=no_active_device"));
    EXPECT_FALSE(has_event(lines, L"event=hardware_dxgi adapter="));
}

} // namespace
