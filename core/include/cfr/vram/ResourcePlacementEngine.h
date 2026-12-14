#pragma once

#include <cstdint>

#include "cfr/vram/ResidencyManager.h"
#include "cfr/vram/ResourceCatalog.h"
#include "cfr/vram/ResourceTypes.h"

namespace cfr {

struct PlacementStats {
    uint64_t migrationsPerformed = 0;
    uint64_t evictionsPerformed = 0;
};

// Local-first intelligent resource placement engine:
// - Keeps CriticalCurrentFrame & HighActive local to assignedGpu
// - Under high VRAM pressure, offloads ColdCacheCandidate & stale Normal resources
//   to Secondary GPU (if present & within budget) or EvictedToSystemRam
// - Preserves minimal fallback mip levels on source GPU for textures
// - Enforces anti-ping-pong migration cooldown
class ResourcePlacementEngine {
public:
    static constexpr double kHighPressureThreshold = 0.78;
    static constexpr double kSecondaryAcceptMaxPressure = 0.72;
    static constexpr uint64_t kMigrationCooldownFrames = 12;

    // Computes an adaptive VRAM pressure threshold [0.62 .. 0.86] based on:
    // - Real WDDM budget (smaller 2 GB cards like R9 270X need earlier headroom)
    // - Average tracked resource size (larger resources need more buffer)
    // - Measured bus migration bandwidth (slower transfer requires earlier async offload)
    static double computeAdaptivePressureThreshold(
        uint64_t wddmBudgetBytes,
        uint64_t avgResourceBytes,
        double busBandwidthGBps);

    void setBusBandwidthHint(double bandwidthGBps) { busBandwidthHintGBps_ = bandwidthGBps; }
    double lastAdaptiveThreshold() const { return lastAdaptiveThreshold_; }

    PlacementStats placeNewResource(
        ResourceDescriptor& desc,
        ResourceCatalog& catalog,
        ResidencyManager& residency,
        uint64_t currentFrame);

    PlacementStats rebalanceUnderPressure(
        ResourceCatalog& catalog,
        ResidencyManager& residency,
        uint64_t currentFrame);

    bool forceTransition(
        ResourceId id,
        ResidencyState targetState,
        ResourceCatalog& catalog,
        ResidencyManager& residency,
        uint64_t currentFrame,
        PlacementStats& stats);

private:
    bool isInCooldown(const ResourceDescriptor& desc, uint64_t currentFrame) const;
    double busBandwidthHintGBps_ = 1.0;
    double lastAdaptiveThreshold_ = kHighPressureThreshold;
};

} // namespace cfr
