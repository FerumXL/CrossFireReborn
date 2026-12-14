#include "cfr/transfer/VulkanContext.h"
#include "cfr/common/Logger.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <unordered_set>

namespace cfr {

namespace {

uint64_t luidBytesToU64(const uint8_t luid[VK_LUID_SIZE]) {
    uint64_t val = 0;
    std::memcpy(&val, luid, sizeof(uint64_t));
    return val;
}

} // namespace

VulkanContext::~VulkanContext() {
    shutdown();
}

bool VulkanContext::initialize(const std::vector<GpuInfo>& hardwareGpus) {
    shutdown();

    HMODULE mod = LoadLibraryW(L"vulkan-1.dll");
    if (!mod) {
        lastError_ = "vulkan-1.dll не найден в системе";
        Logger::warn("VulkanContext", "{}", lastError_);
        return false;
    }
    vkModule_ = mod;

    pfnGetInstanceProcAddr_ = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        GetProcAddress(mod, "vkGetInstanceProcAddr"));
    if (!pfnGetInstanceProcAddr_) {
        lastError_ = "vkGetInstanceProcAddr не найден";
        shutdown();
        return false;
    }

    auto pfnEnumInstVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        pfnGetInstanceProcAddr_(nullptr, "vkEnumerateInstanceVersion"));
    uint32_t loaderVer = VK_API_VERSION_1_0;
    if (pfnEnumInstVer && pfnEnumInstVer(&loaderVer) != VK_SUCCESS) {
        loaderVer = VK_API_VERSION_1_0;
    }

    // Keep Vulkan 1.1 target (fully compatible with GCN 1.0 R9 270X and modern GPUs; never require 1.3+)
    requestedApiVersion_ = (loaderVer >= VK_API_VERSION_1_1) ? VK_API_VERSION_1_1 : VK_API_VERSION_1_0;

    auto pfnEnumInstExts = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        pfnGetInstanceProcAddr_(nullptr, "vkEnumerateInstanceExtensionProperties"));
    auto pfnCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(
        pfnGetInstanceProcAddr_(nullptr, "vkCreateInstance"));
    if (!pfnCreateInstance) {
        lastError_ = "vkCreateInstance недоступен";
        shutdown();
        return false;
    }

    std::unordered_set<std::string> availExts;
    if (pfnEnumInstExts) {
        uint32_t cnt = 0;
        if (pfnEnumInstExts(nullptr, &cnt, nullptr) == VK_SUCCESS && cnt > 0) {
            std::vector<VkExtensionProperties> exts(cnt);
            if (pfnEnumInstExts(nullptr, &cnt, exts.data()) == VK_SUCCESS) {
                for (const auto& e : exts) availExts.insert(e.extensionName);
            }
        }
    }

    std::vector<const char*> enabledExts;
    if (requestedApiVersion_ == VK_API_VERSION_1_0) {
        if (availExts.count(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) {
            enabledExts.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
        }
        if (availExts.count(VK_KHR_DEVICE_GROUP_CREATION_EXTENSION_NAME)) {
            enabledExts.push_back(VK_KHR_DEVICE_GROUP_CREATION_EXTENSION_NAME);
        }
    }

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "CrossFire Reborn TransferEngine";
    appInfo.applicationVersion = VK_MAKE_API_VERSION(0, 0, 3, 0);
    appInfo.pEngineName = "CrossFireReborn";
    appInfo.engineVersion = VK_MAKE_API_VERSION(0, 0, 3, 0);
    appInfo.apiVersion = requestedApiVersion_;

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &appInfo;
    ci.enabledExtensionCount = static_cast<uint32_t>(enabledExts.size());
    ci.ppEnabledExtensionNames = enabledExts.empty() ? nullptr : enabledExts.data();

    VkResult res = pfnCreateInstance(&ci, nullptr, &instance_);
    if (res != VK_SUCCESS || instance_ == VK_NULL_HANDLE) {
        lastError_ = "vkCreateInstance failed (VkResult=" + std::to_string(static_cast<int>(res)) + ")";
        Logger::warn("VulkanContext", "{}", lastError_);
        shutdown();
        return false;
    }

    pfnDestroyInstance_ = reinterpret_cast<PFN_vkDestroyInstance>(
        pfnGetInstanceProcAddr_(instance_, "vkDestroyInstance"));
    pfnGetDeviceProcAddr_ = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
        pfnGetInstanceProcAddr_(instance_, "vkGetDeviceProcAddr"));
    pfnEnumeratePhysicalDevices_ = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
        pfnGetInstanceProcAddr_(instance_, "vkEnumeratePhysicalDevices"));
    pfnGetPhysicalDeviceProperties_ = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        pfnGetInstanceProcAddr_(instance_, "vkGetPhysicalDeviceProperties"));
    pfnGetPhysicalDeviceProperties2_ = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
        pfnGetInstanceProcAddr_(instance_, "vkGetPhysicalDeviceProperties2"));
    if (!pfnGetPhysicalDeviceProperties2_) {
        pfnGetPhysicalDeviceProperties2_ = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
            pfnGetInstanceProcAddr_(instance_, "vkGetPhysicalDeviceProperties2KHR"));
    }
    pfnGetPhysicalDeviceMemoryProperties_ = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        pfnGetInstanceProcAddr_(instance_, "vkGetPhysicalDeviceMemoryProperties"));
    pfnGetPhysicalDeviceQueueFamilyProperties_ = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        pfnGetInstanceProcAddr_(instance_, "vkGetPhysicalDeviceQueueFamilyProperties"));
    pfnCreateDevice_ = reinterpret_cast<PFN_vkCreateDevice>(
        pfnGetInstanceProcAddr_(instance_, "vkCreateDevice"));

    if (!pfnEnumeratePhysicalDevices_ || !pfnCreateDevice_ || !pfnGetDeviceProcAddr_) {
        lastError_ = "Обязательные функции Vulkan недоступны";
        shutdown();
        return false;
    }

    uint32_t physCount = 0;
    if (pfnEnumeratePhysicalDevices_(instance_, &physCount, nullptr) != VK_SUCCESS || physCount == 0) {
        lastError_ = "Vulkan не обнаружил физических GPU";
        Logger::warn("VulkanContext", "{}", lastError_);
        shutdown();
        return false;
    }

    std::vector<VkPhysicalDevice> physDevs(physCount);
    pfnEnumeratePhysicalDevices_(instance_, &physCount, physDevs.data());

    struct PhysEntry {
        VkPhysicalDevice handle = VK_NULL_HANDLE;
        VkPhysicalDeviceProperties props{};
        bool luidValid = false;
        uint64_t luidValue = 0;
        bool claimed = false;
    };

    std::vector<PhysEntry> entries;
    entries.reserve(physCount);
    for (auto pd : physDevs) {
        PhysEntry e;
        e.handle = pd;
        if (pfnGetPhysicalDeviceProperties2_) {
            VkPhysicalDeviceIDProperties idProps{};
            idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
            VkPhysicalDeviceProperties2 props2{};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            props2.pNext = &idProps;
            pfnGetPhysicalDeviceProperties2_(pd, &props2);
            e.props = props2.properties;
            if (idProps.deviceLUIDValid) {
                e.luidValid = true;
                e.luidValue = luidBytesToU64(idProps.deviceLUID);
            }
        } else if (pfnGetPhysicalDeviceProperties_) {
            pfnGetPhysicalDeviceProperties_(pd, &e.props);
        }
        entries.push_back(e);
    }

    auto findMatchingPhys = [&](const GpuInfo& hw) -> PhysEntry* {
        // 1) Exact LUID match
        if (hw.luid.highPart != 0 || hw.luid.lowPart != 0) {
            uint64_t hwLuid = (static_cast<uint64_t>(static_cast<uint32_t>(hw.luid.highPart)) << 32) |
                              static_cast<uint64_t>(hw.luid.lowPart);
            for (auto& e : entries) {
                if (!e.claimed && e.luidValid && e.luidValue == hwLuid) {
                    return &e;
                }
            }
        }
        // 2) Vendor + Device ID match
        for (auto& e : entries) {
            if (!e.claimed && e.props.vendorID == hw.vendorId && e.props.deviceID == hw.deviceId) {
                return &e;
            }
        }
        return nullptr;
    };

    const GpuInfo* hwPrimary = nullptr;
    const GpuInfo* hwSecondary = nullptr;
    for (const auto& g : hardwareGpus) {
        if (g.role == GpuRole::Primary && !hwPrimary) hwPrimary = &g;
        else if (g.role == GpuRole::Secondary && !hwSecondary) hwSecondary = &g;
    }

    if (hwPrimary) {
        if (auto* pe = findMatchingPhys(*hwPrimary)) {
            if (createLogicalDeviceForPhysical(pe->handle, hwPrimary, primary_)) {
                pe->claimed = true;
            }
        }
    }
    if (!primary_.valid) {
        // Fallback: pick first discrete GPU, else first available Vulkan physical device
        PhysEntry* fallback = nullptr;
        for (auto& e : entries) {
            if (!e.claimed && e.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
                fallback = &e;
                break;
            }
        }
        if (!fallback && !entries.empty()) fallback = &entries[0];
        if (fallback && createLogicalDeviceForPhysical(fallback->handle, hwPrimary, primary_)) {
            fallback->claimed = true;
        }
    }

    if (hwSecondary) {
        if (auto* pe = findMatchingPhys(*hwSecondary)) {
            if (createLogicalDeviceForPhysical(pe->handle, hwSecondary, secondary_)) {
                pe->claimed = true;
            }
        }
    } else if (entries.size() >= 2) {
        for (auto& e : entries) {
            if (!e.claimed) {
                if (createLogicalDeviceForPhysical(e.handle, nullptr, secondary_)) {
                    e.claimed = true;
                }
                break;
            }
        }
    }

    initialized_ = primary_.valid;
    if (initialized_) {
        initializePeerDeviceGroup();
        Logger::info("VulkanContext",
            "Initialized Transfer VulkanContext: Primary='{}' ({}) | Secondary='{}' ({}) | LinkedDeviceGroupP2P={}",
            primary_.deviceName, primary_.queueTypeName,
            secondary_.valid ? secondary_.deviceName : "None",
            secondary_.valid ? secondary_.queueTypeName : "N/A",
            peerGroup_.valid ? "ACTIVE" : "Unavailable");
    } else {
        lastError_ = "Не удалось создать логическое VkDevice для Primary GPU";
        Logger::warn("VulkanContext", "{}", lastError_);
    }
    return initialized_;
}

