#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "cfr/hardware/GpuInfo.h"
#include "cfr/monitor/GpuTelemetry.h"
#include "cfr/vram/ResourceCatalog.h"
#include "cfr/vram/ResourceTypes.h"

namespace cfr {

// Manages independent physical VRAM pools per GPU, DXGI OS budgets, safety headroom,
// VRAM pressure calculation, and residency transitions.
class ResidencyManager {
public:
    ResidencyManager() = default;

    void syncTopology(const std::vector<GpuInfo>& gpus);
    void updateFromTelemetry(const SystemTelemetrySnapshot& telemetry);
    void recalculateTrackedUsage(const ResourceCatalog& catalog);
    void setDynamicHeadroomRatio(double ratio);

    const std::vector<GpuMemoryPoolState>& pools() const { return pools_; }
    bool hasPrimaryPool() const { return !pools_.empty(); }
    bool hasSecondaryPool() const { return pools_.size() >= 2; }

    GpuId primaryGpuId() const { return pools_.empty() ? kInvalidGpuId : pools_[0].gpuId; }
    std::optional<GpuId> secondaryGpuId() const {
        return pools_.size() >= 2 ? std::optional<GpuId>(pools_[1].gpuId) : std::nullopt;
    }

    const GpuMemoryPoolState* findPool(GpuId gpuId) const;
    GpuMemoryPoolState* findPoolMutable(GpuId gpuId);

    // Free usable bytes after subtracting OS/tracked usage and safety headroom.
    uint64_t usableFreeBytes(GpuId gpuId) const;
    bool canFit(GpuId gpuId, uint64_t requiredBytes) const;

    // Computes realistic minimal mip fallback size (e.g., lowest 2 mip levels for textures)
    // kept on primary GPU when heavy mips are offloaded to Secondary GPU or RAM.
    static uint64_t computeFallbackMipBytes(const ResourceDescriptor& desc);

    // Updates residency state & fallback mip metadata on a resource descriptor.
    void applyResidencyTransition(ResourceDescriptor& desc, ResidencyState targetState, uint64_t currentFrame) const;

private:
    void recomputePoolPressure(GpuMemoryPoolState& pool) const;

    std::vector<GpuMemoryPoolState> pools_;
    double headroomRatio_ = 0.10;
};

} // namespace cfr
