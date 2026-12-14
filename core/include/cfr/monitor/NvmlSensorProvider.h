#pragma once

#include <optional>

#include "cfr/hardware/GpuInfo.h"
#include "cfr/monitor/AdlSensorProvider.h"

namespace cfr {

// Dynamically loads NVIDIA NVML (nvml.dll) when present.
// Useful for development/testing on NVIDIA systems; gracefully disabled if absent.
class NvmlSensorProvider {
public:
    NvmlSensorProvider();
    ~NvmlSensorProvider();

    bool initialize();
    void shutdown();
    bool isAvailable() const { return available_; }

    std::optional<VendorSensorReading> queryGpu(const GpuInfo& gpu) const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
    bool available_ = false;
};

} // namespace cfr
