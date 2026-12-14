#include "cfr/hardware/HardwareManager.h"
#include "cfr/hardware/VulkanProbe.h"
#include "cfr/common/Logger.h"

#include <windows.h>
#include <dxgi1_6.h>
#include <d3d12.h>
#include <setupapi.h>
#include <devpropdef.h>
#include <devguid.h>
#include <cfgmgr32.h>

#include "cfr/common/ComPtr.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <sstream>

namespace cfr {

namespace {

// Standard Windows DEVPKEY definitions (avoids INITGUID / MinGW vs MSVC link conflicts)
constexpr DEVPROPKEY kDevPkeyDriverVersion = {
    {0xa8b865dd, 0x2e3d, 0x4094, {0xad, 0x97, 0xe5, 0x93, 0xa7, 0x0c, 0x75, 0xd6}}, 3};
constexpr DEVPROPKEY kDevPkeyBusNumber = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 23};
constexpr DEVPROPKEY kDevPkeyAddress = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 30};
constexpr DEVPROPKEY kDevPkeyPciCurrentLinkSpeed = {
    {0x3ab22e31, 0x8264, 0x4b4e, {0x9a, 0xf5, 0xa8, 0xd2, 0xd8, 0xe3, 0x3e, 0x62}}, 9};
constexpr DEVPROPKEY kDevPkeyPciCurrentLinkWidth = {
    {0x3ab22e31, 0x8264, 0x4b4e, {0x9a, 0xf5, 0xa8, 0xd2, 0xd8, 0xe3, 0x3e, 0x62}}, 10};
constexpr DEVPROPKEY kDevPkeyPciMaxLinkSpeed = {
    {0x3ab22e31, 0x8264, 0x4b4e, {0x9a, 0xf5, 0xa8, 0xd2, 0xd8, 0xe3, 0x3e, 0x62}}, 11};
constexpr DEVPROPKEY kDevPkeyPciMaxLinkWidth = {
    {0x3ab22e31, 0x8264, 0x4b4e, {0x9a, 0xf5, 0xa8, 0xd2, 0xd8, 0xe3, 0x3e, 0x62}}, 12};
