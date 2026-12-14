#include "cfr/vram/BasicVramManager.h"
#include "cfr/common/Logger.h"

#include <algorithm>
#include <string>

namespace cfr {

void BasicVramManager::syncHardwareTopology(const std::vector<GpuInfo>& gpus) {
    std::lock_guard<std::mutex> lock(mutex_);
    residency_.syncTopology(gpus);
    residency_.recalculateTrackedUsage(catalog_);
    coldCache_.recalculateAdaptiveBudget(residency_);
}

void BasicVramManager::updateFromTelemetry(const SystemTelemetrySnapshot& telemetry) {
    std::lock_guard<std::mutex> lock(mutex_);
    residency_.updateFromTelemetry(telemetry);
    residency_.recalculateTrackedUsage(catalog_);

    // 1) Local-first pressure rebalance first: offload pressured Primary GPU resources to Secondary GPU if healthy
    auto rebal = placement_.rebalanceUnderPressure(catalog_, residency_, currentFrame_);
    totalMigrations_ += rebal.migrationsPerformed;
    totalEvictions_ += rebal.evictionsPerformed;

    // 2) Dynamically adjust Cold Texture Cache ceiling and evict any remaining excess to System RAM (LRU/LFU)
    uint64_t evicted = coldCache_.enforceBudget(catalog_, residency_, currentFrame_);
    totalEvictions_ += evicted;
    coldCache_.recalculateAdaptiveBudget(residency_);
}

void BasicVramManager::setColdCacheMaxBytes(uint64_t maxBytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    coldCache_.setTargetMaxBytes(maxBytes);
    uint64_t evicted = coldCache_.enforceBudget(catalog_, residency_, currentFrame_);
    totalEvictions_ += evicted;
    coldCache_.recalculateAdaptiveBudget(residency_);
    Logger::info("VramManager", "Updated Cold Texture Cache ceiling to {} MB (adaptive budget={} MB)",
        coldCache_.targetMaxBytes() / (1024 * 1024),
        coldCache_.adaptiveBudgetBytes() / (1024 * 1024));
}

VramManagerSummary BasicVramManager::getSummary() const {
    std::lock_guard<std::mutex> lock(mutex_);
    VramManagerSummary sum;
    sum.pools = residency_.pools();
    sum.coldCacheTargetMaxBytes = coldCache_.targetMaxBytes();
    sum.coldCacheAdaptiveBudgetBytes = coldCache_.adaptiveBudgetBytes();
    sum.currentFrame = currentFrame_;
    sum.totalMigrations = totalMigrations_;
    sum.totalEvictions = totalEvictions_;

    auto all = catalog_.listResources();
    sum.totalRegisteredResources = all.size();
    sum.uniqueResources = all.size();

    uint64_t coldBytes = 0;
    for (const auto& r : all) {
        if (r.residency == ResidencyState::MirroredBothGpus) {
            sum.duplicatedResources++;
            sum.localResidentResources++;
        } else if (r.residency == ResidencyState::ResidentPrimary ||
                   r.residency == ResidencyState::ResidentSecondary) {
            sum.localResidentResources++;
        } else if (r.residency == ResidencyState::EvictedToSystemRam) {
            sum.evictedResources++;
        }
    }
    for (const auto& p : sum.pools) {
        coldBytes += p.trackedColdCacheBytes;
    }
    sum.coldCacheCurrentBytes = coldBytes;
    sum.placementPolicy = residency_.hasSecondaryPool()
        ? "Local-First Dual Pool (Phase 2)"
        : "Local-First Single Pool + System RAM (Phase 2)";
    return sum;
}

ResourceId BasicVramManager::registerResource(const ResourceDescriptor& desc) {
    std::lock_guard<std::mutex> lock(mutex_);
    ResourceDescriptor working = desc;
    if (working.lastUsedFrame == 0) {
        working.lastUsedFrame = currentFrame_;
    }

    auto stats = placement_.placeNewResource(working, catalog_, residency_, currentFrame_);
    totalMigrations_ += stats.migrationsPerformed;
    totalEvictions_ += stats.evictionsPerformed;

    ResourceId id = catalog_.registerResource(working);
    residency_.recalculateTrackedUsage(catalog_);

    if (working.priority == ResourcePriority::ColdCacheCandidate) {
        uint64_t evicted = coldCache_.enforceBudget(catalog_, residency_, currentFrame_);
        totalEvictions_ += evicted;
    }
    coldCache_.recalculateAdaptiveBudget(residency_);
    return id;
}

bool BasicVramManager::unregisterResource(ResourceId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    bool removed = catalog_.unregisterResource(id);
    if (removed) {
        residency_.recalculateTrackedUsage(catalog_);
        coldCache_.recalculateAdaptiveBudget(residency_);
    }
    return removed;
}

std::optional<ResourceDescriptor> BasicVramManager::findResource(ResourceId id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return catalog_.findResource(id);
}

std::vector<ResourceDescriptor> BasicVramManager::listResources() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return catalog_.listResources();
}

