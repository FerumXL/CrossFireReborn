#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "cfr/transfer/VulkanContext.h"

namespace cfr {

struct ComputePushConstants {
    uint32_t dstWidth = 0;
    uint32_t dstHeight = 0;
    uint32_t srcWidth = 0;
    uint32_t srcHeight = 0;
    uint32_t yOffset = 0;
    uint32_t frameIndex = 0;
    uint32_t iterations = 16;
    float sharpness = 0.75f;
};

// Dynamically loaded Vulkan 1.0/1.1 Compute Pipeline wrapper (GCN 1.0 compatible — no Vulkan 1.3+).
// Creates its own compute queue/command pool on the target physical device and executes SPIR-V 1.0 shaders.
class VulkanComputeRunner {
public:
    VulkanComputeRunner() = default;
    ~VulkanComputeRunner();

    VulkanComputeRunner(const VulkanComputeRunner&) = delete;
    VulkanComputeRunner& operator=(const VulkanComputeRunner&) = delete;

    bool initialize(const VulkanContext& vkCtx, int gpuSlot);
    void shutdown();

    bool isValid() const { return valid_; }
    const std::string& deviceName() const { return deviceName_; }
    const std::string& lastError() const { return lastError_; }

    bool allocateDeviceBuffer(uint64_t sizeBytes, VulkanBufferAllocation& outAlloc) const;
    bool allocateStagingBuffer(uint64_t sizeBytes, bool isReadback, VulkanBufferAllocation& outAlloc) const;
    void freeBuffer(VulkanBufferAllocation& alloc) const;

    // Dispatches procedural 3D/wave shader writing RGBA8 pixels into dstBuffer (for rows [yOffset..yOffset+rows)).
    bool dispatchScene(
        VkBuffer dstBuffer,
        uint64_t dstBytes,
        const ComputePushConstants& pc,
        uint32_t rowsToRender,
        double& outDurationMs);

    // Dispatches FSR 1.0 Pass 1 (EASU: Edge-Adaptive Spatial Upsampling) srcBuffer -> dstBuffer.
    bool dispatchFsr1Easu(
        VkBuffer srcBuffer,
        uint64_t srcBytes,
        VkBuffer dstBuffer,
        uint64_t dstBytes,
        const ComputePushConstants& pc,
        double& outDurationMs);

    // Dispatches FSR 1.0 Pass 2 (RCAS: Robust Contrast-Adaptive Sharpening) srcBuffer -> dstBuffer.
    bool dispatchFsr1Rcas(
        VkBuffer srcBuffer,
        uint64_t srcBytes,
        VkBuffer dstBuffer,
        uint64_t dstBytes,
        const ComputePushConstants& pc,
        double& outDurationMs);

    // Custom compute pipelines (same two-storage-buffer interface and push constants as the built-in ones).
    // Returns a pipeline id >= 0, or -1 on failure.
    int addCustomPipeline(const uint32_t* spirv, size_t wordCount);
    bool dispatchCustom(
        int pipelineId,
        VkBuffer srcBuffer,
        uint64_t srcBytes,
        VkBuffer dstBuffer,
        uint64_t dstBytes,
        const ComputePushConstants& pc,
        uint32_t groupCountX,
        uint32_t groupCountY,
        double& outDurationMs);
    uint64_t maxStorageBufferRange() const { return maxStorageRange_; }
    uint64_t deviceLocalHeapBytes() const;

    bool copyBufferSync(
        VkBuffer srcBuffer,
        uint64_t srcOffset,
        VkBuffer dstBuffer,
        uint64_t dstOffset,
        uint64_t sizeBytes,
        double& outDurationMs);

private:
    bool createPipelineFromSpirv(const std::vector<uint32_t>& spirv, VkPipeline& outPipeline);
    bool dispatchPipelineInternal(
        VkPipeline pipeline,
        VkBuffer srcBuffer,
        uint64_t srcBytes,
        VkBuffer dstBuffer,
        uint64_t dstBytes,
        const ComputePushConstants& pc,
        uint32_t groupCountX,
        uint32_t groupCountY,
        double& outDurationMs);

    static std::vector<uint32_t> buildSceneSpirv();
    static std::vector<uint32_t> buildEasuSpirv();
    static std::vector<uint32_t> buildRcasSpirv();

    bool valid_ = false;
    std::string deviceName_;
    std::string lastError_;