constexpr GUID kGuidDevClassDisplay = {
    0x4d36e968, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::string toLowerCopy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

GpuVendor vendorFromId(uint32_t vendorId) {
    switch (vendorId) {
        case 0x1002: return GpuVendor::AMD;
        case 0x10DE: return GpuVendor::NVIDIA;
        case 0x8086: return GpuVendor::Intel;
        case 0x1414: return GpuVendor::Microsoft;
        default: return GpuVendor::Unknown;
    }
}

struct SetupApiGpuRecord {
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    uint32_t subSysId = 0;
    uint32_t revision = 0;
    std::string driverVersion;
    PcieInfo pcie;
};

bool parseHexAfterTag(const std::string& upperStr, const char* tag, uint32_t& outVal) {
    auto pos = upperStr.find(tag);
    if (pos == std::string::npos) return false;
    pos += std::strlen(tag);
    char* endPtr = nullptr;
    unsigned long val = std::strtoul(upperStr.c_str() + pos, &endPtr, 16);
    if (endPtr == upperStr.c_str() + pos) return false;
    outVal = static_cast<uint32_t>(val);
    return true;
}

std::optional<uint32_t> readDevPropUint32(HDEVINFO devInfo, SP_DEVINFO_DATA* devData, const DEVPROPKEY& key) {
    DEVPROPTYPE propType = 0;
    uint32_t val = 0;
    DWORD requiredSize = 0;
    if (SetupDiGetDevicePropertyW(devInfo, devData, &key, &propType,
                                  reinterpret_cast<PBYTE>(&val), sizeof(val), &requiredSize, 0)) {
        if (propType == DEVPROP_TYPE_UINT32 || propType == DEVPROP_TYPE_INT32) {
            return val;
        }
    }
    return std::nullopt;
}

std::string readDevPropString(HDEVINFO devInfo, SP_DEVINFO_DATA* devData, const DEVPROPKEY& key) {
    DEVPROPTYPE propType = 0;
    DWORD requiredSize = 0;
    SetupDiGetDevicePropertyW(devInfo, devData, &key, &propType, nullptr, 0, &requiredSize, 0);
    if (requiredSize == 0 || propType != DEVPROP_TYPE_STRING) return {};
    std::wstring buf(requiredSize / sizeof(wchar_t), L'\0');
    if (SetupDiGetDevicePropertyW(devInfo, devData, &key, &propType,
                                  reinterpret_cast<PBYTE>(buf.data()), requiredSize, nullptr, 0)) {
        while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
        return wideToUtf8(buf);
    }
    return {};
}

std::vector<SetupApiGpuRecord> enumerateDisplayDevicesSetupApi() {
    std::vector<SetupApiGpuRecord> records;
    HDEVINFO devInfo = SetupDiGetClassDevsW(&kGuidDevClassDisplay, nullptr, nullptr, DIGCF_PRESENT);
    if (devInfo == INVALID_HANDLE_VALUE) {
        return records;
    }

    SP_DEVINFO_DATA devData{};
    devData.cbSize = sizeof(SP_DEVINFO_DATA);

    for (DWORD i = 0; SetupDiEnumDeviceInfo(devInfo, i, &devData); ++i) {
        wchar_t instanceIdBuf[512]{};
        if (!SetupDiGetDeviceInstanceIdW(devInfo, &devData, instanceIdBuf, 512, nullptr)) {
            continue;
        }

        std::string instanceId = wideToUtf8(instanceIdBuf);
        std::string upper = instanceId;
        std::transform(upper.begin(), upper.end(), upper.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });

        SetupApiGpuRecord rec;
        rec.pcie.pnpDeviceId = instanceId;
        parseHexAfterTag(upper, "VEN_", rec.vendorId);
        parseHexAfterTag(upper, "DEV_", rec.deviceId);
        parseHexAfterTag(upper, "SUBSYS_", rec.subSysId);
        parseHexAfterTag(upper, "REV_", rec.revision);

        rec.driverVersion = readDevPropString(devInfo, &devData, kDevPkeyDriverVersion);

        // Bus / Device / Function
        rec.pcie.bus = readDevPropUint32(devInfo, &devData, kDevPkeyBusNumber);
        if (auto addr = readDevPropUint32(devInfo, &devData, kDevPkeyAddress)) {
            rec.pcie.device = (*addr >> 16) & 0xFFFF;
            rec.pcie.function = *addr & 0xFFFF;
        }

        // PCIe Link Width / Speed (available on Windows 10 for PCI Express endpoints)
        rec.pcie.currentLinkSpeedGen = readDevPropUint32(devInfo, &devData, kDevPkeyPciCurrentLinkSpeed);
        rec.pcie.currentLinkWidth = readDevPropUint32(devInfo, &devData, kDevPkeyPciCurrentLinkWidth);
        rec.pcie.maxLinkSpeedGen = readDevPropUint32(devInfo, &devData, kDevPkeyPciMaxLinkSpeed);
        rec.pcie.maxLinkWidth = readDevPropUint32(devInfo, &devData, kDevPkeyPciMaxLinkWidth);

        records.push_back(std::move(rec));
    }

    SetupDiDestroyDeviceInfoList(devInfo);
    return records;
}

// Number of nodes of the adapter as a DX12 device (2 when the AMD driver links two cards with CrossFire).
uint32_t queryD3D12NodeCount(IDXGIAdapter1* adapter) {
    HMODULE h = LoadLibraryW(L"d3d12.dll");
    if (!h || !adapter) return 1;
    auto create = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(h, "D3D12CreateDevice"));
    if (!create) return 1;
    ID3D12Device* dev = nullptr;
    if (FAILED(create(adapter, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&dev))) || !dev) return 1;
    const uint32_t n = dev->GetNodeCount();
    dev->Release();
    return n >= 1 ? n : 1;
}

