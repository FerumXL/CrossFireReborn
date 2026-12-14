#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "cfr/common/Types.h"
#include "cfr/hardware/GpuInfo.h"

namespace cfr {

struct VulkanProbedDevice {
    std::string deviceName;
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    std::optional<AdapterLuid> luid;
    VulkanDeviceCaps caps;
};

struct VulkanProbeResult {
    bool runtimeLoaded = false;
    std::string loaderApiVersion;
    std::string errorMessage;
    std::vector<VulkanProbedDevice> devices;
    MultiGpuCapabilities multiGpu;
};

class VulkanProbe {
public:
    VulkanProbe() = default;
    ~VulkanProbe() = default;

    // Dynamically loads vulkan-1.dll, probes physical devices, memory heaps,
    // queue families, extensions, and VK_KHR_device_group without crashing if Vulkan is missing.
    VulkanProbeResult probe() const;
};

} // namespace cfr
