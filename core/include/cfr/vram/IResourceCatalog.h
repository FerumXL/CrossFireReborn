#pragma once

#include <optional>
#include <vector>

#include "cfr/vram/ResourceTypes.h"

namespace cfr {

// Phase 1-2 interface for tracking resource metadata, residency, and access frequency.
class IResourceCatalog {
public:
    virtual ~IResourceCatalog() = default;

    virtual ResourceId registerResource(const ResourceDescriptor& desc) = 0;
    virtual bool unregisterResource(ResourceId id) = 0;
    virtual std::optional<ResourceDescriptor> findResource(ResourceId id) const = 0;
    virtual std::vector<ResourceDescriptor> listResources() const = 0;
    virtual bool recordUsage(ResourceId id, uint64_t frameIndex) = 0;
};

} // namespace cfr