bool checkD3D12DllPresent() {
    HMODULE mod = LoadLibraryW(L"d3d12.dll");
    if (mod) {
        FreeLibrary(mod);
        return true;
    }
    return false;
}

} // namespace

HardwareManager::HardwareManager() = default;

HardwareManager::~HardwareManager() {
    if (dxgiFactory_) {
        static_cast<IDXGIFactory4*>(dxgiFactory_)->Release();
        dxgiFactory_ = nullptr;
    }
}

std::string HardwareManager::classifyArchitecture(uint32_t vendorId, uint32_t deviceId, const std::string& name) {
    std::string lower = toLowerCopy(name);

    if (vendorId == 0x1002) { // AMD
        // Explicit GCN 1.0 (Southern Islands / Pitcairn / Curacao / Tahiti / Cape Verde / Oland)
        switch (deviceId) {
            case 0x6810: // Radeon R9 270X / Curacao XT
            case 0x6811: // Radeon R9 270 / R7 370 / Curacao PRO
            case 0x6818: // HD 7870 / Pitcairn XT
            case 0x6819: // HD 7850 / Pitcairn PRO
                return "GCN 1.0 (Pitcairn/Curacao)";
            case 0x6798:
            case 0x679A:
            case 0x679E:
                return "GCN 1.0 (Tahiti)";
            case 0x6820: case 0x6821: case 0x682B: case 0x683D: case 0x683F:
                return "GCN 1.0 (Cape Verde)";
            case 0x6610: case 0x6611: case 0x6613:
                return "GCN 1.0 (Oland)";
            // GCN 2.0 (Hawaii / Bonaire)
            case 0x67B0: case 0x67B1: case 0x67B9:
                return "GCN 2.0 (Hawaii)";
            case 0x6658: case 0x665C: case 0x665D:
                return "GCN 2.0 (Bonaire)";
            // GCN 3.0 (Tonga / Fiji)
            case 0x6938: case 0x6939:
                return "GCN 3.0 (Tonga)";
            case 0x7300:
                return "GCN 3.0 (Fiji)";
            // GCN 4.0 (Polaris)
            case 0x67DF: case 0x67EF: case 0x67FF: case 0x699F:
                return "GCN 4.0 (Polaris)";
            // GCN 5.0 (Vega)
            case 0x687F: case 0x66AF:
                return "GCN 5.0 (Vega)";
            default:
                break;
        }
        if (lower.find("r9 270") != std::string::npos || lower.find("r7 370") != std::string::npos ||
            lower.find("hd 78") != std::string::npos || lower.find("hd 79") != std::string::npos) {
            return "GCN 1.0";
        }
        if (lower.find("rx 5") != std::string::npos && lower.find("rx 5000") == std::string::npos &&
            lower.find("rx 5500") == std::string::npos && lower.find("rx 5600") == std::string::npos &&
            lower.find("rx 5700") == std::string::npos) {
            return "GCN 4.0 (Polaris)";
        }
        if (lower.find("rx 5") != std::string::npos) return "RDNA 1";
        if (lower.find("rx 6") != std::string::npos) return "RDNA 2";
        if (lower.find("rx 7") != std::string::npos) return "RDNA 3";
        if (lower.find("rx 9") != std::string::npos) return "RDNA 4";
    } else if (vendorId == 0x10DE) { // NVIDIA
        if (lower.find("gtx 10") != std::string::npos || lower.find("gt 10") != std::string::npos ||
            lower.find("titan x") != std::string::npos) return "Pascal";
        if (lower.find("gtx 16") != std::string::npos || lower.find("rtx 20") != std::string::npos) return "Turing";
        if (lower.find("rtx 30") != std::string::npos) return "Ampere";
        if (lower.find("rtx 40") != std::string::npos) return "Ada Lovelace";
        if (lower.find("rtx 50") != std::string::npos) return "Blackwell";
        if (lower.find("gtx 9") != std::string::npos) return "Maxwell";
    } else if (vendorId == 0x8086) { // Intel
        if (lower.find("hd graphics 6") != std::string::npos || lower.find("uhd graphics 6") != std::string::npos)
            return "Gen9.5 (Kaby/Coffee Lake)";
        if (lower.find("hd graphics 5") != std::string::npos)
            return "Gen9 (Skylake)";
        if (lower.find("iris xe") != std::string::npos || lower.find("uhd graphics 7") != std::string::npos)
            return "Xe-LP (Gen12)";
        if (lower.find("arc") != std::string::npos)
            return "Xe-HPG (Arc)";
    }

    char buf[48];
    std::snprintf(buf, sizeof(buf), "Недоступно (0x%04X)", deviceId);
    return std::string(buf);
}

