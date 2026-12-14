#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "cfr/hardware/GpuInfo.h"

namespace cfr {

struct VendorSensorReading {
    std::optional<double> temperatureCelsius;
    std::optional<uint32_t> coreClockMHz;
    std::optional<uint32_t> memoryClockMHz;
    std::optional<double> fanSpeedPercent;
    std::optional<double> powerDrawWatts;
    std::optional<double> gpuActivityPercent;
};

// Dynamically loads AMD ADL2 (atiadlxx.dll) for GCN 1.0 (R9 270X) and newer AMD GPUs.
// Uses Overdrive5/6/N fallback chain so legacy GCN 1.0 cards report real sensors.
class AdlSensorProvider {
public:
    AdlSensorProvider();
    ~AdlSensorProvider();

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
