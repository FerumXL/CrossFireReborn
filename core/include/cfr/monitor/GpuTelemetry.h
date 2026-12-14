#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "cfr/common/Types.h"

namespace cfr {

struct GpuTelemetrySample {
    GpuId gpuId = kInvalidGpuId;
    AdapterLuid luid{};
    DeviceState state = DeviceState::Active;

    // Utilization (0..100%)
    std::optional<double> gpuUsagePercent;
    std::optional<double> memoryControllerUsagePercent;

    // VRAM (DXGI QueryVideoMemoryInfo - real bytes)
    uint64_t vramUsageBytes = 0;
    uint64_t vramBudgetBytes = 0;
    uint64_t vramDedicatedTotalBytes = 0;
    uint64_t sharedMemoryUsageBytes = 0;
    uint64_t sharedMemoryBudgetBytes = 0;

    // Hardware Sensors (populated only when real vendor API returns valid data)
    std::optional<double> temperatureCelsius;
    std::optional<uint32_t> coreClockMHz;
    std::optional<uint32_t> memoryClockMHz;
    std::optional<double> fanSpeedPercent;
    std::optional<double> powerDrawWatts;

    std::string sensorProvider; // e.g. "ADL2", "NVML", "DXGI+PDH only"
};

struct SystemTelemetrySnapshot {
    uint64_t timestampMs = 0;
    std::optional<double> cpuUsagePercent;
    uint64_t systemRamUsedBytes = 0;
    uint64_t systemRamTotalBytes = 0;
    std::vector<GpuTelemetrySample> gpus;
};

} // namespace cfr