std::string HardwareManager::classifyMemoryType(uint32_t vendorId, uint32_t deviceId, const std::string& name) {
    std::string lower = toLowerCopy(name);
    if (vendorId == 0x1002) {
        if (deviceId == 0x6810 || deviceId == 0x6811 || deviceId == 0x6818 || deviceId == 0x6819 ||
            lower.find("r9 270") != std::string::npos || lower.find("rx 4") != std::string::npos ||
            lower.find("rx 5") != std::string::npos) {
            return "GDDR5";
        }
    } else if (vendorId == 0x10DE) {
        if (lower.find("gtx 1060") != std::string::npos || lower.find("gtx 1070") != std::string::npos ||
            lower.find("gtx 1050") != std::string::npos) {
            return "GDDR5";
        }
        if (lower.find("gtx 1080") != std::string::npos) return "GDDR5X";
        if (lower.find("rtx 20") != std::string::npos || lower.find("rtx 30") != std::string::npos ||
            lower.find("rtx 40") != std::string::npos) return "GDDR6";
    } else if (vendorId == 0x8086) {
        if (lower.find("hd graphics") != std::string::npos || lower.find("uhd graphics") != std::string::npos) {
            return "Shared System RAM";
        }
    }
    return "Недоступно";
}

bool HardwareManager::refresh() {
    std::lock_guard<std::mutex> lock(mutex_);

    if (dxgiFactory_) {
        static_cast<IDXGIFactory4*>(dxgiFactory_)->Release();
        dxgiFactory_ = nullptr;
    }

    ComPtr<IDXGIFactory4> factory;
    HRESULT hr = CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), factory.putVoid());
    if (FAILED(hr)) {
        Logger::error("HardwareManager", "CreateDXGIFactory2 failed: HRESULT=0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    // Keep factory for IsCurrent() topology/hotplug checks
    dxgiFactory_ = factory.get();
    factory->AddRef();

    std::vector<GpuInfo> discovered;
    bool d3d12DllAvailable = checkD3D12DllPresent();

    for (UINT idx = 0;; ++idx) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(idx, adapter.put()) == DXGI_ERROR_NOT_FOUND) {
            break;
        }

        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc))) {
            continue;
        }

        const bool isSoftware = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
        if (isSoftware) {
            // Skip Microsoft Basic Render Driver for hardware GPU list
            continue;
        }

        GpuInfo gpu;
        gpu.id = static_cast<GpuId>(discovered.size());
        gpu.dxgiAdapterIndex = idx;
        gpu.luid.lowPart = desc.AdapterLuid.LowPart;
        gpu.luid.highPart = desc.AdapterLuid.HighPart;

        gpu.name = wideToUtf8(desc.Description);
        gpu.vendorId = desc.VendorId;
        gpu.deviceId = desc.DeviceId;
        gpu.subSysId = desc.SubSysId;
        gpu.revision = desc.Revision;
        gpu.vendor = vendorFromId(desc.VendorId);
        gpu.vendorName = toString(gpu.vendor);
        gpu.dedicatedVramBytes = static_cast<uint64_t>(desc.DedicatedVideoMemory);
        gpu.sharedSystemMemoryBytes = static_cast<uint64_t>(desc.SharedSystemMemory);
        gpu.isSoftwareAdapter = false;
        gpu.isIntegrated = (gpu.vendor == GpuVendor::Intel && gpu.dedicatedVramBytes <= 512ULL * 1024 * 1024);
        gpu.architecture = classifyArchitecture(gpu.vendorId, gpu.deviceId, gpu.name);
        gpu.memoryType = classifyMemoryType(gpu.vendorId, gpu.deviceId, gpu.name);
        gpu.driverVersion = "Недоступно";
        gpu.supportsDirectX12 = d3d12DllAvailable;
        gpu.state = DeviceState::Active;

        // Count attached displays on this adapter
        uint32_t outputCount = 0;
        for (UINT outIdx = 0;; ++outIdx) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(outIdx, output.put()) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            ++outputCount;
        }
        gpu.attachedDisplayCount = outputCount;
        gpu.hasAttachedDisplay = (outputCount > 0);

        // GCN 1.0 hardware-specific engineering note
        if (gpu.vendor == GpuVendor::AMD && gpu.architecture.find("GCN 1.0") != std::string::npos) {
            gpu.notes = "AMD GCN 1.0 (Legacy Adrenalin 21.5.2/22.6.1, Vulkan <= 1.2, сенсоры через ADL2)";
        }

        // CrossFire linked adapter: one DXGI adapter, several nodes -> one GPU entry per node
        const uint32_t nodeCount = d3d12DllAvailable ? queryD3D12NodeCount(adapter.get()) : 1;
        gpu.linkedNodeCount = nodeCount;
        GpuInfo base = gpu;
        discovered.push_back(std::move(gpu));
        for (uint32_t node = 1; node < nodeCount; ++node) {
            GpuInfo extra = base;
            extra.id = static_cast<GpuId>(discovered.size());
            extra.dxgiNodeIndex = node;
            extra.attachedDisplayCount = 0;
            extra.hasAttachedDisplay = false;
            extra.notes = "Узел " + std::to_string(node) + " связанного адаптера CrossFire (DXGI показывает обе карты одним адаптером)";
            discovered.push_back(std::move(extra));
        }
    }

    enrichPcieAndDriverInfo(discovered);
    enrichVulkanInfo(discovered);

    gpus_ = std::move(discovered);
    multiGpuCaps_.dxgiMultiAdapterDetected = (gpus_.size() >= 2);
    multiGpuCaps_.d3d12Available = d3d12DllAvailable;

    assignDefaultRoles();

    Logger::info("HardwareManager", "Discovered {} hardware GPU(s); DXGI Multi-Adapter={}",
        gpus_.size(), multiGpuCaps_.dxgiMultiAdapterDetected ? "true" : "false");
    for (const auto& g : gpus_) {
        Logger::info("HardwareManager",
            "  GPU {} [{}]: {} | {} | VRAM {:.2f} GB | Displays={} | Vulkan={} | LUID={} | Node={}/{}",
            g.id, toString(g.role), g.name, g.architecture,
            static_cast<double>(g.dedicatedVramBytes) / (1024.0 * 1024.0 * 1024.0),
            g.attachedDisplayCount,
            g.vulkan.supported ? g.vulkan.apiVersion : "N/A",
            g.luid.toHexString(), g.dxgiNodeIndex, g.linkedNodeCount);
    }

    return true;
}

