#include "cfr/transfer/StagingBufferPool.h"
#include "cfr/common/Logger.h"

namespace cfr {

StagingBufferPool::StagingBufferPool(VulkanContext& vkCtx)
    : vkCtx_(vkCtx) {}

StagingBufferPool::~StagingBufferPool() {
    destroyAll();
}

PooledStagingBuffer* StagingBufferPool::acquire(int gpuSlot, uint64_t minSizeBytes, bool isReadback) {
    if (minSizeBytes == 0) return nullptr;

    std::lock_guard<std::mutex> lock(mutex_);
    auto* gpu = vkCtx_.deviceBySlot(gpuSlot);
    if (!gpu || !gpu->valid) return nullptr;

    // 1) Look for an idle pooled buffer with matching slot, direction, and sufficient size
    PooledStagingBuffer* bestFit = nullptr;
    for (auto* entry : pool_) {
        if (!entry->inUse &&
            entry->gpuSlot == gpuSlot &&
            entry->isReadback == isReadback &&
            entry->alloc.sizeBytes >= minSizeBytes) {
            if (!bestFit || entry->alloc.sizeBytes < bestFit->alloc.sizeBytes) {
                bestFit = entry;
            }
        }
    }

    if (bestFit) {
        bestFit->inUse = true;
        return bestFit;
    }

    // 2) Allocate a new reusable staging buffer
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    const VkMemoryPropertyFlags required = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryPropertyFlags preferred = isReadback ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0;

    auto* entry = new PooledStagingBuffer();
    entry->gpuSlot = gpuSlot;
    entry->isReadback = isReadback;
    entry->inUse = true;

    if (!vkCtx_.allocateBuffer(*gpu, minSizeBytes, usage, required, preferred, true, entry->alloc)) {
        // Fallback without HOST_COHERENT if an exotic driver only offers non-coherent HOST_VISIBLE
        if (!vkCtx_.allocateBuffer(*gpu, minSizeBytes, usage, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, preferred, true, entry->alloc)) {
            delete entry;
            Logger::warn("StagingBufferPool", "Failed to allocate {} MB staging buffer on GPU slot {}",
                minSizeBytes / (1024 * 1024), gpuSlot);
            return nullptr;
        }
    }

    pool_.push_back(entry);
    return entry;
}

void StagingBufferPool::release(PooledStagingBuffer* buffer) {
    if (!buffer) return;
    std::lock_guard<std::mutex> lock(mutex_);
    buffer->inUse = false;
}

void StagingBufferPool::destroyAll() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto* entry : pool_) {
        if (auto* gpu = vkCtx_.deviceBySlot(entry->gpuSlot)) {
            vkCtx_.freeBuffer(*gpu, entry->alloc);
        }
        delete entry;
    }
    pool_.clear();
}

uint32_t StagingBufferPool::allocatedCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<uint32_t>(pool_.size());
}

uint64_t StagingBufferPool::allocatedBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t total = 0;
    for (const auto* entry : pool_) {
        total += entry->alloc.sizeBytes;
    }
    return total;
}

} // namespace cfr
