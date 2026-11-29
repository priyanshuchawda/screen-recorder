#include "utils/hardware_inventory.h"

#include <windows.h>
#include <winternl.h>
#include <dxgi1_4.h>
#include <d3d11.h>
#include <d3dkmthk.h>
#include <intrin.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

namespace sr {
namespace {

std::wstring token(std::wstring value) {
    for (auto& c : value) {
        if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n') c = L'_';
        else if (c == L'=' || c == L'\\') c = L'-';
    }
    while (!value.empty() && value.back() == L'_') value.pop_back();
    return value.empty() ? L"unknown" : value;
}

std::wstring hex32(uint32_t value) {
    wchar_t buffer[16]{};
    swprintf_s(buffer, L"0x%08X", value);
    return buffer;
}

bool query_topology(std::vector<std::byte>& bytes, LOGICAL_PROCESSOR_RELATIONSHIP relation) {
    DWORD size = 0;
    GetLogicalProcessorInformationEx(relation, nullptr, &size);
    if (size == 0) return false;
    bytes.resize(size);
    if (!GetLogicalProcessorInformationEx(
            relation,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(bytes.data()),
            &size)) {
        bytes.clear();
        return false;
    }
    bytes.resize(size);
    return true;
}

std::wstring cpu_brand(uint32_t& family, uint32_t& model, uint32_t& stepping,
                       std::wstring& vendor, bool& avx2_hardware,
                       bool& fma_hardware, bool& sse42_hardware,
                       bool& bmi2_hardware, bool& sha_hardware,
                       bool& avx2_usable, bool& fma_usable) {
    int registers[4]{};
    __cpuid(registers, 0);
    const uint32_t max_basic = static_cast<uint32_t>(registers[0]);
    char vendor_text[13]{};
    std::memcpy(vendor_text + 0, &registers[1], 4);
    std::memcpy(vendor_text + 4, &registers[3], 4);
    std::memcpy(vendor_text + 8, &registers[2], 4);
    vendor.assign(vendor_text, vendor_text + std::strlen(vendor_text));

    uint32_t eax = 0;
    uint32_t ebx = 0;
    uint32_t ecx = 0;
    if (max_basic >= 1) {
        __cpuidex(registers, 1, 0);
        eax = static_cast<uint32_t>(registers[0]);
        ecx = static_cast<uint32_t>(registers[2]);
        const uint32_t base_family = (eax >> 8) & 0xF;
        const uint32_t ext_family = (eax >> 20) & 0xFF;
        const uint32_t base_model = (eax >> 4) & 0xF;
        const uint32_t ext_model = (eax >> 16) & 0xF;
        family = base_family == 0xF ? base_family + ext_family : base_family;
        model = (base_family == 0x6 || base_family == 0xF)
            ? (ext_model << 4) | base_model : base_model;
        stepping = eax & 0xF;
        sse42_hardware = (ecx & (1u << 20)) != 0;
        fma_hardware = (ecx & (1u << 12)) != 0;
    }

    bool osxsave = false;
    if (max_basic >= 1) {
        __cpuidex(registers, 1, 0);
        const uint32_t ecx1 = static_cast<uint32_t>(registers[2]);
        osxsave = (ecx1 & (1u << 27)) != 0;
        const bool avx_hardware = (ecx1 & (1u << 28)) != 0;
        avx2_hardware = avx_hardware;
    }

    if (max_basic >= 7) {
        __cpuidex(registers, 7, 0);
        ebx = static_cast<uint32_t>(registers[1]);
        avx2_hardware = avx2_hardware && (ebx & (1u << 5)) != 0;
        bmi2_hardware = (ebx & (1u << 8)) != 0;
        sha_hardware = (ebx & (1u << 29)) != 0;
    }

    const DWORD64 enabled_xstate = GetEnabledXStateFeatures();
    const bool avx_os_state = osxsave && ((enabled_xstate & XSTATE_MASK_AVX) == XSTATE_MASK_AVX);
    avx2_usable = avx2_hardware && avx_os_state;
    fma_usable = fma_hardware && avx_os_state;

    int ext[4]{};
    __cpuid(ext, static_cast<int>(0x80000000u));
    if (static_cast<uint32_t>(ext[0]) < 0x80000004u) return L"unknown";
    std::array<int, 12> brand_regs{};
    __cpuid(reinterpret_cast<int*>(brand_regs.data()), static_cast<int>(0x80000002u));
    __cpuid(reinterpret_cast<int*>(brand_regs.data() + 4), static_cast<int>(0x80000003u));
    __cpuid(reinterpret_cast<int*>(brand_regs.data() + 8), static_cast<int>(0x80000004u));
    char brand[49]{};
    std::memcpy(brand, brand_regs.data(), 48);
    return token(std::wstring(brand, brand + std::strlen(brand)));
}

void append_cpu_inventory(std::vector<std::wstring>& lines) {
    uint32_t family = 0, model = 0, stepping = 0;
    bool avx2 = false, fma = false, sse42 = false, bmi2 = false, sha = false;
    bool avx2_usable = false, fma_usable = false;
    std::wstring vendor;
    const auto brand = cpu_brand(family, model, stepping, vendor, avx2, fma,
                                 sse42, bmi2, sha, avx2_usable, fma_usable);

    SYSTEM_INFO system_info{};
    GetNativeSystemInfo(&system_info);
    std::vector<std::byte> cores;
    size_t physical_cores = 0;
    size_t logical_processors = 0;
    std::map<BYTE, size_t> efficiency_classes;
    if (query_topology(cores, RelationProcessorCore)) {
        size_t offset = 0;
        while (offset + sizeof(DWORD) * 2 <= cores.size()) {
            const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(cores.data() + offset);
            if (info->Size == 0 || offset + info->Size > cores.size()) break;
            if (info->Relationship == RelationProcessorCore) {
                ++physical_cores;
                ++efficiency_classes[info->Processor.EfficiencyClass];
                for (WORD i = 0; i < info->Processor.GroupCount; ++i) {
                    logical_processors += static_cast<size_t>(std::popcount(
                        static_cast<ULONG_PTR>(info->Processor.GroupMask[i].Mask)));
                }
            }
            offset += info->Size;
        }
    }

    wchar_t line[1024]{};
    swprintf_s(line,
        L"event=hardware_cpu vendor=%s model=%s family=%u model_id=%u stepping=%u physical_cores=%zu logical_processors=%zu os_logical_processors=%u topology_source=GetLogicalProcessorInformationEx",
        vendor.c_str(), brand.c_str(), family, model, stepping,
        physical_cores, logical_processors, system_info.dwNumberOfProcessors);
    lines.emplace_back(line);

    std::wstring topology = L"event=hardware_cpu_efficiency_classes source=Windows_efficiency_class higher_value_means_higher_performance=";
    topology += L"1";
    if (efficiency_classes.size() > 1) {
        const auto low = efficiency_classes.begin();
        const auto high = std::prev(efficiency_classes.end());
        wchar_t summary[128]{};
        swprintf_s(summary, L" highest_efficiency_class_cores=%zu highest_performance_class_cores=%zu",
                   low->second, high->second);
        topology += summary;
    }
    for (const auto& [efficiency_class, count] : efficiency_classes) {
        wchar_t field[64]{};
        swprintf_s(field, L" class_%u_cores=%zu", efficiency_class, count);
        topology += field;
    }
    lines.push_back(std::move(topology));

    std::vector<std::byte> caches;
    using CacheKey = std::tuple<BYTE, BYTE, DWORD, WORD, ULONG_PTR>;
    std::map<CacheKey, size_t> caches_seen;
    if (query_topology(caches, RelationCache)) {
        size_t offset = 0;
        while (offset + sizeof(DWORD) * 2 <= caches.size()) {
            const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(caches.data() + offset);
            if (info->Size == 0 || offset + info->Size > caches.size()) break;
            if (info->Relationship == RelationCache) {
                for (WORD group = 0; group < info->Cache.GroupCount; ++group) {
                    const auto& affinity = info->Cache.GroupMasks[group];
                    const CacheKey key{info->Cache.Level,
                        static_cast<BYTE>(info->Cache.Type), info->Cache.CacheSize,
                        affinity.Group, affinity.Mask};
                    caches_seen.try_emplace(key, static_cast<size_t>(std::popcount(affinity.Mask)));
                }
            }
            offset += info->Size;
        }
    }
    for (const auto& [key, sharers] : caches_seen) {
        wchar_t cache_line[160]{};
        swprintf_s(cache_line, L"event=hardware_cpu_cache level=%u type=%u size_kib=%u group=%u shared_logical_processors=%zu source=GetLogicalProcessorInformationEx",
                   std::get<0>(key), std::get<1>(key), std::get<2>(key) / 1024,
                   std::get<3>(key), sharers);
        lines.emplace_back(cache_line);
    }

    wchar_t isa_line[512]{};
    swprintf_s(isa_line,
        L"event=hardware_cpu_isa sse42_hardware=%u avx2_hardware=%u avx2_usable=%u fma_hardware=%u fma_usable=%u bmi2_hardware=%u sha_hardware=%u source=CPUID_and_OS_XSTATE",
        sse42, avx2, avx2_usable, fma, fma_usable, bmi2, sha);
    lines.emplace_back(isa_line);
}

void append_os_memory_power(std::vector<std::wstring>& lines) {
    OSVERSIONINFOEXW version{};
    version.dwOSVersionInfoSize = sizeof(version);
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto rtl_get_version = ntdll
        ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"))
        : nullptr;
    if (rtl_get_version && rtl_get_version(reinterpret_cast<PRTL_OSVERSIONINFOW>(&version)) == 0) {
        wchar_t line[256]{};
        swprintf_s(line, L"event=hardware_os major=%u minor=%u build=%u platform=%u product_type=%u source=RtlGetVersion",
                   version.dwMajorVersion, version.dwMinorVersion, version.dwBuildNumber,
                   version.dwPlatformId, version.wProductType);
        lines.emplace_back(line);
    } else {
        lines.emplace_back(L"event=hardware_os status=unavailable source=RtlGetVersion");
    }

    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (GlobalMemoryStatusEx(&memory)) {
        ULONGLONG installed_kb = 0;
        const BOOL installed_known = GetPhysicallyInstalledSystemMemory(&installed_kb);
        wchar_t line[256]{};
        swprintf_s(line, L"event=hardware_memory installed_mb=%llu installed_source=%s total_mb=%llu available_mb=%llu memory_load_pct=%lu source=GlobalMemoryStatusEx",
                   static_cast<unsigned long long>(installed_known ? installed_kb / 1024 : 0),
                   installed_known ? L"SMBIOS" : L"unavailable",
                   static_cast<unsigned long long>(memory.ullTotalPhys / (1024 * 1024)),
                   static_cast<unsigned long long>(memory.ullAvailPhys / (1024 * 1024)),
                   memory.dwMemoryLoad);
        lines.emplace_back(line);
    } else {
        lines.emplace_back(L"event=hardware_memory status=unavailable source=GlobalMemoryStatusEx");
    }

    SYSTEM_POWER_STATUS power{};
    if (GetSystemPowerStatus(&power)) {
        const wchar_t* ac = power.ACLineStatus == 1 ? L"AC" : power.ACLineStatus == 0 ? L"Battery" : L"unknown";
        const unsigned saver = power.SystemStatusFlag;
        wchar_t line[256]{};
        swprintf_s(line, L"event=hardware_power source=%s battery_pct=%u battery_flags=%u saver=%s battery_seconds=%lu",
                   ac, power.BatteryLifePercent, power.BatteryFlag,
                   saver ? L"on" : L"off", power.BatteryLifeTime);
        lines.emplace_back(line);
    } else {
        lines.emplace_back(L"event=hardware_power status=unavailable source=GetSystemPowerStatus");
    }
}

void append_display(std::vector<std::wstring>& lines) {
    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    LONG status = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count);
    if (status != ERROR_SUCCESS || path_count == 0) {
        lines.emplace_back(L"event=hardware_display status=unavailable source=QueryDisplayConfig");
        return;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(),
                                &mode_count, modes.data(), nullptr);
    if (status != ERROR_SUCCESS) {
        lines.emplace_back(L"event=hardware_display status=query_failed source=QueryDisplayConfig");
        return;
    }
    for (UINT32 i = 0; i < path_count; ++i) {
        const auto& path = paths[i];
        const UINT32 idx = path.targetInfo.modeInfoIdx;
        if (idx >= mode_count || modes[idx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) continue;
        const auto& signal = modes[idx].targetMode.targetVideoSignalInfo;
        const auto numerator = signal.vSyncFreq.Numerator;
        const auto denominator = signal.vSyncFreq.Denominator;
        wchar_t line[256]{};
        const uint64_t refresh_millihz = denominator
            ? (static_cast<uint64_t>(numerator) * 1000u) / denominator : 0;
        swprintf_s(line, L"event=hardware_display active=1 width=%u height=%u refresh_num=%u refresh_den=%u refresh_hz_milli=%llu source=QueryDisplayConfig",
                   signal.activeSize.cx, signal.activeSize.cy, numerator, denominator,
                   static_cast<unsigned long long>(refresh_millihz));
        lines.emplace_back(line);
    }
}

void append_graphics(std::vector<std::wstring>& lines, ID3D11Device* device) {
    if (!device) {
        lines.emplace_back(L"event=hardware_dxgi status=no_active_device");
        return;
    }
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
    HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&dxgi_device));
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    if (SUCCEEDED(hr) && dxgi_device) hr = dxgi_device->GetAdapter(&adapter);
    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(hr) && adapter) hr = adapter->GetDesc(&desc);
    if (FAILED(hr)) {
        wchar_t line[128]{};
        swprintf_s(line, L"event=hardware_dxgi status=query_failed hresult=%s", hex32(static_cast<uint32_t>(hr)).c_str());
        lines.emplace_back(line);
        return;
    }
    const auto feature_level = device->GetFeatureLevel();
    wchar_t line[768]{};
    swprintf_s(line,
        L"event=hardware_dxgi adapter=%s vendor_id=%04X device_id=%04X subsystem_id=%08X revision=%u luid_high=%08X luid_low=%08X feature_level=%x source=active_D3D11_device",
        token(desc.Description).c_str(), desc.VendorId, desc.DeviceId, desc.SubSysId,
        desc.Revision, static_cast<uint32_t>(desc.AdapterLuid.HighPart), desc.AdapterLuid.LowPart,
        static_cast<unsigned>(feature_level));
    lines.emplace_back(line);

    D3DKMT_OPENADAPTERFROMLUID open_adapter{};
    open_adapter.AdapterLuid = desc.AdapterLuid;
    const NTSTATUS open_status = D3DKMTOpenAdapterFromLuid(&open_adapter);
    if (open_status >= 0) {
        D3DKMT_DRIVERVERSION wddm{};
        D3DKMT_QUERYADAPTERINFO query{};
        query.hAdapter = open_adapter.hAdapter;
        query.Type = KMTQAITYPE_DRIVERVERSION;
        query.pPrivateDriverData = &wddm;
        query.PrivateDriverDataSize = sizeof(wddm);
        const NTSTATUS wddm_status = D3DKMTQueryAdapterInfo(&query);

        D3DKMT_UMD_DRIVER_VERSION umd{};
        query.Type = KMTQAITYPE_UMD_DRIVER_VERSION;
        query.pPrivateDriverData = &umd;
        query.PrivateDriverDataSize = sizeof(umd);
        const NTSTATUS umd_status = D3DKMTQueryAdapterInfo(&query);

        const uint16_t umd_major = static_cast<uint16_t>(umd.DriverVersion.HighPart >> 16);
        const uint16_t umd_minor = static_cast<uint16_t>(umd.DriverVersion.HighPart & 0xFFFF);
        const uint16_t umd_build = static_cast<uint16_t>(umd.DriverVersion.LowPart >> 16);
        const uint16_t umd_revision = static_cast<uint16_t>(umd.DriverVersion.LowPart & 0xFFFF);
        wchar_t version_line[320]{};
        swprintf_s(version_line,
            L"event=hardware_dxgi_driver wddm_model=%s wddm_raw=%u umd_driver_version=%u.%u.%u.%u umd_driver_version_raw_high=%08X umd_driver_version_raw_low=%08X source=D3DKMTQueryAdapterInfo",
            wddm_status >= 0 ? (wddm == KMT_DRIVERVERSION_WDDM_3_2 ? L"3.2" :
                wddm == KMT_DRIVERVERSION_WDDM_3_1 ? L"3.1" :
                wddm == KMT_DRIVERVERSION_WDDM_3_0 ? L"3.0" :
                wddm == KMT_DRIVERVERSION_WDDM_2_9 ? L"2.9" :
                wddm == KMT_DRIVERVERSION_WDDM_2_8 ? L"2.8" :
                wddm == KMT_DRIVERVERSION_WDDM_2_7 ? L"2.7" : L"older_or_unmapped") : L"unavailable",
            wddm_status >= 0 ? static_cast<unsigned>(wddm) : 0u,
            umd_status >= 0 ? umd_major : 0u,
            umd_status >= 0 ? umd_minor : 0u,
            umd_status >= 0 ? umd_build : 0u,
            umd_status >= 0 ? umd_revision : 0u,
            umd_status >= 0 ? static_cast<uint32_t>(umd.DriverVersion.HighPart) : 0u,
            umd_status >= 0 ? umd.DriverVersion.LowPart : 0u);
        lines.emplace_back(version_line);

        D3DKMT_CLOSEADAPTER close_adapter{};
        close_adapter.hAdapter = open_adapter.hAdapter;
        D3DKMTCloseAdapter(&close_adapter);
    } else {
        wchar_t driver_line[160]{};
        swprintf_s(driver_line, L"event=hardware_dxgi_driver status=open_adapter_failed ntstatus=0x%08X",
                   static_cast<uint32_t>(open_status));
        lines.emplace_back(driver_line);
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
    if (SUCCEEDED(adapter.As(&adapter3)) && adapter3) {
        for (const auto segment : {DXGI_MEMORY_SEGMENT_GROUP_LOCAL, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL}) {
            DXGI_QUERY_VIDEO_MEMORY_INFO info{};
            if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, segment, &info))) {
                wchar_t memory_line[256]{};
                swprintf_s(memory_line,
                    L"event=hardware_dxgi_memory segment=%s budget_mb=%llu current_usage_mb=%llu available_for_reservation_mb=%llu source=QueryVideoMemoryInfo",
                    segment == DXGI_MEMORY_SEGMENT_GROUP_LOCAL ? L"local" : L"non_local",
                    static_cast<unsigned long long>(info.Budget / (1024 * 1024)),
                    static_cast<unsigned long long>(info.CurrentUsage / (1024 * 1024)),
                    static_cast<unsigned long long>(info.AvailableForReservation / (1024 * 1024)));
                lines.emplace_back(memory_line);
            }
        }
    } else {
        lines.emplace_back(L"event=hardware_dxgi_memory status=IDXGIAdapter3_unavailable");
    }
}

} // namespace

std::vector<std::wstring> HardwareInventory::collect(ID3D11Device* active_device) {
    std::vector<std::wstring> lines;
    append_os_memory_power(lines);
    append_cpu_inventory(lines);
    append_display(lines);
    append_graphics(lines, active_device);
    return lines;
}

} // namespace sr