bool HardwareManager::hasTopologyChanged() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!dxgiFactory_) return true;
    return static_cast<IDXGIFactory4*>(dxgiFactory_)->IsCurrent() == FALSE;
}

void HardwareManager::enrichPcieAndDriverInfo(std::vector<GpuInfo>& gpus) {
    auto records = enumerateDisplayDevicesSetupApi();
    std::vector<bool> used(records.size(), false);

    for (auto& gpu : gpus) {
        // First pass: exact match on Vendor + Device + SubSys + Rev
        int matchIdx = -1;
        for (size_t i = 0; i < records.size(); ++i) {
            if (used[i]) continue;
            if (records[i].vendorId == gpu.vendorId &&
                records[i].deviceId == gpu.deviceId &&
                records[i].subSysId == gpu.subSysId &&
                records[i].revision == gpu.revision) {
                matchIdx = static_cast<int>(i);
                break;
            }
        }
        // Second pass: Vendor + Device (handles identical dual R9 270X cards cleanly!)
        if (matchIdx < 0) {
            for (size_t i = 0; i < records.size(); ++i) {
                if (used[i]) continue;
                if (records[i].vendorId == gpu.vendorId && records[i].deviceId == gpu.deviceId) {
                    matchIdx = static_cast<int>(i);
                    break;
                }
            }
        }

        if (matchIdx >= 0) {
            used[static_cast<size_t>(matchIdx)] = true;
            gpu.pcie = records[static_cast<size_t>(matchIdx)].pcie;
            if (!records[static_cast<size_t>(matchIdx)].driverVersion.empty()) {
                gpu.driverVersion = records[static_cast<size_t>(matchIdx)].driverVersion;
            }
        }
    }
}