bool VulkanContext::createLogicalDeviceForPhysical(
    VkPhysicalDevice physDev,
    const GpuInfo* matchedHw,
    VulkanGpuDevice& outGpu) {
    outGpu.physicalDevice = physDev;
    outGpu.logicalGpuId = matchedHw ? matchedHw->id : kInvalidGpuId;

    VkPhysicalDeviceProperties props{};
    pfnGetPhysicalDeviceProperties_(physDev, &props);
    outGpu.deviceName = props.deviceName;
    outGpu.vendorId = props.vendorID;
    outGpu.deviceId = props.deviceID;
    outGpu.apiVersion = props.apiVersion;

    pfnGetPhysicalDeviceMemoryProperties_(physDev, &outGpu.memProps);

    uint32_t qCount = 0;
    pfnGetPhysicalDeviceQueueFamilyProperties_(physDev, &qCount, nullptr);
    if (qCount == 0) return false;
    std::vector<VkQueueFamilyProperties> qProps(qCount);
    pfnGetPhysicalDeviceQueueFamilyProperties_(physDev, &qCount, qProps.data());

    // Priority: 1) Dedicated Transfer queue (TRANSFER without GRAPHICS), 2) Compute queue, 3) Graphics queue
    uint32_t dedicatedTransferIdx = UINT32_MAX;
    uint32_t computeIdx = UINT32_MAX;
    uint32_t graphicsIdx = UINT32_MAX;

    for (uint32_t i = 0; i < qCount; ++i) {
        if (qProps[i].queueCount == 0) continue;
        const auto f = qProps[i].queueFlags;
        if ((f & VK_QUEUE_TRANSFER_BIT) && !(f & VK_QUEUE_GRAPHICS_BIT) && !(f & VK_QUEUE_COMPUTE_BIT)) {
            if (dedicatedTransferIdx == UINT32_MAX) dedicatedTransferIdx = i;
        } else if ((f & VK_QUEUE_COMPUTE_BIT) && !(f & VK_QUEUE_GRAPHICS_BIT)) {
            if (computeIdx == UINT32_MAX) computeIdx = i;
        }
        if (f & VK_QUEUE_GRAPHICS_BIT) {
            if (graphicsIdx == UINT32_MAX) graphicsIdx = i;
        }
    }

    if (dedicatedTransferIdx != UINT32_MAX) {
        outGpu.transferQueueFamilyIndex = dedicatedTransferIdx;
        outGpu.queueTypeName = "Dedicated Transfer";
    } else if (computeIdx != UINT32_MAX) {
        outGpu.transferQueueFamilyIndex = computeIdx;
        outGpu.queueTypeName = "Async Compute";
    } else if (graphicsIdx != UINT32_MAX) {
        outGpu.transferQueueFamilyIndex = graphicsIdx;
        outGpu.queueTypeName = "Graphics/Transfer";
    } else {
        return false;
    }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = outGpu.transferQueueFamilyIndex;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;

    VkResult res = pfnCreateDevice_(physDev, &dci, nullptr, &outGpu.device);
    if (res != VK_SUCCESS || outGpu.device == VK_NULL_HANDLE) {
        Logger::warn("VulkanContext", "vkCreateDevice failed for '{}' (VkResult={})",
            outGpu.deviceName, static_cast<int>(res));
        return false;
    }

    auto loadDevFn = [&](const char* name) {
        return pfnGetDeviceProcAddr_(outGpu.device, name);
    };

    outGpu.pfnDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(loadDevFn("vkDestroyDevice"));
    outGpu.pfnGetDeviceQueue = reinterpret_cast<PFN_vkGetDeviceQueue>(loadDevFn("vkGetDeviceQueue"));
    outGpu.pfnDeviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(loadDevFn("vkDeviceWaitIdle"));
    outGpu.pfnCreateCommandPool = reinterpret_cast<PFN_vkCreateCommandPool>(loadDevFn("vkCreateCommandPool"));
    outGpu.pfnDestroyCommandPool = reinterpret_cast<PFN_vkDestroyCommandPool>(loadDevFn("vkDestroyCommandPool"));
    outGpu.pfnAllocateCommandBuffers = reinterpret_cast<PFN_vkAllocateCommandBuffers>(loadDevFn("vkAllocateCommandBuffers"));
    outGpu.pfnFreeCommandBuffers = reinterpret_cast<PFN_vkFreeCommandBuffers>(loadDevFn("vkFreeCommandBuffers"));
    outGpu.pfnBeginCommandBuffer = reinterpret_cast<PFN_vkBeginCommandBuffer>(loadDevFn("vkBeginCommandBuffer"));
    outGpu.pfnEndCommandBuffer = reinterpret_cast<PFN_vkEndCommandBuffer>(loadDevFn("vkEndCommandBuffer"));
    outGpu.pfnResetCommandBuffer = reinterpret_cast<PFN_vkResetCommandBuffer>(loadDevFn("vkResetCommandBuffer"));
    outGpu.pfnCmdCopyBuffer = reinterpret_cast<PFN_vkCmdCopyBuffer>(loadDevFn("vkCmdCopyBuffer"));
    outGpu.pfnQueueSubmit = reinterpret_cast<PFN_vkQueueSubmit>(loadDevFn("vkQueueSubmit"));
    outGpu.pfnCreateFence = reinterpret_cast<PFN_vkCreateFence>(loadDevFn("vkCreateFence"));
    outGpu.pfnDestroyFence = reinterpret_cast<PFN_vkDestroyFence>(loadDevFn("vkDestroyFence"));
    outGpu.pfnWaitForFences = reinterpret_cast<PFN_vkWaitForFences>(loadDevFn("vkWaitForFences"));
    outGpu.pfnResetFences = reinterpret_cast<PFN_vkResetFences>(loadDevFn("vkResetFences"));
    outGpu.pfnCreateBuffer = reinterpret_cast<PFN_vkCreateBuffer>(loadDevFn("vkCreateBuffer"));
    outGpu.pfnDestroyBuffer = reinterpret_cast<PFN_vkDestroyBuffer>(loadDevFn("vkDestroyBuffer"));
    outGpu.pfnGetBufferMemoryRequirements = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(loadDevFn("vkGetBufferMemoryRequirements"));
    outGpu.pfnAllocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(loadDevFn("vkAllocateMemory"));
    outGpu.pfnFreeMemory = reinterpret_cast<PFN_vkFreeMemory>(loadDevFn("vkFreeMemory"));
    outGpu.pfnBindBufferMemory = reinterpret_cast<PFN_vkBindBufferMemory>(loadDevFn("vkBindBufferMemory"));
    outGpu.pfnMapMemory = reinterpret_cast<PFN_vkMapMemory>(loadDevFn("vkMapMemory"));
    outGpu.pfnUnmapMemory = reinterpret_cast<PFN_vkUnmapMemory>(loadDevFn("vkUnmapMemory"));
    outGpu.pfnInvalidateMappedMemoryRanges = reinterpret_cast<PFN_vkInvalidateMappedMemoryRanges>(loadDevFn("vkInvalidateMappedMemoryRanges"));
    outGpu.pfnFlushMappedMemoryRanges = reinterpret_cast<PFN_vkFlushMappedMemoryRanges>(loadDevFn("vkFlushMappedMemoryRanges"));

    if (!outGpu.pfnGetDeviceQueue || !outGpu.pfnCreateCommandPool || !outGpu.pfnCreateBuffer ||
        !outGpu.pfnAllocateMemory || !outGpu.pfnCmdCopyBuffer || !outGpu.pfnQueueSubmit ||
        !outGpu.pfnCreateFence || !outGpu.pfnWaitForFences) {
        destroyLogicalDevice(outGpu);
        return false;
    }

    outGpu.pfnGetDeviceQueue(outGpu.device, outGpu.transferQueueFamilyIndex, 0, &outGpu.transferQueue);

    VkCommandPoolCreateInfo poolCi{};
    poolCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolCi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    poolCi.queueFamilyIndex = outGpu.transferQueueFamilyIndex;

    if (outGpu.pfnCreateCommandPool(outGpu.device, &poolCi, nullptr, &outGpu.commandPool) != VK_SUCCESS) {
        destroyLogicalDevice(outGpu);
        return false;
    }

    outGpu.valid = true;
    return true;
}