bool BasicVramManager::recordUsage(ResourceId id, uint64_t frameIndex) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (frameIndex > currentFrame_) {
        currentFrame_ = frameIndex;
    }
    return catalog_.touchResource(id, frameIndex);
}

void BasicVramManager::advanceFrame(uint64_t delta) {
    std::lock_guard<std::mutex> lock(mutex_);
    currentFrame_ += std::max<uint64_t>(1, delta);
}

uint64_t BasicVramManager::currentFrame() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return currentFrame_;
}

PlacementStats BasicVramManager::rebalance() {
    std::lock_guard<std::mutex> lock(mutex_);
    currentFrame_++;
    PlacementStats total;
    auto rebal = placement_.rebalanceUnderPressure(catalog_, residency_, currentFrame_);
    uint64_t coldEvicted = coldCache_.enforceBudget(catalog_, residency_, currentFrame_);
    coldCache_.recalculateAdaptiveBudget(residency_);

    total.migrationsPerformed = rebal.migrationsPerformed;
    total.evictionsPerformed = rebal.evictionsPerformed + coldEvicted;
    totalMigrations_ += total.migrationsPerformed;
    totalEvictions_ += total.evictionsPerformed;
    return total;
}

bool BasicVramManager::setResourceMigrating(ResourceId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    return catalog_.mutateResource(id, [](ResourceDescriptor& d) {
        d.residency = ResidencyState::Migrating;
    });
}

bool BasicVramManager::forceMigrate(ResourceId id, ResidencyState targetState) {
    std::lock_guard<std::mutex> lock(mutex_);
    PlacementStats stats;
    bool ok = placement_.forceTransition(id, targetState, catalog_, residency_, currentFrame_, stats);
    if (ok) {
        totalMigrations_ += stats.migrationsPerformed;
        totalEvictions_ += stats.evictionsPerformed;
        coldCache_.recalculateAdaptiveBudget(residency_);
    }
    return ok;
}

bool BasicVramManager::forceEvict(ResourceId id) {
    return forceMigrate(id, ResidencyState::EvictedToSystemRam);
}

void BasicVramManager::setDynamicHeadroomRatio(double ratio) {
    std::lock_guard<std::mutex> lock(mutex_);
    residency_.setDynamicHeadroomRatio(ratio);
}

bool BasicVramManager::applyMipFallbackState(
    ResourceId id,
    uint32_t fallbackMips,
    uint64_t fallbackBytes,
    uint64_t frame) {
    std::lock_guard<std::mutex> lock(mutex_);
    bool ok = catalog_.mutateResource(id, [&](ResourceDescriptor& d) {
        d.residentFallbackMipLevels = fallbackMips;
        d.fallbackResidentBytes = fallbackBytes;
        d.residency = residency_.hasSecondaryPool()
            ? ResidencyState::ResidentSecondary
            : ResidencyState::EvictedToSystemRam;
        d.migrationCount++;
        d.lastMigratedFrame = frame;
    });
    if (ok) {
        totalMigrations_++;
        residency_.recalculateTrackedUsage(catalog_);
    }
    return ok;
}

bool BasicVramManager::restoreFromMipFallback(ResourceId id, uint64_t frame) {
    std::lock_guard<std::mutex> lock(mutex_);
    bool ok = catalog_.mutateResource(id, [&](ResourceDescriptor& d) {
        d.residentFallbackMipLevels = 0;
        d.fallbackResidentBytes = 0;
        d.residency = ResidencyState::ResidentPrimary;
        d.migrationCount++;
        d.lastMigratedFrame = frame;
    });
    if (ok) {
        totalMigrations_++;
        residency_.recalculateTrackedUsage(catalog_);
    }
    return ok;
}

void BasicVramManager::clearCatalog() {
    std::lock_guard<std::mutex> lock(mutex_);
    catalog_.clear();
    residency_.recalculateTrackedUsage(catalog_);
    coldCache_.recalculateAdaptiveBudget(residency_);
    Logger::info("VramManager", "Cleared resource catalog");
}