    VkPhysicalDevice physDev_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue computeQueue_ = VK_NULL_HANDLE;
    uint32_t computeQueueFamily_ = UINT32_MAX;
    VkCommandPool cmdPool_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memProps_{};

    VkDescriptorSetLayout descSetLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool descPool_ = VK_NULL_HANDLE;
    VkDescriptorSet descSet_ = VK_NULL_HANDLE;

    VkPipeline scenePipeline_ = VK_NULL_HANDLE;
    VkPipeline easuPipeline_ = VK_NULL_HANDLE;
    VkPipeline rcasPipeline_ = VK_NULL_HANDLE;
    std::vector<VkPipeline> customPipelines_;
    uint64_t maxStorageRange_ = 0;

    mutable std::mutex mutex_;

    // Device function pointers
    PFN_vkDestroyDevice pfnDestroyDevice_ = nullptr;
    PFN_vkGetDeviceQueue pfnGetDeviceQueue_ = nullptr;
    PFN_vkDeviceWaitIdle pfnDeviceWaitIdle_ = nullptr;
    PFN_vkCreateCommandPool pfnCreateCommandPool_ = nullptr;
    PFN_vkDestroyCommandPool pfnDestroyCommandPool_ = nullptr;
    PFN_vkAllocateCommandBuffers pfnAllocateCommandBuffers_ = nullptr;
    PFN_vkFreeCommandBuffers pfnFreeCommandBuffers_ = nullptr;
    PFN_vkBeginCommandBuffer pfnBeginCommandBuffer_ = nullptr;
    PFN_vkEndCommandBuffer pfnEndCommandBuffer_ = nullptr;
    PFN_vkCmdBindPipeline pfnCmdBindPipeline_ = nullptr;
    PFN_vkCmdBindDescriptorSets pfnCmdBindDescriptorSets_ = nullptr;
    PFN_vkCmdPushConstants pfnCmdPushConstants_ = nullptr;
    PFN_vkCmdDispatch pfnCmdDispatch_ = nullptr;
    PFN_vkCmdCopyBuffer pfnCmdCopyBuffer_ = nullptr;
    PFN_vkQueueSubmit pfnQueueSubmit_ = nullptr;
    PFN_vkCreateFence pfnCreateFence_ = nullptr;
    PFN_vkDestroyFence pfnDestroyFence_ = nullptr;
    PFN_vkWaitForFences pfnWaitForFences_ = nullptr;
    PFN_vkCreateBuffer pfnCreateBuffer_ = nullptr;
    PFN_vkDestroyBuffer pfnDestroyBuffer_ = nullptr;
    PFN_vkGetBufferMemoryRequirements pfnGetBufferMemoryRequirements_ = nullptr;
    PFN_vkAllocateMemory pfnAllocateMemory_ = nullptr;
    PFN_vkFreeMemory pfnFreeMemory_ = nullptr;
    PFN_vkBindBufferMemory pfnBindBufferMemory_ = nullptr;
    PFN_vkMapMemory pfnMapMemory_ = nullptr;
    PFN_vkUnmapMemory pfnUnmapMemory_ = nullptr;
    PFN_vkCreateShaderModule pfnCreateShaderModule_ = nullptr;
    PFN_vkDestroyShaderModule pfnDestroyShaderModule_ = nullptr;
    PFN_vkCreateDescriptorSetLayout pfnCreateDescriptorSetLayout_ = nullptr;
    PFN_vkDestroyDescriptorSetLayout pfnDestroyDescriptorSetLayout_ = nullptr;
    PFN_vkCreatePipelineLayout pfnCreatePipelineLayout_ = nullptr;
    PFN_vkDestroyPipelineLayout pfnDestroyPipelineLayout_ = nullptr;
    PFN_vkCreateComputePipelines pfnCreateComputePipelines_ = nullptr;
    PFN_vkDestroyPipeline pfnDestroyPipeline_ = nullptr;
    PFN_vkCreateDescriptorPool pfnCreateDescriptorPool_ = nullptr;
    PFN_vkDestroyDescriptorPool pfnDestroyDescriptorPool_ = nullptr;
    PFN_vkAllocateDescriptorSets pfnAllocateDescriptorSets_ = nullptr;
    PFN_vkUpdateDescriptorSets pfnUpdateDescriptorSets_ = nullptr;
};

} // namespace cfr