void VulkanContext::destroyLogicalDevice(VulkanGpuDevice& gpu) {
    if (gpu.device != VK_NULL_HANDLE) {
        if (gpu.pfnDeviceWaitIdle) gpu.pfnDeviceWaitIdle(gpu.device);
        if (gpu.commandPool != VK_NULL_HANDLE && gpu.pfnDestroyCommandPool) {
            gpu.pfnDestroyCommandPool(gpu.device, gpu.commandPool, nullptr);
            gpu.commandPool = VK_NULL_HANDLE;
        }
        if (gpu.pfnDestroyDevice) {
            gpu.pfnDestroyDevice(gpu.device, nullptr);
        }
        gpu.device = VK_NULL_HANDLE;
    }
    gpu.valid = false;
}

void VulkanContext::shutdown() {
    destroyPeerDeviceGroup();
    destroyLogicalDevice(secondary_);
    destroyLogicalDevice(primary_);

    if (instance_ != VK_NULL_HANDLE && pfnDestroyInstance_) {
        pfnDestroyInstance_(instance_, nullptr);
        instance_ = VK_NULL_HANDLE;
    }
    if (vkModule_) {
        FreeLibrary(static_cast<HMODULE>(vkModule_));
        vkModule_ = nullptr;
    }
    initialized_ = false;
}