void HardwareManager::enrichVulkanInfo(std::vector<GpuInfo>& gpus) {
    VulkanProbe probe;
    auto vkResult = probe.probe();
    multiGpuCaps_ = vkResult.multiGpu;

    std::vector<bool> used(vkResult.devices.size(), false);

    for (auto& gpu : gpus) {
        int matchIdx = -1;
        // Exact LUID match (essential when two identical R9 270X GPUs are installed!)
        for (size_t i = 0; i < vkResult.devices.size(); ++i) {
            if (used[i]) continue;
            if (vkResult.devices[i].luid.has_value() && *vkResult.devices[i].luid == gpu.luid) {
                matchIdx = static_cast<int>(i);
                break;
            }
        }
        // Fallback match on VendorId + DeviceId (for Vulkan 1.0 drivers without IDProperties)
        if (matchIdx < 0) {
            for (size_t i = 0; i < vkResult.devices.size(); ++i) {
                if (used[i]) continue;
                if (vkResult.devices[i].vendorId == gpu.vendorId &&
                    vkResult.devices[i].deviceId == gpu.deviceId) {
                    matchIdx = static_cast<int>(i);
                    break;
                }
            }
        }

        if (matchIdx >= 0) {
            used[static_cast<size_t>(matchIdx)] = true;
            gpu.vulkan = vkResult.devices[static_cast<size_t>(matchIdx)].caps;
            if (gpu.vulkan.deviceType == "Integrated GPU") {
                gpu.isIntegrated = true;
            } else if (gpu.vulkan.deviceType == "Discrete GPU") {
                gpu.isIntegrated = false;
            }
        }
    }
}

