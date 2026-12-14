#include "cfr/vram/ResourceCatalog.h"

namespace cfr {

ResourceId ResourceCatalog::registerResource(const ResourceDescriptor& desc) {
    std::lock_guard<std::mutex> lock(mutex_);
    ResourceDescriptor copy = desc;
    copy.id = nextId_++;
    ResourceId id = copy.id;
    entries_.emplace(id, std::move(copy));
    return id;
}

bool ResourceCatalog::unregisterResource(ResourceId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.erase(id) > 0;
}

std::optional<ResourceDescriptor> ResourceCatalog::findResource(ResourceId id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(id);
    if (it == entries_.end()) return std::nullopt;
    return it->second;
}

std::vector<ResourceDescriptor> ResourceCatalog::listResources() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ResourceDescriptor> out;
    out.reserve(entries_.size());
    for (const auto& [id, res] : entries_) {
        (void)id;
        out.push_back(res);
    }
    return out;
}

bool ResourceCatalog::recordUsage(ResourceId id, uint64_t frameIndex) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(id);
    if (it == entries_.end()) return false;
    it->second.lastUsedFrame = frameIndex;
    it->second.usageCount++;
    return true;
}

bool ResourceCatalog::mutateResource(ResourceId id, const std::function<void(ResourceDescriptor&)>& mutator) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(id);
    if (it == entries_.end()) return false;
    mutator(it->second);
    return true;
}

void ResourceCatalog::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
}

size_t ResourceCatalog::count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

std::vector<ResourceDescriptor> ResourceCatalog::filterByGpu(GpuId gpuId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ResourceDescriptor> out;
    for (const auto& [id, res] : entries_) {
        (void)id;
        if (res.assignedGpu == gpuId) {
            out.push_back(res);
        }
    }
    return out;
}

std::vector<ResourceDescriptor> ResourceCatalog::filterByResidency(ResidencyState state) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ResourceDescriptor> out;
    for (const auto& [id, res] : entries_) {
        (void)id;
        if (res.residency == state) {
            out.push_back(res);
        }
    }
    return out;
}

std::vector<ResourceDescriptor> ResourceCatalog::filterByPriority(ResourcePriority priority) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ResourceDescriptor> out;
    for (const auto& [id, res] : entries_) {
        (void)id;
        if (res.priority == priority) {
            out.push_back(res);
        }
    }
    return out;
}

void ResourceCatalog::accumulatePoolBytes(
    GpuId primaryGpuId,
    std::optional<GpuId> secondaryGpuId,
    uint64_t& primaryActiveBytes,
    uint64_t& primaryColdBytes,
    uint64_t& secondaryActiveBytes,
    uint64_t& secondaryColdBytes) const {
    std::lock_guard<std::mutex> lock(mutex_);
    primaryActiveBytes = 0;
    primaryColdBytes = 0;
    secondaryActiveBytes = 0;
    secondaryColdBytes = 0;

    (void)primaryGpuId;
    const bool hasSecondary = secondaryGpuId.has_value();

    for (const auto& [id, res] : entries_) {
        (void)id;
        const bool isCold = (res.priority == ResourcePriority::ColdCacheCandidate);
        switch (res.residency) {
            case ResidencyState::ResidentPrimary:
                if (isCold) primaryColdBytes += res.sizeBytes;
                else primaryActiveBytes += res.sizeBytes;
                break;

            case ResidencyState::ResidentSecondary:
                if (hasSecondary) {
                    if (isCold) secondaryColdBytes += res.sizeBytes;
                    else secondaryActiveBytes += res.sizeBytes;
                }
                // Account for minimal fallback mip levels still kept resident on Primary GPU
                if (res.fallbackResidentBytes > 0) {
                    primaryActiveBytes += res.fallbackResidentBytes;
                }
                break;

            case ResidencyState::MirroredBothGpus:
                if (isCold) {
                    primaryColdBytes += res.sizeBytes;
                    if (hasSecondary) secondaryColdBytes += res.sizeBytes;
                } else {
                    primaryActiveBytes += res.sizeBytes;
                    if (hasSecondary) secondaryActiveBytes += res.sizeBytes;
                }
                break;

            case ResidencyState::EvictedToSystemRam:
                // Only minimal fallback mip levels (if texture) remain on Primary GPU
                if (res.fallbackResidentBytes > 0) {
                    primaryActiveBytes += res.fallbackResidentBytes;
                }
                break;

            default:
                break;
        }
    }
}

} // namespace cfr
