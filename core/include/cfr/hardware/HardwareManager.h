#pragma once

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "cfr/common/Types.h"
#include "cfr/hardware/GpuInfo.h"

namespace cfr {

class HardwareManager {
public:
    HardwareManager();
    ~HardwareManager();

    // Enumerates all hardware GPUs via DXGI + Vulkan dynamic probe + SetupAPI PCIe info.
    bool refresh();

    // Checks if DXGI adapter list has changed (device disconnect/reconnect / hotplug).
    bool hasTopologyChanged() const;

    std::vector<GpuInfo> getGpus() const;
    std::optional<GpuInfo> getGpu(GpuId id) const;
    std::optional<GpuInfo> getPrimaryGpu() const;
    std::optional<GpuInfo> getSecondaryGpu() const;

    MultiGpuCapabilities getMultiGpuCapabilities() const;

    // Override Primary / Secondary GPU role assignments.
    bool setGpuRoles(GpuId primaryId, std::optional<GpuId> secondaryId);

    // Architectural classification helper (AMD GCN 1.0..RDNA, NVIDIA, Intel).
    static std::string classifyArchitecture(uint32_t vendorId, uint32_t deviceId, const std::string& name);
    static std::string classifyMemoryType(uint32_t vendorId, uint32_t deviceId, const std::string& name);

private:
    void assignDefaultRoles();
    void enrichPcieAndDriverInfo(std::vector<GpuInfo>& gpus);
    void enrichVulkanInfo(std::vector<GpuInfo>& gpus);

    mutable std::mutex mutex_;
    std::vector<GpuInfo> gpus_;
    MultiGpuCapabilities multiGpuCaps_;
    std::optional<AdapterLuid> preferredPrimaryLuid_;
    std::optional<AdapterLuid> preferredSecondaryLuid_;
    void* dxgiFactory_ = nullptr; // IDXGIFactory4* kept for IsCurrent() hotplug checks
};

} // namespace cfr