void HardwareManager::assignDefaultRoles() {
    if (gpus_.empty()) return;

    for (auto& g : gpus_) {
        g.role = GpuRole::Auxiliary;
    }

    // Check if user previously set explicit LUID overrides
    int primaryIdx = -1;
    int secondaryIdx = -1;

    if (preferredPrimaryLuid_) {
        for (size_t i = 0; i < gpus_.size(); ++i) {
            if (gpus_[i].luid == *preferredPrimaryLuid_) {
                primaryIdx = static_cast<int>(i);
                break;
            }
        }
    }

    if (primaryIdx < 0) {
        // Heuristic: prefer discrete GPU with attached display, then discrete with highest VRAM, else index 0
        int bestScore = -1;
        for (size_t i = 0; i < gpus_.size(); ++i) {
            int score = 0;
            if (!gpus_[i].isIntegrated) score += 100;
            if (gpus_[i].hasAttachedDisplay) score += 50;
            if (gpus_[i].vendor == GpuVendor::AMD) score += 10; // Target platform preference when tied
            if (score > bestScore) {
                bestScore = score;
                primaryIdx = static_cast<int>(i);
            }
        }
    }

    if (primaryIdx >= 0) {
        gpus_[static_cast<size_t>(primaryIdx)].role = GpuRole::Primary;
    }

    if (gpus_.size() >= 2) {
        if (preferredSecondaryLuid_) {
            for (size_t i = 0; i < gpus_.size(); ++i) {
                if (static_cast<int>(i) != primaryIdx && gpus_[i].luid == *preferredSecondaryLuid_) {
                    secondaryIdx = static_cast<int>(i);
                    break;
                }
            }
        }

        if (secondaryIdx < 0) {
            // Prefer matching discrete GPU (e.g. second R9 270X), else highest VRAM remaining GPU
            int bestScore = -1;
            for (size_t i = 0; i < gpus_.size(); ++i) {
                if (static_cast<int>(i) == primaryIdx) continue;
                int score = 0;
                if (!gpus_[i].isIntegrated) score += 100;
                if (primaryIdx >= 0 && gpus_[i].vendor == gpus_[static_cast<size_t>(primaryIdx)].vendor) score += 40;
                if (gpus_[i].dedicatedVramBytes > 0) score += 10;
                if (score > bestScore) {
                    bestScore = score;
                    secondaryIdx = static_cast<int>(i);
                }
            }
        }

        if (secondaryIdx >= 0) {
            gpus_[static_cast<size_t>(secondaryIdx)].role = GpuRole::Secondary;
        }
    }

    // Normalize ordering so Primary is always GPU 0 and Secondary is always GPU 1
    std::stable_sort(gpus_.begin(), gpus_.end(), [](const GpuInfo& a, const GpuInfo& b) {
        auto rank = [](GpuRole r) {
            switch (r) {
                case GpuRole::Primary: return 0;
                case GpuRole::Secondary: return 1;
                case GpuRole::Auxiliary: return 2;
                default: return 3;
            }
        };
        return rank(a.role) < rank(b.role);
    });
    for (size_t i = 0; i < gpus_.size(); ++i) {
        gpus_[i].id = static_cast<GpuId>(i);
    }
}

std::vector<GpuInfo> HardwareManager::getGpus() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return gpus_;
}

std::optional<GpuInfo> HardwareManager::getGpu(GpuId id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& g : gpus_) {
        if (g.id == id) return g;
    }
    return std::nullopt;
}

std::optional<GpuInfo> HardwareManager::getPrimaryGpu() const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& g : gpus_) {
        if (g.role == GpuRole::Primary) return g;
    }
    return std::nullopt;
}

std::optional<GpuInfo> HardwareManager::getSecondaryGpu() const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& g : gpus_) {
        if (g.role == GpuRole::Secondary) return g;
    }
    return std::nullopt;
}

MultiGpuCapabilities HardwareManager::getMultiGpuCapabilities() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return multiGpuCaps_;
}

bool HardwareManager::setGpuRoles(GpuId primaryId, std::optional<GpuId> secondaryId) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto findById = [&](GpuId id) -> GpuInfo* {
        for (auto& g : gpus_) {
            if (g.id == id) return &g;
        }
        return nullptr;
    };

    GpuInfo* primary = findById(primaryId);
    if (!primary) return false;
    if (secondaryId && *secondaryId == primaryId) return false;

    GpuInfo* secondary = secondaryId ? findById(*secondaryId) : nullptr;

    for (auto& g : gpus_) {
        g.role = GpuRole::Auxiliary;
    }
    primary->role = GpuRole::Primary;
    preferredPrimaryLuid_ = primary->luid;

    if (secondary) {
        secondary->role = GpuRole::Secondary;
        preferredSecondaryLuid_ = secondary->luid;
    } else {
        preferredSecondaryLuid_.reset();
    }

    Logger::info("HardwareManager", "Updated GPU roles: Primary=GPU {} ({}), Secondary={}",
        primary->id, primary->name,
        secondary ? ("GPU " + std::to_string(secondary->id) + " (" + secondary->name + ")") : "None");
    return true;
}

} // namespace cfr
