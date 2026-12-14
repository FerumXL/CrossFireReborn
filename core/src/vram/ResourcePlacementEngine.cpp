#include "cfr/vram/ResourcePlacementEngine.h"
#include "cfr/common/Logger.h"

#include <algorithm>
#include <vector>

namespace cfr {

double ResourcePlacementEngine::computeAdaptivePressureThreshold(
    uint64_t wddmBudgetBytes,
    uint64_t avgResourceBytes,
    double busBandwidthGBps) {
    constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
    const double budgetGiB = static_cast<double>(wddmBudgetBytes) / kGiB;

    // 1. Base hard-eviction threshold scales with real WDDM budget while staying strictly above
    //    StreamingEngine's soft Mip Fallback watermark (74%), so soft demotion runs before hard eviction:
    //    2 GB cards (R9 270X) -> ~0.76 | 4 GB -> ~0.78 | 6 GB (GTX 1060) -> ~0.81 | 8+ GB -> ~0.84
    double threshold = 0.78;
    if (budgetGiB > 0.1) {
        if (budgetGiB <= 2.5) {
            threshold = 0.76;
        } else if (budgetGiB <= 4.5) {
            threshold = 0.78;
        } else if (budgetGiB <= 6.5) {
            threshold = 0.81;
        } else {
            threshold = 0.84;
        }
    }

    // 2. Resource granularity adjustment: if average resource is a noticeable share of budget, start earlier
    if (wddmBudgetBytes > 0 && avgResourceBytes > 0) {
        const double avgShare = static_cast<double>(avgResourceBytes) / static_cast<double>(wddmBudgetBytes);
        if (avgShare > 0.03) {
            threshold -= std::min(0.04, (avgShare - 0.03) * 1.2);
        }
    }

    // 3. Migration speed adjustment: slower bus requires starting async offload earlier
    if (busBandwidthGBps > 0.01) {
        if (busBandwidthGBps < 0.5) {
            threshold -= 0.03;
        } else if (busBandwidthGBps < 1.5) {
            threshold -= 0.01;
        } else if (busBandwidthGBps >= 4.0) {
            threshold += 0.02;
        }
    }

    return std::clamp(threshold, 0.76, 0.86);
}

bool ResourcePlacementEngine::isInCooldown(const ResourceDescriptor& desc, uint64_t currentFrame) const {
    if (desc.migrationCount == 0) return false;
    if (currentFrame < desc.lastMigratedFrame) return false;
    return (currentFrame - desc.lastMigratedFrame) < kMigrationCooldownFrames;
}

PlacementStats ResourcePlacementEngine::placeNewResource(
    ResourceDescriptor& desc,
    ResourceCatalog& catalog,
    ResidencyManager& residency,
    uint64_t currentFrame) {
    PlacementStats stats;
    if (!residency.hasPrimaryPool()) {
        desc.residency = ResidencyState::EvictedToSystemRam;
        return stats;
    }

    const GpuId primaryId = residency.primaryGpuId();
    const auto secondaryId = residency.secondaryGpuId();

    if (desc.assignedGpu == kInvalidGpuId) {
        desc.assignedGpu = primaryId;
    }

    // Rule 1: Shared active resource across both GPUs -> mirror locally on both when budgets allow
    if (desc.sharedByBothGpus && secondaryId.has_value()) {
        if (residency.canFit(primaryId, desc.sizeBytes) && residency.canFit(*secondaryId, desc.sizeBytes)) {
            residency.applyResidencyTransition(desc, ResidencyState::MirroredBothGpus, currentFrame);
            return stats;
        }
    }

    // Rule 2: Local-first placement on assigned GPU
    const bool assignedIsSecondary = secondaryId.has_value() && (desc.assignedGpu == *secondaryId);
    const GpuId preferredGpu = assignedIsSecondary ? *secondaryId : primaryId;
    const ResidencyState preferredState = assignedIsSecondary
        ? ResidencyState::ResidentSecondary
        : ResidencyState::ResidentPrimary;

    if (residency.canFit(preferredGpu, desc.sizeBytes)) {
        residency.applyResidencyTransition(desc, preferredState, currentFrame);
        return stats;
    }

    // Rule 3: Budget tight on preferred GPU
    // For CriticalCurrentFrame / HighActive: trigger rebalance first to free space locally!
    if (desc.priority == ResourcePriority::CriticalCurrentFrame || desc.priority == ResourcePriority::HighActive) {
        auto rebal = rebalanceUnderPressure(catalog, residency, currentFrame);
        stats.migrationsPerformed += rebal.migrationsPerformed;
        stats.evictionsPerformed += rebal.evictionsPerformed;

        if (residency.canFit(preferredGpu, desc.sizeBytes)) {
            residency.applyResidencyTransition(desc, preferredState, currentFrame);
            return stats;
        }
        // Critical resources still stay resident on Primary if physically possible
        if (desc.priority == ResourcePriority::CriticalCurrentFrame) {
            residency.applyResidencyTransition(desc, preferredState, currentFrame);
            return stats;
        }
    }

    // Rule 4: Offload ColdCache / Normal to Secondary GPU if available and healthy
    if (!assignedIsSecondary && secondaryId.has_value()) {
        const auto* secPool = residency.findPool(*secondaryId);
        if (secPool && secPool->vramPressure < kSecondaryAcceptMaxPressure &&
            residency.canFit(*secondaryId, desc.sizeBytes)) {
            residency.applyResidencyTransition(desc, ResidencyState::ResidentSecondary, currentFrame);
            stats.migrationsPerformed++;
            return stats;
        }
    }

    // Rule 5: Fallback eviction to System RAM (works cleanly on 1-GPU and saturated 2-GPU systems)
    residency.applyResidencyTransition(desc, ResidencyState::EvictedToSystemRam, currentFrame);
    stats.evictionsPerformed++;
    return stats;
}

PlacementStats ResourcePlacementEngine::rebalanceUnderPressure(
    ResourceCatalog& catalog,
    ResidencyManager& residency,
    uint64_t currentFrame) {
    PlacementStats stats;
    if (!residency.hasPrimaryPool()) return stats;

    residency.recalculateTrackedUsage(catalog);

    const GpuId primaryId = residency.primaryGpuId();
    const auto secondaryId = residency.secondaryGpuId();
    const auto* primaryPool = residency.findPool(primaryId);
    if (!primaryPool) {
        return stats;
    }

    auto all = catalog.listResources();
    uint64_t totalResBytes = 0;
    for (const auto& r : all) totalResBytes += r.sizeBytes;
    const uint64_t avgResBytes = all.empty() ? (32ULL * 1024ULL * 1024ULL) : (totalResBytes / all.size());
    const uint64_t budgetBytes = primaryPool->osAvailableBudgetBytes > 0
        ? primaryPool->osAvailableBudgetBytes
        : primaryPool->dedicatedTotalBytes;

    lastAdaptiveThreshold_ = computeAdaptivePressureThreshold(budgetBytes, avgResBytes, busBandwidthHintGBps_);
    if (primaryPool->vramPressure < lastAdaptiveThreshold_) {
        return stats;
    }

    // Collect offload/eviction candidates resident on Primary GPU
    // Order: ColdCacheCandidate first, then Normal; within each tier, oldest lastUsedFrame & lowest usageCount
    std::vector<ResourceDescriptor> candidates;
    for (const auto& r : all) {
        if (r.residency != ResidencyState::ResidentPrimary &&
            r.residency != ResidencyState::MirroredBothGpus) {
            continue;
        }
        if (r.priority == ResourcePriority::CriticalCurrentFrame ||
            r.priority == ResourcePriority::HighActive) {
            continue; // Local-first protection for active frame resources
        }
        if (isInCooldown(r, currentFrame)) {
            continue; // Anti-ping-pong hysteresis
        }
        candidates.push_back(r);
    }

    std::sort(candidates.begin(), candidates.end(), [](const ResourceDescriptor& a, const ResourceDescriptor& b) {
        if (a.priority != b.priority) {
            return static_cast<int>(a.priority) > static_cast<int>(b.priority); // ColdCache (3) before Normal (2)
        }
        if (a.lastUsedFrame != b.lastUsedFrame) {
            return a.lastUsedFrame < b.lastUsedFrame; // LRU first
        }
        return a.usageCount < b.usageCount; // LFU tie-breaker
    });

    for (const auto& cand : candidates) {
        residency.recalculateTrackedUsage(catalog);
        primaryPool = residency.findPool(primaryId);
        if (!primaryPool || primaryPool->vramPressure < lastAdaptiveThreshold_) {
            break;
        }

        // Try migrating to Secondary GPU if available, below pressure cap, and fits
        bool movedToSecondary = false;
        if (secondaryId.has_value()) {
            const auto* secPool = residency.findPool(*secondaryId);
            if (secPool && secPool->vramPressure < kSecondaryAcceptMaxPressure &&
                residency.canFit(*secondaryId, cand.sizeBytes)) {
                catalog.mutateResource(cand.id, [&](ResourceDescriptor& d) {
                    residency.applyResidencyTransition(d, ResidencyState::ResidentSecondary, currentFrame);
                });
                stats.migrationsPerformed++;
                movedToSecondary = true;
                Logger::debug("PlacementEngine", "Migrated resource '{}' ({} MB) GPU 0 -> GPU 1 under VRAM pressure",
                    cand.name, cand.sizeBytes / (1024 * 1024));
            }
        }

        // Otherwise evict cleanly to System RAM (standard path for 1-GPU or saturated Secondary)
        if (!movedToSecondary) {
            catalog.mutateResource(cand.id, [&](ResourceDescriptor& d) {
                residency.applyResidencyTransition(d, ResidencyState::EvictedToSystemRam, currentFrame);
            });
            stats.evictionsPerformed++;
            Logger::debug("PlacementEngine", "Evicted resource '{}' ({} MB) to System RAM under VRAM pressure",
                cand.name, cand.sizeBytes / (1024 * 1024));
        }
    }

    residency.recalculateTrackedUsage(catalog);
    return stats;
}

bool ResourcePlacementEngine::forceTransition(
    ResourceId id,
    ResidencyState targetState,
    ResourceCatalog& catalog,
    ResidencyManager& residency,
    uint64_t currentFrame,
    PlacementStats& stats) {
    if (targetState == ResidencyState::ResidentSecondary && !residency.hasSecondaryPool()) {
        return false; // Cannot migrate to Secondary GPU on a 1-GPU system
    }
    if (targetState == ResidencyState::MirroredBothGpus && !residency.hasSecondaryPool()) {
        return false;
    }

    bool ok = catalog.mutateResource(id, [&](ResourceDescriptor& d) {
        if (d.residency == targetState) return;
        residency.applyResidencyTransition(d, targetState, currentFrame);
        if (targetState == ResidencyState::EvictedToSystemRam) {
            stats.evictionsPerformed++;
        } else {
            stats.migrationsPerformed++;
        }
    });

    if (ok) {
        residency.recalculateTrackedUsage(catalog);
    }
    return ok;
}

} // namespace cfr
