#include "cfr/vram/AdaptiveColdTextureCache.h"
#include "cfr/common/Logger.h"

#include <algorithm>
#include <vector>

namespace cfr {

void AdaptiveColdTextureCache::setTargetMaxBytes(uint64_t maxBytes) {
    targetMaxBytes_ = std::min(maxBytes, kHardUpperBoundBytes);
}

uint64_t AdaptiveColdTextureCache::recalculateAdaptiveBudget(const ResidencyManager& residency) {
    if (targetMaxBytes_ == 0 || !residency.hasPrimaryPool()) {
        adaptiveBudgetBytes_ = 0;
        return 0;
    }

    uint64_t totalAdaptiveSlack = 0;

    // Evaluate each independent physical GPU pool using its OWN VRAM pressure.
    // A pressured Primary GPU (e.g. 85%+) contributes 0 bytes to cold cache, while an idle
    // Secondary GPU with plentiful free VRAM can still host offloaded cold textures.
    for (const auto& p : residency.pools()) {
        uint64_t usable = (p.osAvailableBudgetBytes > p.reservedHeadroomBytes)
            ? (p.osAvailableBudgetBytes - p.reservedHeadroomBytes)
            : 0;
        // Slack excludes cold cache itself so cold cache doesn't artificially shrink its own ceiling
        uint64_t activeUsed = p.osCurrentUsageBytes + p.trackedActiveBytes;
        if (usable <= activeUsed) {
            continue;
        }
        uint64_t poolSlack = usable - activeUsed;

        // Per-pool dynamic contraction curve based on that GPU's VRAM pressure:
        //   pressure <= 0.55  -> 100% of poolSlack / 2
        //   0.55 < p < 0.85   -> linear contraction down to 0
        //   pressure >= 0.85  -> 0 bytes (active resources on this GPU have strict priority!)
        double pressureScale = 1.0;
        if (p.vramPressure >= 0.85) {
            pressureScale = 0.0;
        } else if (p.vramPressure > 0.55) {
            pressureScale = (0.85 - p.vramPressure) / 0.30;
        }

        totalAdaptiveSlack += static_cast<uint64_t>(static_cast<double>(poolSlack / 2) * pressureScale);
    }

    adaptiveBudgetBytes_ = std::min(targetMaxBytes_, totalAdaptiveSlack);
    return adaptiveBudgetBytes_;
}

uint64_t AdaptiveColdTextureCache::enforceBudget(
    ResourceCatalog& catalog,
    ResidencyManager& residency,
    uint64_t currentFrame) {
    residency.recalculateTrackedUsage(catalog);
    const uint64_t budget = recalculateAdaptiveBudget(residency);

    auto coldResources = catalog.filterByPriority(ResourcePriority::ColdCacheCandidate);
    std::vector<ResourceDescriptor> residentCold;
    uint64_t currentColdBytes = 0;

    for (const auto& r : coldResources) {
        if (r.residency == ResidencyState::ResidentPrimary ||
            r.residency == ResidencyState::ResidentSecondary ||
            r.residency == ResidencyState::MirroredBothGpus) {
            residentCold.push_back(r);
            currentColdBytes += (r.residency == ResidencyState::MirroredBothGpus)
                ? (r.sizeBytes * 2)
                : r.sizeBytes;
        }
    }

    if (currentColdBytes <= budget) {
        return 0;
    }

    // Sort by LRU (oldest lastUsedFrame) then LFU (lowest usageCount)
    std::sort(residentCold.begin(), residentCold.end(), [](const ResourceDescriptor& a, const ResourceDescriptor& b) {
        if (a.lastUsedFrame != b.lastUsedFrame) {
            return a.lastUsedFrame < b.lastUsedFrame;
        }
        return a.usageCount < b.usageCount;
    });

    uint64_t evicted = 0;
    for (const auto& item : residentCold) {
        if (currentColdBytes <= budget) break;

        uint64_t freed = (item.residency == ResidencyState::MirroredBothGpus)
            ? (item.sizeBytes * 2)
            : item.sizeBytes;

        catalog.mutateResource(item.id, [&](ResourceDescriptor& d) {
            residency.applyResidencyTransition(d, ResidencyState::EvictedToSystemRam, currentFrame);
        });

        currentColdBytes = (currentColdBytes > freed) ? (currentColdBytes - freed) : 0;
        evicted++;
    }

    if (evicted > 0) {
        residency.recalculateTrackedUsage(catalog);
        Logger::info("ColdTextureCache", "Evicted {} cold texture(s) to System RAM (adaptive budget={} MB)",
            evicted, budget / (1024 * 1024));
    }

    return evicted;
}

} // namespace cfr
