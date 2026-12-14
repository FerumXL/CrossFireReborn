#pragma once

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "cfr/common/Types.h"
#include "cfr/hardware/GpuInfo.h"

namespace cfr {

struct VulkanGpuDevice {
    bool valid = false;
    GpuId logicalGpuId = kInvalidGpuId;
    std::string deviceName;
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    uint32_t apiVersion = 0;

    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue transferQueue = VK_NULL_HANDLE;
    uint32_t transferQueueFamilyIndex = UINT32_MAX;
    std::string queueTypeName = "Н/Д";
    VkCommandPool commandPool = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memProps{};

    // Device-level function pointers
    PFN_vkDestroyDevice pfnDestroyDevice = nullptr;
    PFN_vkGetDeviceQueue pfnGetDeviceQueue = nullptr;
    PFN_vkDeviceWaitIdle pfnDeviceWaitIdle = nullptr;
    PFN_vkCreateCommandPool pfnCreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool pfnDestroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers pfnAllocateCommandBuffers = nullptr;
    PFN_vkFreeCommandBuffers pfnFreeCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer pfnBeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer pfnEndCommandBuffer = nullptr;
    PFN_vkResetCommandBuffer pfnResetCommandBuffer = nullptr;
    PFN_vkCmdCopyBuffer pfnCmdCopyBuffer = nullptr;
    PFN_vkQueueSubmit pfnQueueSubmit = nullptr;
    PFN_vkCreateFence pfnCreateFence = nullptr;
    PFN_vkDestroyFence pfnDestroyFence = nullptr;
    PFN_vkWaitForFences pfnWaitForFences = nullptr;
    PFN_vkResetFences pfnResetFences = nullptr;
    PFN_vkCreateBuffer pfnCreateBuffer = nullptr;
    PFN_vkDestroyBuffer pfnDestroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements pfnGetBufferMemoryRequirements = nullptr;
    PFN_vkAllocateMemory pfnAllocateMemory = nullptr;
    PFN_vkFreeMemory pfnFreeMemory = nullptr;
    PFN_vkBindBufferMemory pfnBindBufferMemory = nullptr;
    PFN_vkMapMemory pfnMapMemory = nullptr;
    PFN_vkUnmapMemory pfnUnmapMemory = nullptr;
    PFN_vkInvalidateMappedMemoryRanges pfnInvalidateMappedMemoryRanges = nullptr;
    PFN_vkFlushMappedMemoryRanges pfnFlushMappedMemoryRanges = nullptr;

    // Queue submission lock (VkQueue is externally synchronized)
    mutable std::mutex queueMutex;
};

struct VulkanPeerGroupDevice {
    bool valid = false;
    bool peerCopySrcSupported = false;
    bool peerCopyDstSupported = false;
    uint32_t deviceCount = 0;
    VkPhysicalDevice physDevices[2]{VK_NULL_HANDLE, VK_NULL_HANDLE};

    VulkanGpuDevice logical{};
    PFN_vkBindBufferMemory2 pfnBindBufferMemory2 = nullptr;
    PFN_vkCmdSetDeviceMask pfnCmdSetDeviceMask = nullptr;
    PFN_vkGetDeviceGroupPeerMemoryFeatures pfnGetPeerFeatures = nullptr;
};

struct VulkanBufferAllocation {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint64_t sizeBytes = 0;
    void* mappedPtr = nullptr;
    bool hostCoherent = false;
    bool hostCached = false;
    uint32_t memoryTypeIndex = UINT32_MAX;
};

// Lightweight dynamic Vulkan 1.0/1.1/1.2 context for TransferEngine & P2PProbe.
// Loads vulkan-1.dll dynamically (no static SDK dependency, GCN 1.0 compatible).
class VulkanContext {
public:
    VulkanContext() = default;
    ~VulkanContext();

    VulkanContext(const VulkanContext&) = delete;
    VulkanContext& operator=(const VulkanContext&) = delete;

    bool initialize(const std::vector<GpuInfo>& hardwareGpus);
    void shutdown();

    bool isInitialized() const { return initialized_; }
    bool hasPrimary() const { return primary_.valid; }
    bool hasSecondary() const { return secondary_.valid; }
    bool hasPeerDeviceGroup() const { return peerGroup_.valid; }

