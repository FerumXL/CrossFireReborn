#pragma once

#include <cstdint>
#include <mutex>
#include <optional>
#include <vector>

#include "cfr/vram/AdaptiveColdTextureCache.h"
#include "cfr/vram/IVramManager.h"
#include "cfr/vram/ResidencyManager.h"
#include "cfr/vram/ResourceCatalog.h"
#include "cfr/vram/ResourcePlacementEngine.h"

namespace cfr {

// Phase 2 Full VRAM Manager orchestrating:
// - ResourceCatalog (thread-safe registry & usage tracking)
// - ResidencyManager (independent physical GPU pools, DXGI budget & headroom)
// - ResourcePlacementEngine (Local-first placement, pressure offloading, mip fallback, anti-ping-pong)
// - AdaptiveColdTextureCache (0..1 GB dynamic cold texture cache with LRU/LFU eviction)
class BasicVramManager final : public IVramManager {
public:
    BasicVramManager() = default;
    ~BasicVramManager() override = default;

    void syncHardwareTopology(const std::vector<GpuInfo>& gpus) override;
    void updateFromTelemetry(const SystemTelemetrySnapshot& telemetry) override;
    void setColdCacheMaxBytes(uint64_t maxBytes) override;
    VramManagerSummary getSummary() const override;

    ResourceId registerResource(const ResourceDescriptor& desc) override;
    bool unregisterResource(ResourceId id) override;
    std::optional<ResourceDescriptor> findResource(ResourceId id) const override;
    std::vector<ResourceDescriptor> listResources() const override;
    bool recordUsage(ResourceId id, uint64_t frameIndex) override;

    // Phase 2 Management & Diagnostic Operations
    void advanceFrame(uint64_t delta = 1);
    uint64_t currentFrame() const;
    PlacementStats rebalance();
    bool setResourceMigrating(ResourceId id);
    bool forceMigrate(ResourceId id, ResidencyState targetState);
    bool forceEvict(ResourceId id);
    void clearCatalog();

    // Phase 4 Streaming & Dynamic Headroom hooks
    void setDynamicHeadroomRatio(double ratio);
    bool applyMipFallbackState(ResourceId id, uint32_t fallbackMips, uint64_t fallbackBytes, uint64_t frame);
    bool restoreFromMipFallback(ResourceId id, uint64_t frame);

    // Registers a realistic mixed GPU workload (textures, render targets, cold cache candidates)
    // for deterministic testing & interactive UI verification of Local-first placement and eviction.
    size_t seedTestWorkload(bool triggerHighPressure = false);

private:
    mutable std::mutex mutex_;
    ResourceCatalog catalog_;
    ResidencyManager residency_;
    ResourcePlacementEngine placement_;
    AdaptiveColdTextureCache coldCache_;

    uint64_t currentFrame_ = 1;
    uint64_t totalMigrations_ = 0;
    uint64_t totalEvictions_ = 0;
};

} // namespace cfr
