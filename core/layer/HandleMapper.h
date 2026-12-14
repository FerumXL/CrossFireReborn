#pragma once

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace cfr::layer {

struct MappedRangeInfo {
    void* hostPtr = nullptr;
    VkDeviceSize offset = 0;
    VkDeviceSize size = 0;
};

struct DirtyMemoryRange {
    VkDeviceMemory primaryMem = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    VkDeviceSize size = 0;
};

struct OffloadedMemoryRecord {
    VkDeviceMemory primaryMem = VK_NULL_HANDLE;
    VkDeviceMemory shadowMem = VK_NULL_HANDLE;
    VkBuffer shadowBackingBuf = VK_NULL_HANDLE;
    uint64_t sizeBytes = 0;
    bool residentOnShadow = false;
    bool isSpilloverProxy = false;
};

struct ShadowCmdBufferRecord {
    VkCommandBuffer shadowCmdBuf = VK_NULL_HANDLE;
    VkCommandPool primaryPool = VK_NULL_HANDLE;
    bool recording = false;
    bool unsupportedCommandEncountered = false;
    uint32_t mirroredCmdCount = 0;
};

// Thread-safe GPU 0 <-> GPU 1 handle mapping table for full Shadow AFR / Hybrid command mirroring,
// Dirty-Range memory tracking, and physical DEVICE_LOCAL VRAM spillover on GPU 1.
class HandleMapper {
public:
    // --- Buffers ---
    void mapBuffer(VkBuffer primary, VkBuffer shadow) {
        std::lock_guard<std::mutex> lk(mutex_);
        buffers_[primary] = shadow;
    }
    VkBuffer getShadowBuffer(VkBuffer primary) const {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = buffers_.find(primary);
        return it != buffers_.end() ? it->second : VK_NULL_HANDLE;
    }
    void unmapBuffer(VkBuffer primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        buffers_.erase(primary);
    }

    // --- Images & ImageViews ---
    void mapImage(VkImage primary, VkImage shadow) {
        std::lock_guard<std::mutex> lk(mutex_);
        images_[primary] = shadow;
    }
    VkImage getShadowImage(VkImage primary) const {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = images_.find(primary);
        return it != images_.end() ? it->second : VK_NULL_HANDLE;
    }
    void unmapImage(VkImage primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        images_.erase(primary);
    }

    void mapImageView(VkImageView primary, VkImageView shadow) {
        std::lock_guard<std::mutex> lk(mutex_);
        imageViews_[primary] = shadow;
    }
    VkImageView getShadowImageView(VkImageView primary) const {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = imageViews_.find(primary);
        return it != imageViews_.end() ? it->second : VK_NULL_HANDLE;
    }
    void unmapImageView(VkImageView primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        imageViews_.erase(primary);
    }

    // --- Samplers ---
    void mapSampler(VkSampler primary, VkSampler shadow) {
        std::lock_guard<std::mutex> lk(mutex_);
        samplers_[primary] = shadow;
    }
    VkSampler getShadowSampler(VkSampler primary) const {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = samplers_.find(primary);
        return it != samplers_.end() ? it->second : VK_NULL_HANDLE;
    }
    void unmapSampler(VkSampler primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        samplers_.erase(primary);
    }

    // --- Shaders ---
    void mapShader(VkShaderModule primary, VkShaderModule shadow) {
        std::lock_guard<std::mutex> lk(mutex_);
        shaders_[primary] = shadow;
    }
    VkShaderModule getShadowShader(VkShaderModule primary) const {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = shaders_.find(primary);
        return it != shaders_.end() ? it->second : VK_NULL_HANDLE;
    }
    void unmapShader(VkShaderModule primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        shaders_.erase(primary);
    }

    // --- Descriptor Set Layouts, Pipeline Layouts, Descriptor Pools & Sets ---
    void mapDescriptorSetLayout(VkDescriptorSetLayout primary, VkDescriptorSetLayout shadow) {
        std::lock_guard<std::mutex> lk(mutex_);
        dsls_[primary] = shadow;
    }
    VkDescriptorSetLayout getShadowDescriptorSetLayout(VkDescriptorSetLayout primary) const {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = dsls_.find(primary);
        return it != dsls_.end() ? it->second : VK_NULL_HANDLE;
    }
    void unmapDescriptorSetLayout(VkDescriptorSetLayout primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        dsls_.erase(primary);
    }

    void mapPipelineLayout(VkPipelineLayout primary, VkPipelineLayout shadow) {
        std::lock_guard<std::mutex> lk(mutex_);
        pipeLayouts_[primary] = shadow;
    }
    VkPipelineLayout getShadowPipelineLayout(VkPipelineLayout primary) const {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = pipeLayouts_.find(primary);
        return it != pipeLayouts_.end() ? it->second : VK_NULL_HANDLE;
    }
    void unmapPipelineLayout(VkPipelineLayout primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        pipeLayouts_.erase(primary);
    }

    void mapDescriptorPool(VkDescriptorPool primary, VkDescriptorPool shadow) {
        std::lock_guard<std::mutex> lk(mutex_);
        descPools_[primary] = shadow;
    }
    VkDescriptorPool getShadowDescriptorPool(VkDescriptorPool primary) const {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = descPools_.find(primary);
        return it != descPools_.end() ? it->second : VK_NULL_HANDLE;
    }
    void unmapDescriptorPool(VkDescriptorPool primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        descPools_.erase(primary);
    }

    void mapDescriptorSet(VkDescriptorSet primary, VkDescriptorSet shadow) {
        std::lock_guard<std::mutex> lk(mutex_);
        descSets_[primary] = shadow;
    }
    VkDescriptorSet getShadowDescriptorSet(VkDescriptorSet primary) const {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = descSets_.find(primary);
        return it != descSets_.end() ? it->second : VK_NULL_HANDLE;
    }
    void unmapDescriptorSet(VkDescriptorSet primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        descSets_.erase(primary);
    }

    // --- RenderPasses, Framebuffers, Pipelines ---
    void mapRenderPass(VkRenderPass primary, VkRenderPass shadow) {
        std::lock_guard<std::mutex> lk(mutex_);
        renderPasses_[primary] = shadow;
    }
    VkRenderPass getShadowRenderPass(VkRenderPass primary) const {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = renderPasses_.find(primary);
        return it != renderPasses_.end() ? it->second : VK_NULL_HANDLE;
    }
    void unmapRenderPass(VkRenderPass primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        renderPasses_.erase(primary);
    }

    void mapFramebuffer(VkFramebuffer primary, VkFramebuffer shadow) {
        std::lock_guard<std::mutex> lk(mutex_);
        framebuffers_[primary] = shadow;
    }
    VkFramebuffer getShadowFramebuffer(VkFramebuffer primary) const {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = framebuffers_.find(primary);
        return it != framebuffers_.end() ? it->second : VK_NULL_HANDLE;
    }
    void unmapFramebuffer(VkFramebuffer primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        framebuffers_.erase(primary);
    }

    void mapPipeline(VkPipeline primary, VkPipeline shadow) {
        std::lock_guard<std::mutex> lk(mutex_);
        pipelines_[primary] = shadow;
    }
    VkPipeline getShadowPipeline(VkPipeline primary) const {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = pipelines_.find(primary);
        return it != pipelines_.end() ? it->second : VK_NULL_HANDLE;
    }
    void unmapPipeline(VkPipeline primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        pipelines_.erase(primary);
    }

    // --- Command Pools & Command Buffers ---
    void mapCommandPool(VkCommandPool primary, VkCommandPool shadow) {
        std::lock_guard<std::mutex> lk(mutex_);
        cmdPools_[primary] = shadow;
    }
    VkCommandPool getShadowCommandPool(VkCommandPool primary) const {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = cmdPools_.find(primary);
        return it != cmdPools_.end() ? it->second : VK_NULL_HANDLE;
    }
    void unmapCommandPool(VkCommandPool primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        cmdPools_.erase(primary);
    }

    void mapCommandBuffer(VkCommandBuffer primary, const ShadowCmdBufferRecord& rec) {
        std::lock_guard<std::mutex> lk(mutex_);
        cmdBuffers_[primary] = rec;
    }
    bool getShadowCommandBuffer(VkCommandBuffer primary, ShadowCmdBufferRecord& out) const {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = cmdBuffers_.find(primary);
        if (it == cmdBuffers_.end()) return false;
        out = it->second;
        return true;
    }
    void updateCommandBufferState(VkCommandBuffer primary, bool recording, bool resetCounters = false) {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = cmdBuffers_.find(primary);
        if (it != cmdBuffers_.end()) {
            it->second.recording = recording;
            if (resetCounters) {
                it->second.unsupportedCommandEncountered = false;
                it->second.mirroredCmdCount = 0;
            }
        }
    }
    void incrementMirroredCmdCount(VkCommandBuffer primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = cmdBuffers_.find(primary);
        if (it != cmdBuffers_.end()) {
            it->second.mirroredCmdCount++;
        }
    }
    void markCommandBufferUnsupported(VkCommandBuffer primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = cmdBuffers_.find(primary);
        if (it != cmdBuffers_.end()) {
            it->second.unsupportedCommandEncountered = true;
        }
    }
    void unmapCommandBuffer(VkCommandBuffer primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        cmdBuffers_.erase(primary);
    }

    // --- Memory & Dirty-Range Tracking ---
    void mapMemory(VkDeviceMemory primary, VkDeviceMemory shadow) {
        std::lock_guard<std::mutex> lk(mutex_);
        memories_[primary] = shadow;
    }
    VkDeviceMemory getShadowMemory(VkDeviceMemory primary) const {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = memories_.find(primary);
        return it != memories_.end() ? it->second : VK_NULL_HANDLE;
    }
    void unmapMemoryHandle(VkDeviceMemory primary) {
        std::lock_guard<std::mutex> lk(mutex_);
        memories_.erase(primary);
        mappedRanges_.erase(primary);
    }

    void recordHostMap(VkDeviceMemory mem, void* ptr, VkDeviceSize offset, VkDeviceSize size) {
        std::lock_guard<std::mutex> lk(mutex_);
        mappedRanges_[mem] = MappedRangeInfo{ptr, offset, size};
    }
    void removeHostMap(VkDeviceMemory mem) {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = mappedRanges_.find(mem);
        if (it != mappedRanges_.end()) {
            // Unmapping a host-written range marks it dirty for incremental GPU 1 sync
            markDirtyLocked(mem, it->second.offset, it->second.size);
            mappedRanges_.erase(it);
        }
    }
    bool getHostMap(VkDeviceMemory mem, MappedRangeInfo& out) const {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = mappedRanges_.find(mem);
        if (it == mappedRanges_.end()) return false;
        out = it->second;
        return true;
    }

    void markDirtyRange(VkDeviceMemory mem, VkDeviceSize offset, VkDeviceSize size) {
        std::lock_guard<std::mutex> lk(mutex_);
        markDirtyLocked(mem, offset, size);
    }

    std::vector<DirtyMemoryRange> drainDirtyRanges() {
        std::lock_guard<std::mutex> lk(mutex_);
        std::vector<DirtyMemoryRange> out;
        out.swap(dirtyRanges_);
        return out;
    }

    size_t pendingDirtyRangeCount() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return dirtyRanges_.size();
    }

    // --- Offloaded / Spillover Memory Records ---
    void recordOffloadedMemory(const OffloadedMemoryRecord& rec) {
        std::lock_guard<std::mutex> lk(mutex_);
        offloaded_[rec.primaryMem] = rec;
    }
    bool takeOffloadedMemory(VkDeviceMemory primaryMem, OffloadedMemoryRecord& out) {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = offloaded_.find(primaryMem);
        if (it == offloaded_.end()) return false;
        out = it->second;
        offloaded_.erase(it);
        return true;
    }
    bool hasOffloadedMemory(VkDeviceMemory primaryMem) const {
        std::lock_guard<std::mutex> lk(mutex_);
        return offloaded_.find(primaryMem) != offloaded_.end();
    }

    // --- Telemetry Counts ---
    size_t bufferCount() const { std::lock_guard<std::mutex> lk(mutex_); return buffers_.size(); }
    size_t imageCount() const { std::lock_guard<std::mutex> lk(mutex_); return images_.size(); }
    size_t imageViewCount() const { std::lock_guard<std::mutex> lk(mutex_); return imageViews_.size(); }
    size_t samplerCount() const { std::lock_guard<std::mutex> lk(mutex_); return samplers_.size(); }
    size_t shaderCount() const { std::lock_guard<std::mutex> lk(mutex_); return shaders_.size(); }
    size_t pipelineCount() const { std::lock_guard<std::mutex> lk(mutex_); return pipelines_.size(); }
    size_t renderPassCount() const { std::lock_guard<std::mutex> lk(mutex_); return renderPasses_.size(); }
    size_t framebufferCount() const { std::lock_guard<std::mutex> lk(mutex_); return framebuffers_.size(); }
    size_t commandBufferCount() const { std::lock_guard<std::mutex> lk(mutex_); return cmdBuffers_.size(); }
    size_t offloadedCount() const { std::lock_guard<std::mutex> lk(mutex_); return offloaded_.size(); }

    void clear() {
        std::lock_guard<std::mutex> lk(mutex_);
        buffers_.clear();
        images_.clear();
        imageViews_.clear();
        samplers_.clear();
        shaders_.clear();
        dsls_.clear();
        pipeLayouts_.clear();
        descPools_.clear();
        descSets_.clear();
        renderPasses_.clear();
        framebuffers_.clear();
        pipelines_.clear();
        cmdPools_.clear();
        cmdBuffers_.clear();
        memories_.clear();
        mappedRanges_.clear();
        dirtyRanges_.clear();
        offloaded_.clear();
    }

private:
    void markDirtyLocked(VkDeviceMemory mem, VkDeviceSize offset, VkDeviceSize size) {
        if (mem == VK_NULL_HANDLE || size == 0) return;
        // Coalesce adjacent/overlapping ranges for the same VkDeviceMemory to avoid redundant transfers
        for (auto& existing : dirtyRanges_) {
            if (existing.primaryMem == mem) {
                if (existing.size == VK_WHOLE_SIZE || size == VK_WHOLE_SIZE) {
                    existing.offset = 0;
                    existing.size = VK_WHOLE_SIZE;
                    return;
                }
                VkDeviceSize exEnd = existing.offset + existing.size;
                VkDeviceSize newEnd = offset + size;
                if (offset <= exEnd && newEnd >= existing.offset) {
                    VkDeviceSize mergedStart = std::min(existing.offset, offset);
                    VkDeviceSize mergedEnd = std::max(exEnd, newEnd);
                    existing.offset = mergedStart;
                    existing.size = mergedEnd - mergedStart;
                    return;
                }
            }
        }
        // Cap pending list so pathological apps never blow up RAM
        if (dirtyRanges_.size() < 4096) {
            dirtyRanges_.push_back(DirtyMemoryRange{mem, offset, size});
        }
    }

    mutable std::mutex mutex_;
    std::unordered_map<VkBuffer, VkBuffer> buffers_;
    std::unordered_map<VkImage, VkImage> images_;
    std::unordered_map<VkImageView, VkImageView> imageViews_;
    std::unordered_map<VkSampler, VkSampler> samplers_;
    std::unordered_map<VkShaderModule, VkShaderModule> shaders_;
    std::unordered_map<VkDescriptorSetLayout, VkDescriptorSetLayout> dsls_;
    std::unordered_map<VkPipelineLayout, VkPipelineLayout> pipeLayouts_;
    std::unordered_map<VkDescriptorPool, VkDescriptorPool> descPools_;
    std::unordered_map<VkDescriptorSet, VkDescriptorSet> descSets_;
    std::unordered_map<VkRenderPass, VkRenderPass> renderPasses_;
    std::unordered_map<VkFramebuffer, VkFramebuffer> framebuffers_;
    std::unordered_map<VkPipeline, VkPipeline> pipelines_;
    std::unordered_map<VkCommandPool, VkCommandPool> cmdPools_;
    std::unordered_map<VkCommandBuffer, ShadowCmdBufferRecord> cmdBuffers_;
    std::unordered_map<VkDeviceMemory, VkDeviceMemory> memories_;
    std::unordered_map<VkDeviceMemory, MappedRangeInfo> mappedRanges_;
    std::vector<DirtyMemoryRange> dirtyRanges_;
    std::unordered_map<VkDeviceMemory, OffloadedMemoryRecord> offloaded_;
};

} // namespace cfr::layer
