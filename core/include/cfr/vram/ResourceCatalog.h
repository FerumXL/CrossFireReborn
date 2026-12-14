#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

#include "cfr/vram/IResourceCatalog.h"
#include "cfr/vram/ResourceTypes.h"

namespace cfr {

// Thread-safe resource catalog with fast ID lookup, filtering by GPU/Residency/Priority,
// usage tracking (touchResource), and per-category byte accounting.
class ResourceCatalog final : public IResourceCatalog {
public:
    ResourceCatalog() = default;
    ~ResourceCatalog() override = default;

    ResourceId registerResource(const ResourceDescriptor& desc) override;
    bool unregisterResource(ResourceId id) override;
    std::optional<ResourceDescriptor> findResource(ResourceId id) const override;
    std::vector<ResourceDescriptor> listResources() const override;
    bool recordUsage(ResourceId id, uint64_t frameIndex) override;

    // Phase 2 extensions
    bool touchResource(ResourceId id, uint64_t currentFrame) { return recordUsage(id, currentFrame); }
    bool mutateResource(ResourceId id, const std::function<void(ResourceDescriptor&)>& mutator);
    void clear();
    size_t count() const;

    std::vector<ResourceDescriptor> filterByGpu(GpuId gpuId) const;
    std::vector<ResourceDescriptor> filterByResidency(ResidencyState state) const;
    std::vector<ResourceDescriptor> filterByPriority(ResourcePriority priority) const;

    void accumulatePoolBytes(
        GpuId primaryGpuId,
        std::optional<GpuId> secondaryGpuId,
        uint64_t& primaryActiveBytes,
        uint64_t& primaryColdBytes,
        uint64_t& secondaryActiveBytes,
        uint64_t& secondaryColdBytes) const;

private:
    mutable std::mutex mutex_;
    std::unordered_map<ResourceId, ResourceDescriptor> entries_;
    uint64_t nextId_ = 1;
};

} // namespace cfr