    // Executes a real cross-GPU P2P copy inside a Vulkan Linked Device Group (CrossFire / LDA)
    // using VK_MEMORY_ALLOCATE_DEVICE_MASK_BIT + vkBindBufferMemory2 + VkDeviceGroupSubmitInfo + VkFence.
    // Returns false cleanly if no Linked Device Group is available (caller falls back to System RAM Staging).
    bool executePeerGroupCopySync(
        uint32_t srcDeviceIndex,
        uint32_t dstDeviceIndex,
        uint64_t sizeBytes,
        bool verifyIntegrity,
        double& outDurationMs,
        double& outFenceWaitMs,
        bool& outIntegrityVerified,
        std::string& outError) const;

    VulkanGpuDevice* primaryDevice() { return primary_.valid ? &primary_ : nullptr; }
    VulkanGpuDevice* secondaryDevice() { return secondary_.valid ? &secondary_ : nullptr; }
    const VulkanGpuDevice* primaryDevice() const { return primary_.valid ? &primary_ : nullptr; }
    const VulkanGpuDevice* secondaryDevice() const { return secondary_.valid ? &secondary_ : nullptr; }

    VulkanGpuDevice* deviceBySlot(int slot) {
        if (slot == 0) return primaryDevice();
        if (slot == 1) return secondaryDevice();
        return nullptr;
    }

    VkInstance instance() const { return instance_; }
    uint32_t requestedApiVersion() const { return requestedApiVersion_; }
    PFN_vkGetInstanceProcAddr getInstanceProcAddr() const { return pfnGetInstanceProcAddr_; }
    PFN_vkGetDeviceProcAddr getDeviceProcAddr() const { return pfnGetDeviceProcAddr_; }
    const std::string& lastError() const { return lastError_; }

    // Memory & Buffer helpers
    static uint32_t findMemoryTypeIndex(
        const VkPhysicalDeviceMemoryProperties& memProps,
        uint32_t typeBits,
        VkMemoryPropertyFlags requiredFlags,
        VkMemoryPropertyFlags preferredFlags = 0);

    bool allocateBuffer(
        VulkanGpuDevice& gpu,
        uint64_t sizeBytes,
        VkBufferUsageFlags usage,
        VkMemoryPropertyFlags requiredProps,
        VkMemoryPropertyFlags preferredProps,
        bool mapPersistently,
        VulkanBufferAllocation& outAlloc) const;

    void freeBuffer(VulkanGpuDevice& gpu, VulkanBufferAllocation& alloc) const;

    // Executes a real vkCmdCopyBuffer + vkQueueSubmit + vkWaitForFences and returns fence wait duration in ms.
    bool copyBufferSyncFence(
        VulkanGpuDevice& gpu,
        VkBuffer srcBuffer,
        uint64_t srcOffset,
        VkBuffer dstBuffer,
        uint64_t dstOffset,
        uint64_t sizeBytes,
        double& outFenceWaitMs,
        std::string& outError) const;

private:
    bool createLogicalDeviceForPhysical(
        VkPhysicalDevice physDev,
        const GpuInfo* matchedHw,
        VulkanGpuDevice& outGpu);
    void destroyLogicalDevice(VulkanGpuDevice& gpu);
    void initializePeerDeviceGroup();
    void destroyPeerDeviceGroup();

    void* vkModule_ = nullptr; // HMODULE
    bool initialized_ = false;
    uint32_t requestedApiVersion_ = VK_API_VERSION_1_0;
    VkInstance instance_ = VK_NULL_HANDLE;
    std::string lastError_;

    PFN_vkGetInstanceProcAddr pfnGetInstanceProcAddr_ = nullptr;
    PFN_vkGetDeviceProcAddr pfnGetDeviceProcAddr_ = nullptr;
    PFN_vkDestroyInstance pfnDestroyInstance_ = nullptr;
    PFN_vkEnumeratePhysicalDevices pfnEnumeratePhysicalDevices_ = nullptr;
    PFN_vkGetPhysicalDeviceProperties pfnGetPhysicalDeviceProperties_ = nullptr;
    PFN_vkGetPhysicalDeviceProperties2 pfnGetPhysicalDeviceProperties2_ = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties pfnGetPhysicalDeviceMemoryProperties_ = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties pfnGetPhysicalDeviceQueueFamilyProperties_ = nullptr;
    PFN_vkCreateDevice pfnCreateDevice_ = nullptr;

    VulkanGpuDevice primary_;
    VulkanGpuDevice secondary_;
    VulkanPeerGroupDevice peerGroup_;
};

} // namespace cfr
