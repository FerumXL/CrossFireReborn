#pragma once

#include <vector>

#include "cfr/hardware/GpuInfo.h"
#include "cfr/monitor/GpuTelemetry.h"
#include "cfr/vram/IResourceCatalog.h"
#include "cfr/vram/ResourceTypes.h"

namespace cfr {

// Architectural contract for managing two independent physical VRAM pools
// under the Local-first principle (never pretending to merge VRAM into one address space).
class IVramManager : public IResourceCatalog {
public:
    ~IVramManager() override = default;

    virtual void syncHardwareTopology(const std::vector<GpuInfo>& gpus) = 0;
    virtual void updateFromTelemetry(const SystemTelemetrySnapshot& telemetry) = 0;
    virtual void setColdCacheMaxBytes(uint64_t maxBytes) = 0;
    virtual VramManagerSummary getSummary() const = 0;
};

} // namespace cfr