uint32_t VulkanContext::findMemoryTypeIndex(
    const VkPhysicalDeviceMemoryProperties& memProps,
    uint32_t typeBits,
    VkMemoryPropertyFlags requiredFlags,
    VkMemoryPropertyFlags preferredFlags) {
    // First pass: required + preferred
    if (preferredFlags != 0) {
        const VkMemoryPropertyFlags combined = requiredFlags | preferredFlags;
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) && ((memProps.memoryTypes[i].propertyFlags & combined) == combined)) {
                return i;
            }
        }
    }
    // Second pass: required only
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) && ((memProps.memoryTypes[i].propertyFlags & requiredFlags) == requiredFlags)) {
            return i;
        }
    }
    return UINT32_MAX;
}

bool VulkanContext::allocateBuffer(
    VulkanGpuDevice& gpu,
    uint64_t sizeBytes,
    VkBufferUsageFlags usage,
    VkMemoryPropertyFlags requiredProps,
    VkMemoryPropertyFlags preferredProps,
    bool mapPersistently,
    VulkanBufferAllocation& outAlloc) const {
    if (!gpu.valid || sizeBytes == 0) return false;

    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = sizeBytes;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    if (gpu.pfnCreateBuffer(gpu.device, &bci, nullptr, &outAlloc.buffer) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements memReq{};
    gpu.pfnGetBufferMemoryRequirements(gpu.device, outAlloc.buffer, &memReq);

    uint32_t memIdx = findMemoryTypeIndex(gpu.memProps, memReq.memoryTypeBits, requiredProps, preferredProps);
    if (memIdx == UINT32_MAX) {
        gpu.pfnDestroyBuffer(gpu.device, outAlloc.buffer, nullptr);
        outAlloc.buffer = VK_NULL_HANDLE;
        return false;
    }

    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = memReq.size;
    mai.memoryTypeIndex = memIdx;

    if (gpu.pfnAllocateMemory(gpu.device, &mai, nullptr, &outAlloc.memory) != VK_SUCCESS) {
        gpu.pfnDestroyBuffer(gpu.device, outAlloc.buffer, nullptr);
        outAlloc.buffer = VK_NULL_HANDLE;
        return false;
    }

    if (gpu.pfnBindBufferMemory(gpu.device, outAlloc.buffer, outAlloc.memory, 0) != VK_SUCCESS) {
        gpu.pfnFreeMemory(gpu.device, outAlloc.memory, nullptr);
        gpu.pfnDestroyBuffer(gpu.device, outAlloc.buffer, nullptr);
        outAlloc.memory = VK_NULL_HANDLE;
        outAlloc.buffer = VK_NULL_HANDLE;
        return false;
    }

    const auto props = gpu.memProps.memoryTypes[memIdx].propertyFlags;
    outAlloc.sizeBytes = sizeBytes;
    outAlloc.memoryTypeIndex = memIdx;
    outAlloc.hostCoherent = (props & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    outAlloc.hostCached = (props & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;

    if (mapPersistently) {
        if (gpu.pfnMapMemory(gpu.device, outAlloc.memory, 0, sizeBytes, 0, &outAlloc.mappedPtr) != VK_SUCCESS) {
            freeBuffer(gpu, outAlloc);
            return false;
        }
    }

    return true;
}

void VulkanContext::freeBuffer(VulkanGpuDevice& gpu, VulkanBufferAllocation& alloc) const {
    if (!gpu.valid) return;
    if (alloc.mappedPtr && alloc.memory != VK_NULL_HANDLE && gpu.pfnUnmapMemory) {
        gpu.pfnUnmapMemory(gpu.device, alloc.memory);
        alloc.mappedPtr = nullptr;
    }
    if (alloc.buffer != VK_NULL_HANDLE && gpu.pfnDestroyBuffer) {
        gpu.pfnDestroyBuffer(gpu.device, alloc.buffer, nullptr);
        alloc.buffer = VK_NULL_HANDLE;
    }
    if (alloc.memory != VK_NULL_HANDLE && gpu.pfnFreeMemory) {
        gpu.pfnFreeMemory(gpu.device, alloc.memory, nullptr);
        alloc.memory = VK_NULL_HANDLE;
    }
    alloc.sizeBytes = 0;
}

bool VulkanContext::copyBufferSyncFence(
    VulkanGpuDevice& gpu,
    VkBuffer srcBuffer,
    uint64_t srcOffset,
    VkBuffer dstBuffer,
    uint64_t dstOffset,
    uint64_t sizeBytes,
    double& outFenceWaitMs,
    std::string& outError) const {
    if (!gpu.valid || sizeBytes == 0) {
        outError = "Vulkan device is not initialized";
        return false;
    }

    std::lock_guard<std::mutex> lock(gpu.queueMutex);

    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = gpu.commandPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;

    VkCommandBuffer cmdBuf = VK_NULL_HANDLE;
    if (gpu.pfnAllocateCommandBuffers(gpu.device, &cbai, &cmdBuf) != VK_SUCCESS) {
        outError = "vkAllocateCommandBuffers failed";
        return false;
    }

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

    VkResult r = gpu.pfnBeginCommandBuffer(cmdBuf, &beginInfo);
    if (r != VK_SUCCESS) {
        gpu.pfnFreeCommandBuffers(gpu.device, gpu.commandPool, 1, &cmdBuf);
        outError = "vkBeginCommandBuffer failed";
        return false;
    }

    VkBufferCopy region{};
    region.srcOffset = srcOffset;
    region.dstOffset = dstOffset;
    region.size = sizeBytes;
    gpu.pfnCmdCopyBuffer(cmdBuf, srcBuffer, dstBuffer, 1, &region);

    r = gpu.pfnEndCommandBuffer(cmdBuf);
    if (r != VK_SUCCESS) {
        gpu.pfnFreeCommandBuffers(gpu.device, gpu.commandPool, 1, &cmdBuf);
        outError = "vkEndCommandBuffer failed";
        return false;
    }

    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    if (gpu.pfnCreateFence(gpu.device, &fci, nullptr, &fence) != VK_SUCCESS) {
        gpu.pfnFreeCommandBuffers(gpu.device, gpu.commandPool, 1, &cmdBuf);
        outError = "vkCreateFence failed";
        return false;
    }

    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmdBuf;

    auto t0 = std::chrono::steady_clock::now();
    r = gpu.pfnQueueSubmit(gpu.transferQueue, 1, &submit, fence);
    if (r == VK_SUCCESS) {
        // Wait up to 10 seconds for GPU DMA transfer fence
        r = gpu.pfnWaitForFences(gpu.device, 1, &fence, VK_TRUE, 10ULL * 1000ULL * 1000ULL * 1000ULL);
    }
    auto t1 = std::chrono::steady_clock::now();
    outFenceWaitMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    gpu.pfnDestroyFence(gpu.device, fence, nullptr);
    gpu.pfnFreeCommandBuffers(gpu.device, gpu.commandPool, 1, &cmdBuf);

    if (r != VK_SUCCESS) {
        outError = "vkQueueSubmit / vkWaitForFences failed (VkResult=" + std::to_string(static_cast<int>(r)) + ")";
        return false;
    }
    return true;
}

void VulkanContext::destroyPeerDeviceGroup() {
    destroyLogicalDevice(peerGroup_.logical);
    peerGroup_.valid = false;
    peerGroup_.peerCopySrcSupported = false;
    peerGroup_.peerCopyDstSupported = false;
    peerGroup_.deviceCount = 0;
    peerGroup_.physDevices[0] = VK_NULL_HANDLE;
    peerGroup_.physDevices[1] = VK_NULL_HANDLE;
    peerGroup_.pfnBindBufferMemory2 = nullptr;
    peerGroup_.pfnCmdSetDeviceMask = nullptr;
    peerGroup_.pfnGetPeerFeatures = nullptr;
}

void VulkanContext::initializePeerDeviceGroup() {
    destroyPeerDeviceGroup();
    if (instance_ == VK_NULL_HANDLE || !pfnGetInstanceProcAddr_ || !pfnCreateDevice_ || !pfnGetDeviceProcAddr_) {
        return;
    }

    auto pfnEnumGroups = reinterpret_cast<PFN_vkEnumeratePhysicalDeviceGroups>(
        pfnGetInstanceProcAddr_(instance_, "vkEnumeratePhysicalDeviceGroups"));
    if (!pfnEnumGroups) {
        pfnEnumGroups = reinterpret_cast<PFN_vkEnumeratePhysicalDeviceGroups>(
            pfnGetInstanceProcAddr_(instance_, "vkEnumeratePhysicalDeviceGroupsKHR"));
    }
    if (!pfnEnumGroups) return;

    uint32_t groupCount = 0;
    if (pfnEnumGroups(instance_, &groupCount, nullptr) != VK_SUCCESS || groupCount == 0) return;

    std::vector<VkPhysicalDeviceGroupProperties> groups(groupCount);
    for (auto& g : groups) {
        g.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES;
        g.pNext = nullptr;
    }
    if (pfnEnumGroups(instance_, &groupCount, groups.data()) != VK_SUCCESS) return;

    const VkPhysicalDeviceGroupProperties* multiGroup = nullptr;
    for (const auto& g : groups) {
        if (g.physicalDeviceCount >= 2) {
            multiGroup = &g;
            break;
        }
    }
    if (!multiGroup) return;

    // Choose best transfer/compute/graphics queue family on physicalDevices[0]
    uint32_t qCount = 0;
    pfnGetPhysicalDeviceQueueFamilyProperties_(multiGroup->physicalDevices[0], &qCount, nullptr);
    if (qCount == 0) return;
    std::vector<VkQueueFamilyProperties> qProps(qCount);
    pfnGetPhysicalDeviceQueueFamilyProperties_(multiGroup->physicalDevices[0], &qCount, qProps.data());

    uint32_t qIdx = 0;
    for (uint32_t i = 0; i < qCount; ++i) {
        if (qProps[i].queueCount == 0) continue;
        if ((qProps[i].queueFlags & VK_QUEUE_TRANSFER_BIT) && !(qProps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            qIdx = i;
            break;
        }
    }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = qIdx;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;

    VkDeviceGroupDeviceCreateInfo groupCi{};
    groupCi.sType = VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO;
    groupCi.physicalDeviceCount = 2;
    groupCi.pPhysicalDevices = multiGroup->physicalDevices;

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = &groupCi;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;

    VkDevice dev = VK_NULL_HANDLE;
    if (pfnCreateDevice_(multiGroup->physicalDevices[0], &dci, nullptr, &dev) != VK_SUCCESS || dev == VK_NULL_HANDLE) {
        return;
    }

    auto loadDevFn = [&](const char* name) { return pfnGetDeviceProcAddr_(dev, name); };

    auto& lg = peerGroup_.logical;
    lg.physicalDevice = multiGroup->physicalDevices[0];
    lg.device = dev;
    lg.transferQueueFamilyIndex = qIdx;
    lg.queueTypeName = "Linked Device Group P2P";
    pfnGetPhysicalDeviceMemoryProperties_(multiGroup->physicalDevices[0], &lg.memProps);

    lg.pfnDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(loadDevFn("vkDestroyDevice"));
    lg.pfnGetDeviceQueue = reinterpret_cast<PFN_vkGetDeviceQueue>(loadDevFn("vkGetDeviceQueue"));
    lg.pfnDeviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(loadDevFn("vkDeviceWaitIdle"));
    lg.pfnCreateCommandPool = reinterpret_cast<PFN_vkCreateCommandPool>(loadDevFn("vkCreateCommandPool"));
    lg.pfnDestroyCommandPool = reinterpret_cast<PFN_vkDestroyCommandPool>(loadDevFn("vkDestroyCommandPool"));
    lg.pfnAllocateCommandBuffers = reinterpret_cast<PFN_vkAllocateCommandBuffers>(loadDevFn("vkAllocateCommandBuffers"));
    lg.pfnFreeCommandBuffers = reinterpret_cast<PFN_vkFreeCommandBuffers>(loadDevFn("vkFreeCommandBuffers"));
    lg.pfnBeginCommandBuffer = reinterpret_cast<PFN_vkBeginCommandBuffer>(loadDevFn("vkBeginCommandBuffer"));
    lg.pfnEndCommandBuffer = reinterpret_cast<PFN_vkEndCommandBuffer>(loadDevFn("vkEndCommandBuffer"));
    lg.pfnResetCommandBuffer = reinterpret_cast<PFN_vkResetCommandBuffer>(loadDevFn("vkResetCommandBuffer"));
    lg.pfnCmdCopyBuffer = reinterpret_cast<PFN_vkCmdCopyBuffer>(loadDevFn("vkCmdCopyBuffer"));
    lg.pfnQueueSubmit = reinterpret_cast<PFN_vkQueueSubmit>(loadDevFn("vkQueueSubmit"));
    lg.pfnCreateFence = reinterpret_cast<PFN_vkCreateFence>(loadDevFn("vkCreateFence"));
    lg.pfnDestroyFence = reinterpret_cast<PFN_vkDestroyFence>(loadDevFn("vkDestroyFence"));
    lg.pfnWaitForFences = reinterpret_cast<PFN_vkWaitForFences>(loadDevFn("vkWaitForFences"));
    lg.pfnResetFences = reinterpret_cast<PFN_vkResetFences>(loadDevFn("vkResetFences"));
    lg.pfnCreateBuffer = reinterpret_cast<PFN_vkCreateBuffer>(loadDevFn("vkCreateBuffer"));
    lg.pfnDestroyBuffer = reinterpret_cast<PFN_vkDestroyBuffer>(loadDevFn("vkDestroyBuffer"));
    lg.pfnGetBufferMemoryRequirements = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(loadDevFn("vkGetBufferMemoryRequirements"));
    lg.pfnAllocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(loadDevFn("vkAllocateMemory"));
    lg.pfnFreeMemory = reinterpret_cast<PFN_vkFreeMemory>(loadDevFn("vkFreeMemory"));
    lg.pfnBindBufferMemory = reinterpret_cast<PFN_vkBindBufferMemory>(loadDevFn("vkBindBufferMemory"));
    lg.pfnMapMemory = reinterpret_cast<PFN_vkMapMemory>(loadDevFn("vkMapMemory"));
    lg.pfnUnmapMemory = reinterpret_cast<PFN_vkUnmapMemory>(loadDevFn("vkUnmapMemory"));

    peerGroup_.pfnBindBufferMemory2 = reinterpret_cast<PFN_vkBindBufferMemory2>(loadDevFn("vkBindBufferMemory2"));
    if (!peerGroup_.pfnBindBufferMemory2) {
        peerGroup_.pfnBindBufferMemory2 = reinterpret_cast<PFN_vkBindBufferMemory2>(loadDevFn("vkBindBufferMemory2KHR"));
    }
    peerGroup_.pfnCmdSetDeviceMask = reinterpret_cast<PFN_vkCmdSetDeviceMask>(loadDevFn("vkCmdSetDeviceMask"));
    if (!peerGroup_.pfnCmdSetDeviceMask) {
        peerGroup_.pfnCmdSetDeviceMask = reinterpret_cast<PFN_vkCmdSetDeviceMask>(loadDevFn("vkCmdSetDeviceMaskKHR"));
    }
    peerGroup_.pfnGetPeerFeatures = reinterpret_cast<PFN_vkGetDeviceGroupPeerMemoryFeatures>(
        loadDevFn("vkGetDeviceGroupPeerMemoryFeatures"));
    if (!peerGroup_.pfnGetPeerFeatures) {
        peerGroup_.pfnGetPeerFeatures = reinterpret_cast<PFN_vkGetDeviceGroupPeerMemoryFeatures>(
            loadDevFn("vkGetDeviceGroupPeerMemoryFeaturesKHR"));
    }

    if (!lg.pfnGetDeviceQueue || !lg.pfnCreateCommandPool || !lg.pfnCmdCopyBuffer ||
        !peerGroup_.pfnBindBufferMemory2 || !peerGroup_.pfnGetPeerFeatures) {
        destroyPeerDeviceGroup();
        return;
    }

    // Verify real peer copy features on DEVICE_LOCAL heap
    for (uint32_t heapIdx = 0; heapIdx < lg.memProps.memoryHeapCount; ++heapIdx) {
        if (!(lg.memProps.memoryHeaps[heapIdx].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
        VkPeerMemoryFeatureFlags flags01 = 0;
        VkPeerMemoryFeatureFlags flags10 = 0;
        peerGroup_.pfnGetPeerFeatures(dev, heapIdx, 0, 1, &flags01);
        peerGroup_.pfnGetPeerFeatures(dev, heapIdx, 1, 0, &flags10);
        if ((flags01 & VK_PEER_MEMORY_FEATURE_COPY_SRC_BIT) || (flags10 & VK_PEER_MEMORY_FEATURE_COPY_SRC_BIT)) {
            peerGroup_.peerCopySrcSupported = true;
        }
        if ((flags01 & VK_PEER_MEMORY_FEATURE_COPY_DST_BIT) || (flags10 & VK_PEER_MEMORY_FEATURE_COPY_DST_BIT)) {
            peerGroup_.peerCopyDstSupported = true;
        }
    }

    if (!peerGroup_.peerCopySrcSupported || !peerGroup_.peerCopyDstSupported) {
        destroyPeerDeviceGroup();
        return;
    }

    lg.pfnGetDeviceQueue(dev, qIdx, 0, &lg.transferQueue);
    VkCommandPoolCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.queueFamilyIndex = qIdx;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    if (lg.pfnCreateCommandPool(dev, &cpci, nullptr, &lg.commandPool) != VK_SUCCESS) {
        destroyPeerDeviceGroup();
        return;
    }

    peerGroup_.deviceCount = 2;
    peerGroup_.physDevices[0] = multiGroup->physicalDevices[0];
    peerGroup_.physDevices[1] = multiGroup->physicalDevices[1];
    lg.valid = true;
    peerGroup_.valid = true;
    Logger::info("VulkanContext", "Linked Device Group P2P initialized (2 linked GPUs, COPY_SRC + COPY_DST ready)");
}

bool VulkanContext::executePeerGroupCopySync(
    uint32_t srcDeviceIndex,
    uint32_t dstDeviceIndex,
    uint64_t sizeBytes,
    bool verifyIntegrity,
    double& outDurationMs,
    double& outFenceWaitMs,
    bool& outIntegrityVerified,
    std::string& outError) const {
    outDurationMs = 0.0;
    outFenceWaitMs = 0.0;
    outIntegrityVerified = false;

    if (!peerGroup_.valid || srcDeviceIndex >= peerGroup_.deviceCount || dstDeviceIndex >= peerGroup_.deviceCount) {
        outError = "Vulkan Linked Device Group P2P недоступен";
        return false;
    }

    const auto& lg = peerGroup_.logical;
    std::lock_guard<std::mutex> lock(lg.queueMutex);

    auto createDeviceMaskedBuffer = [&](uint32_t deviceIdx, VkBufferUsageFlags usage,
                                        VkMemoryPropertyFlags memFlags, VkBuffer& outBuf,
                                        VkDeviceMemory& outMem) -> bool {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = sizeBytes;
        bci.usage = usage;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (lg.pfnCreateBuffer(lg.device, &bci, nullptr, &outBuf) != VK_SUCCESS) return false;

        VkMemoryRequirements req{};
        lg.pfnGetBufferMemoryRequirements(lg.device, outBuf, &req);
        uint32_t memType = findMemoryTypeIndex(lg.memProps, req.memoryTypeBits, memFlags, 0);
        if (memType == UINT32_MAX) {
            lg.pfnDestroyBuffer(lg.device, outBuf, nullptr);
            outBuf = VK_NULL_HANDLE;
            return false;
        }

        VkMemoryAllocateFlagsInfo flagsInfo{};
        flagsInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
        flagsInfo.flags = VK_MEMORY_ALLOCATE_DEVICE_MASK_BIT;
        flagsInfo.deviceMask = (1u << deviceIdx);

        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.pNext = &flagsInfo;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = memType;
        if (lg.pfnAllocateMemory(lg.device, &mai, nullptr, &outMem) != VK_SUCCESS) {
            lg.pfnDestroyBuffer(lg.device, outBuf, nullptr);
            outBuf = VK_NULL_HANDLE;
            return false;
        }

        uint32_t bindIndices[2] = {deviceIdx, deviceIdx};
        VkBindBufferMemoryDeviceGroupInfo bindGroup{};
        bindGroup.sType = VK_STRUCTURE_TYPE_BIND_BUFFER_MEMORY_DEVICE_GROUP_INFO;
        bindGroup.deviceIndexCount = 2;
        bindGroup.pDeviceIndices = bindIndices;

        VkBindBufferMemoryInfo bindInfo{};
        bindInfo.sType = VK_STRUCTURE_TYPE_BIND_BUFFER_MEMORY_INFO;
        bindInfo.pNext = &bindGroup;
        bindInfo.buffer = outBuf;
        bindInfo.memory = outMem;
        bindInfo.memoryOffset = 0;

        if (peerGroup_.pfnBindBufferMemory2(lg.device, 1, &bindInfo) != VK_SUCCESS) {
            lg.pfnFreeMemory(lg.device, outMem, nullptr);
            lg.pfnDestroyBuffer(lg.device, outBuf, nullptr);
            outBuf = VK_NULL_HANDLE;
            outMem = VK_NULL_HANDLE;
            return false;
        }
        return true;
    };

    VkBuffer srcBuf = VK_NULL_HANDLE, dstBuf = VK_NULL_HANDLE;
    VkDeviceMemory srcMem = VK_NULL_HANDLE, dstMem = VK_NULL_HANDLE;

    auto cleanup = [&]() {
        if (srcBuf != VK_NULL_HANDLE) lg.pfnDestroyBuffer(lg.device, srcBuf, nullptr);
        if (srcMem != VK_NULL_HANDLE) lg.pfnFreeMemory(lg.device, srcMem, nullptr);
        if (dstBuf != VK_NULL_HANDLE) lg.pfnDestroyBuffer(lg.device, dstBuf, nullptr);
        if (dstMem != VK_NULL_HANDLE) lg.pfnFreeMemory(lg.device, dstMem, nullptr);
    };

    const VkBufferUsageFlags devUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (!createDeviceMaskedBuffer(srcDeviceIndex, devUsage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, srcBuf, srcMem) ||
        !createDeviceMaskedBuffer(dstDeviceIndex, devUsage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, dstBuf, dstMem)) {
        outError = "Не удалось выделить Device-Masked буферы в Linked Device Group";
        cleanup();
        return false;
    }

    auto submitMaskedCopy = [&](VkBuffer fromBuf, VkBuffer toBuf, uint32_t execDeviceMask, double& fenceMs) -> bool {
        VkCommandBufferAllocateInfo cbai{};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = lg.commandPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        if (lg.pfnAllocateCommandBuffers(lg.device, &cbai, &cmd) != VK_SUCCESS) return false;

        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        lg.pfnBeginCommandBuffer(cmd, &bi);
        if (peerGroup_.pfnCmdSetDeviceMask) {
            peerGroup_.pfnCmdSetDeviceMask(cmd, execDeviceMask);
        }
        VkBufferCopy region{};
        region.size = sizeBytes;
        lg.pfnCmdCopyBuffer(cmd, fromBuf, toBuf, 1, &region);
        lg.pfnEndCommandBuffer(cmd);

        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        VkFence fence = VK_NULL_HANDLE;
        if (lg.pfnCreateFence(lg.device, &fci, nullptr, &fence) != VK_SUCCESS) {
            lg.pfnFreeCommandBuffers(lg.device, lg.commandPool, 1, &cmd);
            return false;
        }

        VkDeviceGroupSubmitInfo dgSubmit{};
        dgSubmit.sType = VK_STRUCTURE_TYPE_DEVICE_GROUP_SUBMIT_INFO;
        dgSubmit.commandBufferCount = 1;
        dgSubmit.pCommandBufferDeviceMasks = &execDeviceMask;

        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.pNext = &dgSubmit;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;

        auto t0 = std::chrono::steady_clock::now();
        VkResult r = lg.pfnQueueSubmit(lg.transferQueue, 1, &submit, fence);
        if (r == VK_SUCCESS) {
            r = lg.pfnWaitForFences(lg.device, 1, &fence, VK_TRUE, 10ULL * 1000ULL * 1000ULL * 1000ULL);
        }
        fenceMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

        lg.pfnDestroyFence(lg.device, fence, nullptr);
        lg.pfnFreeCommandBuffers(lg.device, lg.commandPool, 1, &cmd);
        return (r == VK_SUCCESS);
    };

    // Optional integrity check via HOST_VISIBLE staging on src & dst inside the same device group
    VkBuffer hostSrcBuf = VK_NULL_HANDLE, hostDstBuf = VK_NULL_HANDLE;
    VkDeviceMemory hostSrcMem = VK_NULL_HANDLE, hostDstMem = VK_NULL_HANDLE;
    auto cleanupHost = [&]() {
        if (hostSrcBuf != VK_NULL_HANDLE) lg.pfnDestroyBuffer(lg.device, hostSrcBuf, nullptr);
        if (hostSrcMem != VK_NULL_HANDLE) lg.pfnFreeMemory(lg.device, hostSrcMem, nullptr);
        if (hostDstBuf != VK_NULL_HANDLE) lg.pfnDestroyBuffer(lg.device, hostDstBuf, nullptr);
        if (hostDstMem != VK_NULL_HANDLE) lg.pfnFreeMemory(lg.device, hostDstMem, nullptr);
    };

    if (verifyIntegrity) {
        const VkMemoryPropertyFlags hostFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        if (createDeviceMaskedBuffer(srcDeviceIndex, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, hostFlags, hostSrcBuf, hostSrcMem)) {
            void* ptr = nullptr;
            if (lg.pfnMapMemory(lg.device, hostSrcMem, 0, sizeBytes, 0, &ptr) == VK_SUCCESS && ptr) {
                auto* bytes = static_cast<uint8_t*>(ptr);
                for (uint64_t i = 0; i < sizeBytes; ++i) bytes[i] = static_cast<uint8_t>((i * 31ULL + 0xA5ULL) & 0xFFULL);
                lg.pfnUnmapMemory(lg.device, hostSrcMem);
                double dummy = 0.0;
                submitMaskedCopy(hostSrcBuf, srcBuf, (1u << srcDeviceIndex), dummy);
            }
        }
    }

    // Timed direct P2P copy: srcDeviceIndex VRAM -> dstDeviceIndex VRAM (zero CPU staging!)
    auto tStart = std::chrono::steady_clock::now();
    bool ok = submitMaskedCopy(srcBuf, dstBuf, (1u << dstDeviceIndex), outFenceWaitMs);
    outDurationMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tStart).count();

    if (ok && verifyIntegrity) {
        const VkMemoryPropertyFlags hostFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        if (createDeviceMaskedBuffer(dstDeviceIndex, VK_BUFFER_USAGE_TRANSFER_DST_BIT, hostFlags, hostDstBuf, hostDstMem)) {
            double dummy = 0.0;
            if (submitMaskedCopy(dstBuf, hostDstBuf, (1u << dstDeviceIndex), dummy)) {
                void* ptr = nullptr;
                if (lg.pfnMapMemory(lg.device, hostDstMem, 0, sizeBytes, 0, &ptr) == VK_SUCCESS && ptr) {
                    const auto* bytes = static_cast<const uint8_t*>(ptr);
                    bool match = true;
                    for (uint64_t i = 0; i < sizeBytes; ++i) {
                        if (bytes[i] != static_cast<uint8_t>((i * 31ULL + 0xA5ULL) & 0xFFULL)) {
                            match = false;
                            break;
                        }
                    }
                    lg.pfnUnmapMemory(lg.device, hostDstMem);
                    outIntegrityVerified = match;
                }
            }
        }
    }

    cleanupHost();
    cleanup();

    if (!ok) {
        outError = "Прямое P2P копирование в Linked Device Group завершилось с ошибкой";
    }
    return ok;
}

} // namespace cfr
