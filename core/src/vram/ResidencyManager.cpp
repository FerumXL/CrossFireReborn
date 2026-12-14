#include "cfr/vram/ResidencyManager.h"

#include <algorithm>

namespace cfr {

void ResidencyManager::syncTopology(const std::vector<GpuInfo>& gpus) {
    pools_.clear();
    pools_.reserve(gpus.size());

    for (const auto& gpu : gpus) {
        GpuMemoryPoolState pool;
        pool.gpuId = gpu.id;
        pool.gpuName = gpu.name;
        pool.role = gpu.role;
        pool.isIntegrated = gpu.isIntegrated;
        pool.dedicatedTotalBytes = gpu.dedicatedVramBytes;
        pool.osAvailableBudgetBytes = gpu.dedicatedVramBytes > 0
            ? gpu.dedicatedVramBytes
            : gpu.sharedSystemMemoryBytes;
        pool.reservedHeadroomBytes = pool.osAvailableBudgetBytes / 10; // 10% dynamic headroom baseline
        recomputePoolPressure(pool);
        pools_.push_back(std::move(pool));
    }
}

void ResidencyManager::updateFromTelemetry(const SystemTelemetrySnapshot& telemetry) {
    for (const auto& sample : telemetry.gpus) {
        if (auto* pool = findPoolMutable(sample.gpuId)) {
            pool->osCurrentUsageBytes = sample.vramUsageBytes;
            if (sample.vramBudgetBytes > 0) {
                pool->osAvailableBudgetBytes = sample.vramBudgetBytes;
            }
            pool->reservedHeadroomBytes = pool->osAvailableBudgetBytes / 10;
            recomputePoolPressure(*pool);
        }
    }
}

void ResidencyManager::recalculateTrackedUsage(const ResourceCatalog& catalog) {
    if (pools_.empty()) return;

    uint64_t pActive = 0, pCold = 0, sActive = 0, sCold = 0;
    catalog.accumulatePoolBytes(primaryGpuId(), secondaryGpuId(), pActive, pCold, sActive, sCold);

    pools_[0].trackedActiveBytes = pActive;
    pools_[0].trackedColdCacheBytes = pCold;
    recomputePoolPressure(pools_[0]);

    if (pools_.size() >= 2) {
        pools_[1].trackedActiveBytes = sActive;
        pools_[1].trackedColdCacheBytes = sCold;
        recomputePoolPressure(pools_[1]);
    }
}

const GpuMemoryPoolState* ResidencyManager::findPool(GpuId gpuId) const {
    for (const auto& p : pools_) {
        if (p.gpuId == gpuId) return &p;
    }
    return nullptr;
}

GpuMemoryPoolState* ResidencyManager::findPoolMutable(GpuId gpuId) {
    for (auto& p : pools_) {
        if (p.gpuId == gpuId) return &p;
    }
    return nullptr;
}

uint64_t ResidencyManager::usableFreeBytes(GpuId gpuId) const {
    const auto* pool = findPool(gpuId);
    if (!pool) return 0;

    uint64_t usableCap = (pool->osAvailableBudgetBytes > pool->reservedHeadroomBytes)
        ? (pool->osAvailableBudgetBytes - pool->reservedHeadroomBytes)
        : 0;
    uint64_t effectiveUsed = pool->osCurrentUsageBytes + pool->trackedActiveBytes + pool->trackedColdCacheBytes;
    return (usableCap > effectiveUsed) ? (usableCap - effectiveUsed) : 0;
}

bool ResidencyManager::canFit(GpuId gpuId, uint64_t requiredBytes) const {
    return usableFreeBytes(gpuId) >= requiredBytes;
}

uint64_t ResidencyManager::computeFallbackMipBytes(const ResourceDescriptor& desc) {
    // Textures with mipmaps keep a tiny minimal resident fallback set (e.g., ~1/64th, capped to 256 KiB)
    // on the source GPU so rendering never stalls or samples invalid memory during migration.
    const bool isTexture = (desc.kind == ResourceKind::Texture2D || desc.kind == ResourceKind::TextureCube);
    if (!isTexture || desc.mipLevels <= 1 || desc.sizeBytes == 0) {
        return 0;
    }
    uint64_t minimal = std::max<uint64_t>(16ULL * 1024ULL, desc.sizeBytes / 64ULL);
    return std::min<uint64_t>(minimal, std::min<uint64_t>(256ULL * 1024ULL, desc.sizeBytes / 4ULL));
}

void ResidencyManager::applyResidencyTransition(
    ResourceDescriptor& desc,
    ResidencyState targetState,
    uint64_t currentFrame) const {
    if (desc.residency == targetState) return;

    const bool wasAllocated = (desc.residency != ResidencyState::Unallocated);
    desc.residency = targetState;

    if (wasAllocated) {
        desc.migrationCount++;
        desc.lastMigratedFrame = currentFrame;
    }

    const bool isTexture = (desc.kind == ResourceKind::Texture2D || desc.kind == ResourceKind::TextureCube);
    if ((targetState == ResidencyState::ResidentSecondary || targetState == ResidencyState::EvictedToSystemRam) &&
        isTexture && desc.mipLevels > 1 && desc.assignedGpu == primaryGpuId()) {
        desc.residentFallbackMipLevels = std::min<uint32_t>(2u, desc.mipLevels);
        desc.fallbackResidentBytes = computeFallbackMipBytes(desc);
    } else {
        desc.residentFallbackMipLevels = 0;
        desc.fallbackResidentBytes = 0;
    }
}

void ResidencyManager::setDynamicHeadroomRatio(double ratio) {
    headroomRatio_ = std::clamp(ratio, 0.05, 0.30);
    for (auto& pool : pools_) {
        uint64_t refBudget = pool.osAvailableBudgetBytes > 0
            ? pool.osAvailableBudgetBytes
            : pool.dedicatedTotalBytes;
        pool.reservedHeadroomBytes = static_cast<uint64_t>(static_cast<double>(refBudget) * headroomRatio_);
    }
}

void ResidencyManager::recomputePoolPressure(GpuMemoryPoolState& pool) const {
    if (pool.osAvailableBudgetBytes == 0) {
        pool.vramPressure = 0.0;
        return;
    }
    uint64_t effectiveUsed = pool.osCurrentUsageBytes + pool.trackedActiveBytes + pool.trackedColdCacheBytes;
    pool.vramPressure = static_cast<double>(effectiveUsed) / static_cast<double>(pool.osAvailableBudgetBytes);
}

} // namespace cfr