size_t BasicVramManager::seedTestWorkload(bool triggerHighPressure) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!residency_.hasPrimaryPool()) return 0;

    const GpuId primaryId = residency_.primaryGpuId();
    const auto secondaryId = residency_.secondaryGpuId();
    const auto* primaryPool = residency_.findPool(primaryId);
    const uint64_t budget = primaryPool ? primaryPool->osAvailableBudgetBytes : (2ULL * 1024 * 1024 * 1024);

    // Scale sample resource sizes relative to actual Primary GPU budget so it demonstrates
    // Local-first placement & pressure offloading cleanly on both 2 GB R9 270X and 6 GB GTX 1060!
    constexpr uint64_t kMB = 1024ULL * 1024ULL;
    const uint64_t unitMb = std::clamp<uint64_t>(budget / (32ULL * kMB), 32ULL, 256ULL);

    struct TemplateRes {
        const char* name;
        ResourceKind kind;
        const char* format;
        uint64_t sizeMb;
        uint32_t mips;
        ResourcePriority prio;
        bool shared;
        bool assignSecondary;
        uint64_t frameAge;
        uint64_t uses;
    };

    const std::vector<TemplateRes> items = {
        {"GBuffer_Albedo_RT",       ResourceKind::RenderTarget,  "RGBA8_UNORM",     unitMb * 2, 1,  ResourcePriority::CriticalCurrentFrame, false, false, 0,  120},
        {"ShadowMap_Cascade_4K",    ResourceKind::RenderTarget,  "D32_FLOAT",       unitMb * 2, 1,  ResourcePriority::HighActive,           false, false, 1,  85},
        {"Hero_Armor_Albedo_4K",    ResourceKind::Texture2D,     "BC7_UNORM",       unitMb * 2, 12, ResourcePriority::HighActive,           true,  false, 2,  64},
        {"Terrain_Cliff_Normal_4K", ResourceKind::Texture2D,     "BC5_UNORM",       unitMb * 3, 12, ResourcePriority::Normal,               false, false, 18, 22},
        {"City_Facade_Atlas_4K",    ResourceKind::Texture2D,     "BC7_UNORM",       unitMb * 3, 11, ResourcePriority::Normal,               false, true,  14, 19},
        {"Env_SkyProbe_Cube",       ResourceKind::TextureCube,   "RGBA16_FLOAT",    unitMb * 2, 9,  ResourcePriority::Normal,               true,  false, 10, 31},
        {"Cold_DistantForest_4K",   ResourceKind::Texture2D,     "BC1_UNORM",       unitMb * 3, 11, ResourcePriority::ColdCacheCandidate,   false, false, 95, 3},
        {"Cold_LegacyDecals_4K",    ResourceKind::Texture2D,     "BC7_UNORM",       unitMb * 3, 11, ResourcePriority::ColdCacheCandidate,   false, false, 120, 2},
        {"Cold_InteriorProps_4K",   ResourceKind::Texture2D,     "BC7_UNORM",       unitMb * 3, 11, ResourcePriority::ColdCacheCandidate,   false, false, 160, 1},
        {"Geometry_StaticMesh_VB",  ResourceKind::VertexBuffer,  "R32G32B32_FLOAT", unitMb * 2, 1,  ResourcePriority::HighActive,           false, false, 3,  90}
    };

    currentFrame_ += 20;
    size_t added = 0;

    for (const auto& t : items) {
        ResourceDescriptor d;
        d.name = t.name;
        d.kind = t.kind;
        d.format = t.format;
        d.sizeBytes = (triggerHighPressure ? (t.sizeMb * 2) : t.sizeMb) * kMB;
        d.mipLevels = t.mips;
        d.priority = t.prio;
        d.sharedByBothGpus = t.shared && secondaryId.has_value();
        d.assignedGpu = (t.assignSecondary && secondaryId.has_value()) ? *secondaryId : primaryId;
        d.lastUsedFrame = (currentFrame_ > t.frameAge) ? (currentFrame_ - t.frameAge) : 1;
        d.usageCount = t.uses;

        auto st = placement_.placeNewResource(d, catalog_, residency_, currentFrame_);
        totalMigrations_ += st.migrationsPerformed;
        totalEvictions_ += st.evictionsPerformed;

        catalog_.registerResource(d);
        residency_.recalculateTrackedUsage(catalog_);
        added++;
    }

    uint64_t coldEvicted = coldCache_.enforceBudget(catalog_, residency_, currentFrame_);
    auto rebal = placement_.rebalanceUnderPressure(catalog_, residency_, currentFrame_);
    totalMigrations_ += rebal.migrationsPerformed;
    totalEvictions_ += rebal.evictionsPerformed + coldEvicted;
    coldCache_.recalculateAdaptiveBudget(residency_);

    Logger::info("VramManager", "Seeded {} test resources (highPressure={}); migrations={}, evictions={}",
        added, triggerHighPressure ? "true" : "false", totalMigrations_, totalEvictions_);
    return added;
}

} // namespace cfr
