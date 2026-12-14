#pragma once

#include <cstdint>

#include "cfr/vram/ResidencyManager.h"
#include "cfr/vram/ResourceCatalog.h"

namespace cfr {

// Dynamic Adaptive Cold Texture Cache (0 .. 1 GiB configurable ceiling):
// - Active resources always take priority
// - Automatically contracts adaptive ceiling as VRAM pressure rises
// - Evicts excess ColdCacheCandidate resources by LRU/LFU into System RAM
class AdaptiveColdTextureCache {
public:
    static constexpr uint64_t kDefaultMaxBytes = 1024ULL * 1024ULL * 1024ULL; // 1 GiB
    static constexpr uint64_t kHardUpperBoundBytes = 1024ULL * 1024ULL * 1024ULL;

    void setTargetMaxBytes(uint64_t maxBytes);
    uint64_t targetMaxBytes() const { return targetMaxBytes_; }
    uint64_t adaptiveBudgetBytes() const { return adaptiveBudgetBytes_; }

    // Recomputes adaptive ceiling based on real GPU pool budgets & VRAM pressure.
    uint64_t recalculateAdaptiveBudget(const ResidencyManager& residency);

    // Enforces adaptive budget by evicting least-recently / least-frequently used cold textures.
    // Returns number of resources evicted to System RAM.
    uint64_t enforceBudget(
        ResourceCatalog& catalog,
        ResidencyManager& residency,
        uint64_t currentFrame);

private:
    uint64_t targetMaxBytes_ = kDefaultMaxBytes;
    uint64_t adaptiveBudgetBytes_ = 0;
};

} // namespace cfr
