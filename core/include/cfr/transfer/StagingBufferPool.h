#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

#include "cfr/transfer/VulkanContext.h"

namespace cfr {

struct PooledStagingBuffer {
    int gpuSlot = 0; // 0 = Primary, 1 = Secondary
    bool isReadback = false;
    bool inUse = false;
    VulkanBufferAllocation alloc;
};

// Reusable pool of Vulkan HOST_VISIBLE staging buffers in system RAM.
// Uses HOST_VISIBLE | HOST_COHERENT (+ HOST_CACHED preference for readback acceleration)
// and supports chunked streaming (4-16 MiB) to cap peak system RAM usage.
class StagingBufferPool {
public:
    explicit StagingBufferPool(VulkanContext& vkCtx);
    ~StagingBufferPool();

    StagingBufferPool(const StagingBufferPool&) = delete;
    StagingBufferPool& operator=(const StagingBufferPool&) = delete;

    // Acquires a persistently mapped staging buffer of at least `minSizeBytes`.
    // Returns nullptr if allocation fails. Must be returned via `release()`.
    PooledStagingBuffer* acquire(int gpuSlot, uint64_t minSizeBytes, bool isReadback);
    void release(PooledStagingBuffer* buffer);

    void destroyAll();

    uint32_t allocatedCount() const;
    uint64_t allocatedBytes() const;

private:
    VulkanContext& vkCtx_;
    mutable std::mutex mutex_;
    std::vector<PooledStagingBuffer*> pool_;
};

} // namespace cfr
