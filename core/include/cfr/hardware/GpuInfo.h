#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "cfr/common/Types.h"

namespace cfr {

struct PcieInfo {
    std::optional<uint32_t> bus;
    std::optional<uint32_t> device;
    std::optional<uint32_t> function;
    std::optional<uint32_t> currentLinkWidth;
    std::optional<uint32_t> currentLinkSpeedGen;
    std::optional<uint32_t> maxLinkWidth;
    std::optional<uint32_t> maxLinkSpeedGen;
    std::string pnpDeviceId;
};

struct VulkanMemoryHeapInfo {
    uint32_t heapIndex = 0;
    uint64_t sizeBytes = 0;
    bool deviceLocal = false;
    bool multiInstance = false;
};

struct VulkanDeviceCaps {
    bool supported = false;
    std::string apiVersion;
    uint32_t apiVersionRaw = 0;
    uint32_t driverVersionRaw = 0;
    std::string deviceType; // Discrete, Integrated, Virtual, CPU, Other
    bool hasGraphicsQueue = false;
    bool hasComputeQueue = false;
    bool hasDedicatedTransferQueue = false;
    uint32_t graphicsQueueCount = 0;
    uint32_t computeQueueCount = 0;
    uint32_t transferQueueCount = 0;
    bool supportsHostVisibleDeviceLocal = false;
    bool supportsHostCoherent = false;
    bool supportsExternalMemoryWin32 = false;
    bool supportsDeviceGroup = false;
    std::vector<VulkanMemoryHeapInfo> memoryHeaps;
    std::vector<std::string> keyExtensions;
};

struct MultiGpuCapabilities {
    bool vulkanRuntimeAvailable = false;
    uint32_t vulkanPhysicalDeviceCount = 0;
    uint32_t vulkanDeviceGroupCount = 0;
    bool hasMultiDeviceGroup = false;
    bool subsetAllocationSupported = false;
    bool p2pLikelyAvailable = false;
    std::string p2pStatusReason;
    bool dxgiMultiAdapterDetected = false;
    bool d3d12Available = false;
};

struct GpuInfo {
    GpuId id = kInvalidGpuId;
    uint32_t dxgiAdapterIndex = 0;
    // CrossFire linked adapter: the driver shows both cards as nodes of ONE DXGI adapter. Node 0 is the adapter itself,
    // nodes 1.. are listed as extra GPUs with the same LUID (dxgiNodeIndex = node number).
    uint32_t dxgiNodeIndex = 0;
    uint32_t linkedNodeCount = 1;
    AdapterLuid luid{};

    std::string name;
    GpuVendor vendor = GpuVendor::Unknown;
    std::string vendorName;
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    uint32_t subSysId = 0;
    uint32_t revision = 0;

    std::string architecture;
    std::string memoryType; // e.g., "GDDR5" when known, else "Недоступно"
    std::string driverVersion;

    uint64_t dedicatedVramBytes = 0;
    uint64_t sharedSystemMemoryBytes = 0;

    bool isIntegrated = false;
    bool isSoftwareAdapter = false;
    bool hasAttachedDisplay = false;
    uint32_t attachedDisplayCount = 0;

    GpuRole role = GpuRole::Unassigned;
    DeviceState state = DeviceState::Active;

    PcieInfo pcie;
    VulkanDeviceCaps vulkan;
    bool supportsDirectX12 = false;
    std::string notes;
};

} // namespace cfr
