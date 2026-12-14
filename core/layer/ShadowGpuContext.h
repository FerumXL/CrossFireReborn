#pragma once

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace cfr::layer {

enum class LayerMultiGpuMode {
    SingleGpu = 0,
    ShadowAfr = 1,          // Adaptive AFR (1:1 / 2:1 / 3:1 via EMA FramePacer)
    ClassicAfr1to1 = 2,     // Classic AFR (1:1 alternating even GPU 0 / odd GPU 1)
    CapacityMode = 3,       // Capacity Mode (~3.5 GB VRAM spillover to GPU 1 + Compute Assist)
    HybridAfrCompute = 4,   // Hybrid (AFR 2:1/3:1 + async compute/mip offload on GPU 1)
    DualPostVramAssist = 5, // Safe fallback: GPU 0 renders, GPU 1 does VRAM Assist + Post/FSR
    Auto = 6                // Automatic mode driven by AdaptiveMultiGpuScheduler + hysteresis
};

inline std::string toString(LayerMultiGpuMode m) {
    switch (m) {
        case LayerMultiGpuMode::ShadowAfr: return "Adaptive AFR";
        case LayerMultiGpuMode::ClassicAfr1to1: return "Classic AFR (1:1)";
        case LayerMultiGpuMode::CapacityMode: return "Capacity Mode";
        case LayerMultiGpuMode::HybridAfrCompute: return "Hybrid (AFR + Compute)";
        case LayerMultiGpuMode::DualPostVramAssist: return "Dual Post-Assist + VRAM Assist";
        case LayerMultiGpuMode::Auto: return "Auto (Adaptive)";
        default: return "Single GPU";
    }
}

inline LayerMultiGpuMode parseLayerMode(const std::string& s) {
    if (s == "AdaptiveAfr" || s.find("Adaptive AFR") != std::string::npos || s.find("Shadow AFR") != std::string::npos) {
        return LayerMultiGpuMode::ShadowAfr;
    }
    if (s == "ClassicAfr1to1" || s.find("Classic AFR") != std::string::npos) {
        return LayerMultiGpuMode::ClassicAfr1to1;
    }
    if (s == "CapacityMode" || s.find("Capacity") != std::string::npos || s == "VramAssist" || s.find("VRAM Assist") != std::string::npos) {
        return LayerMultiGpuMode::CapacityMode;
    }
    if (s == "HybridAfrCompute" || s.find("Hybrid") != std::string::npos) {
        return LayerMultiGpuMode::HybridAfrCompute;
    }
    if (s == "ComputeAssist" || s.find("Compute Assist") != std::string::npos || s.find("Dual Post") != std::string::npos) {
        return LayerMultiGpuMode::DualPostVramAssist;
    }
    if (s == "SingleGpu" || s.find("Single") != std::string::npos) {
        return LayerMultiGpuMode::SingleGpu;
    }
    return LayerMultiGpuMode::Auto;
}

struct CapabilityGateResult {
    LayerMultiGpuMode mode = LayerMultiGpuMode::SingleGpu;
    bool hasIncompatibleAfrExtensions = false;
    bool afrCapable = false;
    std::string reason;
};

// Smart Capability Gate: NEVER disables GPU 1 on incompatible extensions — gracefully transitions
// to Dual Post-Assist + VRAM Assist so GPU 1 still expands VRAM and accelerates post-processing/FSR 1!
inline CapabilityGateResult evaluateCapabilityGate(
    bool hasShadowGpu,
    bool shadowIsIntegrated,
    const std::vector<std::string>& requestedDeviceExtensions) {
    CapabilityGateResult r{};
    if (!hasShadowGpu) {
        r.mode = LayerMultiGpuMode::SingleGpu;
        r.afrCapable = false;
        r.reason = "Вторая GPU не обнаружена — режим Single GPU";
        return r;
    }

    static const char* kAfrIncompatibleExts[] = {
        "VK_KHR_buffer_device_address",
        "VK_EXT_buffer_device_address",
        "VK_KHR_ray_tracing_pipeline",
        "VK_KHR_ray_query",
        "VK_KHR_acceleration_structure",
        "VK_NV_ray_tracing"
    };

    for (const auto& ext : requestedDeviceExtensions) {
        for (const char* bad : kAfrIncompatibleExts) {
            if (ext == bad) {
                r.hasIncompatibleAfrExtensions = true;
                r.afrCapable = false;
                r.mode = LayerMultiGpuMode::DualPostVramAssist;
                r.reason = "Обнаружено расширение " + ext + " — активирован Dual Post-Assist + VRAM Assist (GPU 1 активна)";
                return r;
            }
        }
    }

    if (shadowIsIntegrated) {
        r.afrCapable = false;
        r.mode = LayerMultiGpuMode::DualPostVramAssist;
        r.reason = "GPU 1 встроенная (iGPU) — активирован Dual Post-Assist + VRAM Assist (без AFR)";
        return r;
    }

    r.afrCapable = true;
    r.mode = LayerMultiGpuMode::ShadowAfr;
    r.reason = "Обе дискретные GPU совместимы — активирован Shadow Adaptive AFR + VRAM Assist";
    return r;
}

// EMA Frame Pacer for Adaptive AFR (1:1 / 2:1 / 3:1) and Hybrid (2:1 / 3:1)
class LayerFramePacer {
public:
    void recordGpu0Ms(double ms) {
        if (ms <= 0.05 || ms > 500.0) return;
        std::lock_guard<std::mutex> lk(mu_);
        gpu0EmaMs_ = (gpu0EmaMs_ <= 0.01) ? ms : (0.8 * gpu0EmaMs_ + 0.2 * ms);
    }

    void recordGpu1EffectiveMs(double ms) {
        if (ms <= 0.05 || ms > 500.0) return;
        std::lock_guard<std::mutex> lk(mu_);
        gpu1EmaMs_ = (gpu1EmaMs_ <= 0.01) ? ms : (0.8 * gpu1EmaMs_ + 0.2 * ms);
    }

    // Returns 1 for 1:1 (every 2nd frame), 2 for 2:1 (every 3rd), 3 for 3:1 (every 4th), 0 if disabled
    int activeAfrCadence(LayerMultiGpuMode mode) const {
        if (mode == LayerMultiGpuMode::ClassicAfr1to1) return 1;
        if (mode != LayerMultiGpuMode::ShadowAfr && mode != LayerMultiGpuMode::HybridAfrCompute) return 0;

        std::lock_guard<std::mutex> lk(mu_);
        double ratio = (gpu0EmaMs_ > 0.1 && gpu1EmaMs_ > 0.1) ? (gpu1EmaMs_ / gpu0EmaMs_) : 1.0;

        if (mode == LayerMultiGpuMode::HybridAfrCompute) {
            // Hybrid leaves GPU 1 headroom for async compute/mip tasks -> cap at 2:1 or 3:1
            return (ratio <= 2.2) ? 2 : 3;
        }
        // Adaptive AFR: 1:1 if symmetric, 2:1 if asymmetric, 3:1 if PCIe/GPU1 slower
        if (ratio <= 1.25) return 1;
        if (ratio <= 2.20) return 2;
        if (ratio <= 3.60) return 3;
        return 0; // GPU 1 too slow for AFR right now
    }

    bool shouldRouteFrameToShadow(uint64_t frameIndex, LayerMultiGpuMode mode) const {
        int cadence = activeAfrCadence(mode);
        if (cadence <= 0) return false;
        return (frameIndex % static_cast<uint64_t>(cadence + 1)) == static_cast<uint64_t>(cadence);
    }

    double gpu0EmaMs() const { std::lock_guard<std::mutex> lk(mu_); return gpu0EmaMs_; }
    double gpu1EmaMs() const { std::lock_guard<std::mutex> lk(mu_); return gpu1EmaMs_; }

private:
    mutable std::mutex mu_;
    double gpu0EmaMs_ = 8.0;
    double gpu1EmaMs_ = 8.0;
};

// Double-buffered Ping-Pong Staging slot (HOST_VISIBLE | HOST_COHERENT + VkFence)
struct PingPongSlot {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mappedPtr = nullptr;
    uint64_t capacityBytes = 0;
    VkCommandBuffer cmdBuf = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool inFlight = false;
};

// Complete Shadow VkDevice function dispatch table for full object & command-buffer mirroring on GPU 1
struct ShadowDeviceDispatch {
    PFN_vkDestroyDevice destroyDevice = nullptr;
    PFN_vkDeviceWaitIdle deviceWaitIdle = nullptr;
    PFN_vkGetDeviceQueue getDeviceQueue = nullptr;
    PFN_vkCreateCommandPool createCommandPool = nullptr;
    PFN_vkDestroyCommandPool destroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers allocateCommandBuffers = nullptr;
    PFN_vkFreeCommandBuffers freeCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer beginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer endCommandBuffer = nullptr;
    PFN_vkResetCommandBuffer resetCommandBuffer = nullptr;
    PFN_vkQueueSubmit queueSubmit = nullptr;
    PFN_vkCreateFence createFence = nullptr;
    PFN_vkDestroyFence destroyFence = nullptr;
    PFN_vkWaitForFences waitForFences = nullptr;
    PFN_vkResetFences resetFences = nullptr;

    PFN_vkCreateBuffer createBuffer = nullptr;
    PFN_vkDestroyBuffer destroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements getBufMemReqs = nullptr;
    PFN_vkBindBufferMemory bindBufferMemory = nullptr;
    PFN_vkCreateImage createImage = nullptr;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements getImgMemReqs = nullptr;
    PFN_vkBindImageMemory bindImageMemory = nullptr;
    PFN_vkCreateImageView createImageView = nullptr;
    PFN_vkDestroyImageView destroyImageView = nullptr;
    PFN_vkCreateSampler createSampler = nullptr;
    PFN_vkDestroySampler destroySampler = nullptr;
    PFN_vkCreateShaderModule createShaderModule = nullptr;
    PFN_vkDestroyShaderModule destroyShaderModule = nullptr;
    PFN_vkCreateDescriptorSetLayout createDsl = nullptr;
    PFN_vkDestroyDescriptorSetLayout destroyDsl = nullptr;
    PFN_vkCreatePipelineLayout createPipeLayout = nullptr;
    PFN_vkDestroyPipelineLayout destroyPipeLayout = nullptr;
    PFN_vkCreateDescriptorPool createDescPool = nullptr;
    PFN_vkDestroyDescriptorPool destroyDescPool = nullptr;
    PFN_vkAllocateDescriptorSets allocateDescSets = nullptr;
    PFN_vkFreeDescriptorSets freeDescSets = nullptr;
    PFN_vkUpdateDescriptorSets updateDescSets = nullptr;
    PFN_vkCreateRenderPass createRenderPass = nullptr;
    PFN_vkDestroyRenderPass destroyRenderPass = nullptr;
    PFN_vkCreateFramebuffer createFramebuffer = nullptr;
    PFN_vkDestroyFramebuffer destroyFramebuffer = nullptr;
    PFN_vkCreateGraphicsPipelines createGraphicsPipelines = nullptr;
    PFN_vkCreateComputePipelines createComputePipelines = nullptr;
    PFN_vkDestroyPipeline destroyPipeline = nullptr;

    PFN_vkAllocateMemory allocateMemory = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
    PFN_vkMapMemory mapMemory = nullptr;
    PFN_vkUnmapMemory unmapMemory = nullptr;

    // Mirrored vkCmd* entry points
    PFN_vkCmdBeginRenderPass cmdBeginRenderPass = nullptr;
    PFN_vkCmdEndRenderPass cmdEndRenderPass = nullptr;
    PFN_vkCmdBindPipeline cmdBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets cmdBindDescriptorSets = nullptr;
    PFN_vkCmdBindVertexBuffers cmdBindVertexBuffers = nullptr;
    PFN_vkCmdBindIndexBuffer cmdBindIndexBuffer = nullptr;
    PFN_vkCmdPushConstants cmdPushConstants = nullptr;
    PFN_vkCmdSetViewport cmdSetViewport = nullptr;
    PFN_vkCmdSetScissor cmdSetScissor = nullptr;
    PFN_vkCmdDraw cmdDraw = nullptr;
    PFN_vkCmdDrawIndexed cmdDrawIndexed = nullptr;
    PFN_vkCmdDrawIndirect cmdDrawIndirect = nullptr;
    PFN_vkCmdDrawIndexedIndirect cmdDrawIndexedIndirect = nullptr;
    PFN_vkCmdDispatch cmdDispatch = nullptr;
    PFN_vkCmdCopyBuffer cmdCopyBuffer = nullptr;
    PFN_vkCmdCopyImage cmdCopyImage = nullptr;
    PFN_vkCmdPipelineBarrier cmdPipelineBarrier = nullptr;
};

// Manages the secondary physical device (Shadow VkDevice on GPU 1), Anti-TDR Watchdog,
// Ping-Pong Staging buffers, EMA Frame Pacer, Pool Spillover VRAM expansion (~75% GPU 1),
// and full Shadow Command Buffer execution on GPU 1.
class ShadowGpuContext {
public:
    static constexpr uint64_t kAntiTdrFenceTimeoutNs = 280ULL * 1000ULL * 1000ULL; // 280 ms Anti-TDR Watchdog
    static constexpr uint64_t kDefaultStagingSlotBytes = 4ULL * 1024ULL * 1024ULL; // 4 MiB per Ping-Pong slot

    ShadowGpuContext() = default;
    ~ShadowGpuContext() { shutdown(); }

    ShadowGpuContext(const ShadowGpuContext&) = delete;
    ShadowGpuContext& operator=(const ShadowGpuContext&) = delete;

    // Safe isolated initialization for use INSIDE a Vulkan Implicit Layer hook (vkCreateDevice):
    // Creates a dedicated VkInstance via vulkan-1.dll so the Vulkan Loader constructs a valid ICD/layer chain
    // for GPU 1 instead of calling pfnNextGetInstanceProcAddr("vkCreateDevice") with pNext=nullptr (which crashes vulkan-1.dll!).
    bool initializeIsolated(uint32_t primaryVendorId, uint32_t primaryDeviceId) {
        shutdown();
        HMODULE hVk = GetModuleHandleW(L"vulkan-1.dll");
        if (!hVk) hVk = LoadLibraryW(L"vulkan-1.dll");
        if (!hVk) return false;

        auto pfnGipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(hVk, "vkGetInstanceProcAddr"));
        auto pfnGdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetProcAddress(hVk, "vkGetDeviceProcAddr"));
        if (!pfnGipa || !pfnGdpa) return false;

        auto pfnCreateInst = reinterpret_cast<PFN_vkCreateInstance>(pfnGipa(VK_NULL_HANDLE, "vkCreateInstance"));
        if (!pfnCreateInst) return false;

        VkApplicationInfo appInfo{};
        appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "CrossFireRebornShadow";
        appInfo.apiVersion = VK_API_VERSION_1_1;

        VkInstanceCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &appInfo;

        VkInstance shadowInst = VK_NULL_HANDLE;
        if (pfnCreateInst(&ici, nullptr, &shadowInst) != VK_SUCCESS || shadowInst == VK_NULL_HANDLE) {
            return false;
        }
        ownedShadowInstance_ = shadowInst;
        pfnDestroyOwnedInstance_ = reinterpret_cast<PFN_vkDestroyInstance>(pfnGipa(shadowInst, "vkDestroyInstance"));

        auto pfnEnumPhys = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(pfnGipa(shadowInst, "vkEnumeratePhysicalDevices"));
        auto pfnGetProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(pfnGipa(shadowInst, "vkGetPhysicalDeviceProperties"));
        if (!pfnEnumPhys || !pfnGetProps) {
            shutdown();
            return false;
        }

        uint32_t count = 0;
        if (pfnEnumPhys(shadowInst, &count, nullptr) != VK_SUCCESS || count < 2) {
            shutdown();
            return false;
        }
        std::vector<VkPhysicalDevice> devs(count);
        if (pfnEnumPhys(shadowInst, &count, devs.data()) != VK_SUCCESS) {
            shutdown();
            return false;
        }

        VkPhysicalDevice matchedPrimary = VK_NULL_HANDLE;
        for (auto pd : devs) {
            VkPhysicalDeviceProperties props{};
            pfnGetProps(pd, &props);
            if (props.vendorID == primaryVendorId && props.deviceID == primaryDeviceId) {
                matchedPrimary = pd;
                break;
            }
        }
        if (matchedPrimary == VK_NULL_HANDLE) matchedPrimary = devs[0];

        if (!initializeWithInstance(shadowInst, matchedPrimary, pfnGipa, pfnGdpa)) {
            shutdown();
            return false;
        }
        return true;
    }

    bool initialize(
        VkInstance instance,
        VkPhysicalDevice primaryPhysDev,
        PFN_vkGetInstanceProcAddr pfnGetInst,
        PFN_vkGetDeviceProcAddr pfnGetDev) {
        shutdown();
        return initializeWithInstance(instance, primaryPhysDev, pfnGetInst, pfnGetDev);
    }

    void shutdown() {
        std::lock_guard<std::mutex> lk(mutex_);
        if (shadowDevice_ != VK_NULL_HANDLE) {
            if (fn_.deviceWaitIdle) fn_.deviceWaitIdle(shadowDevice_);
            for (int i = 0; i < 2; ++i) {
                destroyPingPongSlot(pingPong_[i]);
            }
            if (frameSubmitFence_ != VK_NULL_HANDLE && fn_.destroyFence) {
                fn_.destroyFence(shadowDevice_, frameSubmitFence_, nullptr);
                frameSubmitFence_ = VK_NULL_HANDLE;
            }
            if (cmdPool_ != VK_NULL_HANDLE && fn_.destroyCommandPool) {
                fn_.destroyCommandPool(shadowDevice_, cmdPool_, nullptr);
                cmdPool_ = VK_NULL_HANDLE;
            }
            if (fn_.destroyDevice) fn_.destroyDevice(shadowDevice_, nullptr);
            shadowDevice_ = VK_NULL_HANDLE;
        }
        if (ownedShadowInstance_ != VK_NULL_HANDLE) {
            if (pfnDestroyOwnedInstance_) pfnDestroyOwnedInstance_(ownedShadowInstance_, nullptr);
            ownedShadowInstance_ = VK_NULL_HANDLE;
            pfnDestroyOwnedInstance_ = nullptr;
        }
        valid_ = false;
        shadowVramAllocatedBytes_.store(0);
    }

private:
    bool initializeWithInstance(
        VkInstance instance,
        VkPhysicalDevice primaryPhysDev,
        PFN_vkGetInstanceProcAddr pfnGetInst,
        PFN_vkGetDeviceProcAddr pfnGetDev) {
        if (!instance || !pfnGetInst || !pfnGetDev) return false;

        auto pfnEnumPhys = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(pfnGetInst(instance, "vkEnumeratePhysicalDevices"));
        auto pfnGetProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(pfnGetInst(instance, "vkGetPhysicalDeviceProperties"));
        auto pfnGetMemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(pfnGetInst(instance, "vkGetPhysicalDeviceMemoryProperties"));
        auto pfnGetQProps = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(pfnGetInst(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
        auto pfnCreateDev = reinterpret_cast<PFN_vkCreateDevice>(pfnGetInst(instance, "vkCreateDevice"));
        if (!pfnEnumPhys || !pfnGetProps || !pfnGetMemProps || !pfnGetQProps || !pfnCreateDev) return false;

        uint32_t count = 0;
        if (pfnEnumPhys(instance, &count, nullptr) != VK_SUCCESS || count < 2) return false;
        std::vector<VkPhysicalDevice> physDevs(count);
        if (pfnEnumPhys(instance, &count, physDevs.data()) != VK_SUCCESS) return false;

        // Pick best secondary GPU: prioritize Discrete GPU over Integrated GPU!
        VkPhysicalDevice chosen = VK_NULL_HANDLE;
        bool chosenIsIntegrated = false;
        for (auto pd : physDevs) {
            if (pd == primaryPhysDev) continue;
            VkPhysicalDeviceProperties props{};
            pfnGetProps(pd, &props);
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) continue;
            bool isInt = (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
            if (chosen == VK_NULL_HANDLE || (chosenIsIntegrated && !isInt)) {
                chosen = pd;
                chosenIsIntegrated = isInt;
                shadowName_ = props.deviceName;
            }
        }
        if (chosen == VK_NULL_HANDLE) return false;

        shadowPhysDev_ = chosen;
        shadowIsIntegrated_ = chosenIsIntegrated;
        pfnGetMemProps(chosen, &memProps_);

        shadowDeviceLocalTotalBytes_ = 0;
        for (uint32_t i = 0; i < memProps_.memoryHeapCount; ++i) {
            if (memProps_.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                shadowDeviceLocalTotalBytes_ += memProps_.memoryHeaps[i].size;
            }
        }

        uint32_t qCount = 0;
        pfnGetQProps(chosen, &qCount, nullptr);
        if (qCount == 0) return false;
        std::vector<VkQueueFamilyProperties> qProps(qCount);
        pfnGetQProps(chosen, &qCount, qProps.data());

        uint32_t mainQ = UINT32_MAX;
        uint32_t transferQ = UINT32_MAX;
        for (uint32_t i = 0; i < qCount; ++i) {
            if (qProps[i].queueCount == 0) continue;
            if ((qProps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && mainQ == UINT32_MAX) mainQ = i;
            if ((qProps[i].queueFlags & VK_QUEUE_TRANSFER_BIT) && !(qProps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && transferQ == UINT32_MAX) {
                transferQ = i;
            }
        }
        if (mainQ == UINT32_MAX) mainQ = 0;
        if (transferQ == UINT32_MAX) transferQ = mainQ;

        float prio = 1.0f;
        std::vector<VkDeviceQueueCreateInfo> qcis;
        VkDeviceQueueCreateInfo q0{};
        q0.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        q0.queueFamilyIndex = mainQ;
        q0.queueCount = 1;
        q0.pQueuePriorities = &prio;
        qcis.push_back(q0);
        if (transferQ != mainQ) {
            VkDeviceQueueCreateInfo q1{};
            q1.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
            q1.queueFamilyIndex = transferQ;
            q1.queueCount = 1;
            q1.pQueuePriorities = &prio;
            qcis.push_back(q1);
        }

        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.queueCreateInfoCount = static_cast<uint32_t>(qcis.size());
        dci.pQueueCreateInfos = qcis.data();

        if (pfnCreateDev(chosen, &dci, nullptr, &shadowDevice_) != VK_SUCCESS || shadowDevice_ == VK_NULL_HANDLE) {
            return false;
        }

        auto load = [&](const char* n) { return pfnGetDev(shadowDevice_, n); };
        fn_.destroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(load("vkDestroyDevice"));
        fn_.deviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(load("vkDeviceWaitIdle"));
        fn_.getDeviceQueue = reinterpret_cast<PFN_vkGetDeviceQueue>(load("vkGetDeviceQueue"));
        fn_.createCommandPool = reinterpret_cast<PFN_vkCreateCommandPool>(load("vkCreateCommandPool"));
        fn_.destroyCommandPool = reinterpret_cast<PFN_vkDestroyCommandPool>(load("vkDestroyCommandPool"));
        fn_.allocateCommandBuffers = reinterpret_cast<PFN_vkAllocateCommandBuffers>(load("vkAllocateCommandBuffers"));
        fn_.freeCommandBuffers = reinterpret_cast<PFN_vkFreeCommandBuffers>(load("vkFreeCommandBuffers"));
        fn_.beginCommandBuffer = reinterpret_cast<PFN_vkBeginCommandBuffer>(load("vkBeginCommandBuffer"));
        fn_.endCommandBuffer = reinterpret_cast<PFN_vkEndCommandBuffer>(load("vkEndCommandBuffer"));
        fn_.resetCommandBuffer = reinterpret_cast<PFN_vkResetCommandBuffer>(load("vkResetCommandBuffer"));
        fn_.queueSubmit = reinterpret_cast<PFN_vkQueueSubmit>(load("vkQueueSubmit"));
        fn_.createFence = reinterpret_cast<PFN_vkCreateFence>(load("vkCreateFence"));
        fn_.destroyFence = reinterpret_cast<PFN_vkDestroyFence>(load("vkDestroyFence"));
        fn_.waitForFences = reinterpret_cast<PFN_vkWaitForFences>(load("vkWaitForFences"));
        fn_.resetFences = reinterpret_cast<PFN_vkResetFences>(load("vkResetFences"));

        fn_.createBuffer = reinterpret_cast<PFN_vkCreateBuffer>(load("vkCreateBuffer"));
        fn_.destroyBuffer = reinterpret_cast<PFN_vkDestroyBuffer>(load("vkDestroyBuffer"));
        fn_.getBufMemReqs = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(load("vkGetBufferMemoryRequirements"));
        fn_.bindBufferMemory = reinterpret_cast<PFN_vkBindBufferMemory>(load("vkBindBufferMemory"));
        fn_.createImage = reinterpret_cast<PFN_vkCreateImage>(load("vkCreateImage"));
        fn_.destroyImage = reinterpret_cast<PFN_vkDestroyImage>(load("vkDestroyImage"));
        fn_.getImgMemReqs = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(load("vkGetImageMemoryRequirements"));
        fn_.bindImageMemory = reinterpret_cast<PFN_vkBindImageMemory>(load("vkBindImageMemory"));
        fn_.createImageView = reinterpret_cast<PFN_vkCreateImageView>(load("vkCreateImageView"));
        fn_.destroyImageView = reinterpret_cast<PFN_vkDestroyImageView>(load("vkDestroyImageView"));
        fn_.createSampler = reinterpret_cast<PFN_vkCreateSampler>(load("vkCreateSampler"));
        fn_.destroySampler = reinterpret_cast<PFN_vkDestroySampler>(load("vkDestroySampler"));
        fn_.createShaderModule = reinterpret_cast<PFN_vkCreateShaderModule>(load("vkCreateShaderModule"));
        fn_.destroyShaderModule = reinterpret_cast<PFN_vkDestroyShaderModule>(load("vkDestroyShaderModule"));
        fn_.createDsl = reinterpret_cast<PFN_vkCreateDescriptorSetLayout>(load("vkCreateDescriptorSetLayout"));
        fn_.destroyDsl = reinterpret_cast<PFN_vkDestroyDescriptorSetLayout>(load("vkDestroyDescriptorSetLayout"));
        fn_.createPipeLayout = reinterpret_cast<PFN_vkCreatePipelineLayout>(load("vkCreatePipelineLayout"));
        fn_.destroyPipeLayout = reinterpret_cast<PFN_vkDestroyPipelineLayout>(load("vkDestroyPipelineLayout"));
        fn_.createDescPool = reinterpret_cast<PFN_vkCreateDescriptorPool>(load("vkCreateDescriptorPool"));
        fn_.destroyDescPool = reinterpret_cast<PFN_vkDestroyDescriptorPool>(load("vkDestroyDescriptorPool"));
        fn_.allocateDescSets = reinterpret_cast<PFN_vkAllocateDescriptorSets>(load("vkAllocateDescriptorSets"));
        fn_.freeDescSets = reinterpret_cast<PFN_vkFreeDescriptorSets>(load("vkFreeDescriptorSets"));
        fn_.updateDescSets = reinterpret_cast<PFN_vkUpdateDescriptorSets>(load("vkUpdateDescriptorSets"));
        fn_.createRenderPass = reinterpret_cast<PFN_vkCreateRenderPass>(load("vkCreateRenderPass"));
        fn_.destroyRenderPass = reinterpret_cast<PFN_vkDestroyRenderPass>(load("vkDestroyRenderPass"));
        fn_.createFramebuffer = reinterpret_cast<PFN_vkCreateFramebuffer>(load("vkCreateFramebuffer"));
        fn_.destroyFramebuffer = reinterpret_cast<PFN_vkDestroyFramebuffer>(load("vkDestroyFramebuffer"));
        fn_.createGraphicsPipelines = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(load("vkCreateGraphicsPipelines"));
        fn_.createComputePipelines = reinterpret_cast<PFN_vkCreateComputePipelines>(load("vkCreateComputePipelines"));
        fn_.destroyPipeline = reinterpret_cast<PFN_vkDestroyPipeline>(load("vkDestroyPipeline"));

        fn_.allocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(load("vkAllocateMemory"));
        fn_.freeMemory = reinterpret_cast<PFN_vkFreeMemory>(load("vkFreeMemory"));
        fn_.mapMemory = reinterpret_cast<PFN_vkMapMemory>(load("vkMapMemory"));
        fn_.unmapMemory = reinterpret_cast<PFN_vkUnmapMemory>(load("vkUnmapMemory"));

        fn_.cmdBeginRenderPass = reinterpret_cast<PFN_vkCmdBeginRenderPass>(load("vkCmdBeginRenderPass"));
        fn_.cmdEndRenderPass = reinterpret_cast<PFN_vkCmdEndRenderPass>(load("vkCmdEndRenderPass"));
        fn_.cmdBindPipeline = reinterpret_cast<PFN_vkCmdBindPipeline>(load("vkCmdBindPipeline"));
        fn_.cmdBindDescriptorSets = reinterpret_cast<PFN_vkCmdBindDescriptorSets>(load("vkCmdBindDescriptorSets"));
        fn_.cmdBindVertexBuffers = reinterpret_cast<PFN_vkCmdBindVertexBuffers>(load("vkCmdBindVertexBuffers"));
        fn_.cmdBindIndexBuffer = reinterpret_cast<PFN_vkCmdBindIndexBuffer>(load("vkCmdBindIndexBuffer"));
        fn_.cmdPushConstants = reinterpret_cast<PFN_vkCmdPushConstants>(load("vkCmdPushConstants"));
        fn_.cmdSetViewport = reinterpret_cast<PFN_vkCmdSetViewport>(load("vkCmdSetViewport"));
        fn_.cmdSetScissor = reinterpret_cast<PFN_vkCmdSetScissor>(load("vkCmdSetScissor"));
        fn_.cmdDraw = reinterpret_cast<PFN_vkCmdDraw>(load("vkCmdDraw"));
        fn_.cmdDrawIndexed = reinterpret_cast<PFN_vkCmdDrawIndexed>(load("vkCmdDrawIndexed"));
        fn_.cmdDrawIndirect = reinterpret_cast<PFN_vkCmdDrawIndirect>(load("vkCmdDrawIndirect"));
        fn_.cmdDrawIndexedIndirect = reinterpret_cast<PFN_vkCmdDrawIndexedIndirect>(load("vkCmdDrawIndexedIndirect"));
        fn_.cmdDispatch = reinterpret_cast<PFN_vkCmdDispatch>(load("vkCmdDispatch"));
        fn_.cmdCopyBuffer = reinterpret_cast<PFN_vkCmdCopyBuffer>(load("vkCmdCopyBuffer"));
        fn_.cmdCopyImage = reinterpret_cast<PFN_vkCmdCopyImage>(load("vkCmdCopyImage"));
        fn_.cmdPipelineBarrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(load("vkCmdPipelineBarrier"));

        if (!fn_.getDeviceQueue || !fn_.createCommandPool || !fn_.createFence || !fn_.createBuffer || !fn_.allocateMemory) {
            shutdown();
            return false;
        }

        mainQueueFamily_ = mainQ;
        transferQueueFamily_ = transferQ;
        fn_.getDeviceQueue(shadowDevice_, mainQ, 0, &shadowQueue_);
        fn_.getDeviceQueue(shadowDevice_, transferQ, 0, &shadowTransferQueue_);

        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.queueFamilyIndex = transferQ;
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        if (fn_.createCommandPool(shadowDevice_, &cpci, nullptr, &cmdPool_) != VK_SUCCESS) {
            shutdown();
            return false;
        }

        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
        if (fn_.createFence(shadowDevice_, &fci, nullptr, &frameSubmitFence_) != VK_SUCCESS) {
            shutdown();
            return false;
        }

        for (int i = 0; i < 2; ++i) {
            if (!initPingPongSlot(pingPong_[i], kDefaultStagingSlotBytes)) {
                shutdown();
                return false;
            }
        }

        valid_ = true;
        return true;
    }

public:
    bool isValid() const { return valid_; }
    bool isIntegrated() const { return shadowIsIntegrated_; }
    const std::string& deviceName() const { return shadowName_; }
    VkDevice device() const { return shadowDevice_; }
    VkQueue mainQueue() const { return shadowQueue_; }
    uint32_t mainQueueFamily() const { return mainQueueFamily_; }
    const ShadowDeviceDispatch& fn() const { return fn_; }
    const VkPhysicalDeviceMemoryProperties& memoryProperties() const { return memProps_; }
    LayerFramePacer& framePacer() { return pacer_; }
    const LayerFramePacer& framePacer() const { return pacer_; }

    uint64_t totalDeviceLocalBytes() const { return shadowDeviceLocalTotalBytes_; }
    uint64_t allocatedOffloadBytes() const { return shadowVramAllocatedBytes_.load(); }
    uint64_t tdrRecoveries() const { return tdrRecoveries_.load(); }
    uint64_t pingPongTransfers() const { return pingPongTransfers_.load(); }
    uint64_t shadowFramesExecuted() const { return shadowFramesExecuted_.load(); }

    // Expanded VK_EXT_memory_budget headroom from GPU 1's physical DEVICE_LOCAL VRAM:
    // - Capacity / Auto / Hybrid / DualPostVramAssist: up to 75% of GPU 1's free DEVICE_LOCAL (~3.5 GB total on 2x2 GB R9 270X)
    // - Adaptive AFR / Classic AFR: 50% headroom (reserves space for GPU 1's mirrored render targets)
    // - SingleGpu: 0 (pure passthrough)
    uint64_t computeExpandedBudgetBytes(LayerMultiGpuMode mode) const {
        if (!valid_ || mode == LayerMultiGpuMode::SingleGpu || shadowDeviceLocalTotalBytes_ == 0) {
            return 0;
        }
        uint64_t used = shadowVramAllocatedBytes_.load();
        uint64_t freeBytes = (shadowDeviceLocalTotalBytes_ > used) ? (shadowDeviceLocalTotalBytes_ - used) : 0;
        if (mode == LayerMultiGpuMode::ShadowAfr || mode == LayerMultiGpuMode::ClassicAfr1to1) {
            return freeBytes / 2ULL; // 50%
        }
        return (freeBytes * 3ULL) / 4ULL; // 75% (~1.5 GB extra on 2 GB R9 270X -> ~3.5 GB total!)
    }

    // Pool Spillover policy: decides when a new allocation should spill into GPU 1 DEVICE_LOCAL VRAM
    bool shouldSpillToShadowVram(
        uint64_t primaryAllocatedBytes,
        uint64_t primaryTotalDeviceLocalBytes,
        uint64_t allocSizeBytes,
        LayerMultiGpuMode mode) const {
        if (!valid_ || mode == LayerMultiGpuMode::SingleGpu || primaryTotalDeviceLocalBytes == 0) return false;
        if (allocSizeBytes < (1ULL * 1024ULL * 1024ULL)) return false; // Skip tiny uniform/staging allocs

        double pressure = static_cast<double>(primaryAllocatedBytes + allocSizeBytes) /
                          static_cast<double>(primaryTotalDeviceLocalBytes);
        double threshold = (mode == LayerMultiGpuMode::CapacityMode) ? 0.65 : 0.75;
        if (pressure < threshold) return false;

        // Ensure GPU 1 retains at least 15% free safety headroom
        uint64_t shadowLimit = (shadowDeviceLocalTotalBytes_ * 85ULL) / 100ULL;
        return (shadowVramAllocatedBytes_.load() + allocSizeBytes) <= shadowLimit;
    }

    // Submits mirrored command buffers on GPU 1 with Anti-TDR Watchdog (280 ms timeout + safe recovery)
    bool submitShadowCommandBuffersWithWatchdog(const std::vector<VkCommandBuffer>& cmds) {
        if (!valid_ || cmds.empty() || !fn_.queueSubmit || !fn_.waitForFences || !fn_.resetFences) {
            return false;
        }
        std::lock_guard<std::mutex> lk(mutex_);
        auto t0 = std::chrono::steady_clock::now();
        fn_.resetFences(shadowDevice_, 1, &frameSubmitFence_);

        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = static_cast<uint32_t>(cmds.size());
        si.pCommandBuffers = cmds.data();
        if (fn_.queueSubmit(shadowQueue_, 1, &si, frameSubmitFence_) != VK_SUCCESS) {
            return false;
        }

        VkResult wr = fn_.waitForFences(shadowDevice_, 1, &frameSubmitFence_, VK_TRUE, kAntiTdrFenceTimeoutNs);
        if (wr == VK_TIMEOUT) {
            tdrRecoveries_.fetch_add(1);
            if (fn_.deviceWaitIdle) fn_.deviceWaitIdle(shadowDevice_);
            return false;
        }
        auto t1 = std::chrono::steady_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        pacer_.recordGpu1EffectiveMs(ms);
        shadowFramesExecuted_.fetch_add(1);
        return (wr == VK_SUCCESS);
    }

    // Incrementally uploads a dirty host memory slice into a shadow VkBuffer via Ping-Pong Staging
    bool uploadDirtyRangeToShadow(
        const void* hostData,
        uint64_t sizeBytes,
        VkBuffer dstShadowBuf,
        uint64_t dstOffset) {
        if (!valid_ || !hostData || sizeBytes == 0 || dstShadowBuf == VK_NULL_HANDLE) return false;
        std::lock_guard<std::mutex> lk(mutex_);
        return uploadPayloadLocked(static_cast<const uint8_t*>(hostData), sizeBytes, dstShadowBuf, dstOffset);
    }

    // Physically allocates DEVICE_LOCAL memory on GPU 1 (Shadow VkDevice) and uploads payload via Ping-Pong Staging!
    bool allocateAndOffloadToShadowVram(
        uint64_t sizeBytes,
        const void* initialData,
        VkBuffer& outShadowBuf,
        VkDeviceMemory& outShadowMem) {
        outShadowBuf = VK_NULL_HANDLE;
        outShadowMem = VK_NULL_HANDLE;
        if (!valid_ || sizeBytes == 0) return false;

        std::lock_guard<std::mutex> lk(mutex_);
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = sizeBytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (fn_.createBuffer(shadowDevice_, &bci, nullptr, &outShadowBuf) != VK_SUCCESS) return false;

        VkMemoryRequirements req{};
        fn_.getBufMemReqs(shadowDevice_, outShadowBuf, &req);
        uint32_t memType = findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (memType == UINT32_MAX) {
            fn_.destroyBuffer(shadowDevice_, outShadowBuf, nullptr);
            outShadowBuf = VK_NULL_HANDLE;
            return false;
        }

        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = memType;
        if (fn_.allocateMemory(shadowDevice_, &mai, nullptr, &outShadowMem) != VK_SUCCESS) {
            fn_.destroyBuffer(shadowDevice_, outShadowBuf, nullptr);
            outShadowBuf = VK_NULL_HANDLE;
            return false;
        }

        if (fn_.bindBufferMemory(shadowDevice_, outShadowBuf, outShadowMem, 0) != VK_SUCCESS) {
            fn_.freeMemory(shadowDevice_, outShadowMem, nullptr);
            fn_.destroyBuffer(shadowDevice_, outShadowBuf, nullptr);
            outShadowBuf = VK_NULL_HANDLE;
            outShadowMem = VK_NULL_HANDLE;
            return false;
        }

        if (initialData != nullptr) {
            uploadPayloadLocked(static_cast<const uint8_t*>(initialData), sizeBytes, outShadowBuf, 0);
        }

        shadowVramAllocatedBytes_.fetch_add(sizeBytes);
        return true;
    }

    void freeShadowOffload(VkBuffer shadowBuf, VkDeviceMemory shadowMem, uint64_t sizeBytes) {
        if (!valid_) return;
        std::lock_guard<std::mutex> lk(mutex_);
        if (shadowBuf != VK_NULL_HANDLE && fn_.destroyBuffer) fn_.destroyBuffer(shadowDevice_, shadowBuf, nullptr);
        if (shadowMem != VK_NULL_HANDLE && fn_.freeMemory) fn_.freeMemory(shadowDevice_, shadowMem, nullptr);
        uint64_t cur = shadowVramAllocatedBytes_.load();
        shadowVramAllocatedBytes_.store(cur > sizeBytes ? (cur - sizeBytes) : 0);
    }

    // Maps a GPU 0 memoryTypeIndex cleanly to a compatible GPU 1 memoryTypeIndex across different vendors
    // (NVIDIA / Intel / AMD have completely different memoryTypeIndex layouts!).
    uint32_t mapPrimaryMemoryTypeIndex(
        const VkPhysicalDeviceMemoryProperties& primaryProps,
        uint32_t primaryMemTypeIndex,
        uint32_t shadowTypeBits = 0xFFFFFFFFu) const {
        if (primaryMemTypeIndex >= primaryProps.memoryTypeCount) {
            return findMemoryType(shadowTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        }
        VkMemoryPropertyFlags want = primaryProps.memoryTypes[primaryMemTypeIndex].propertyFlags;

        // 1) Exact essential flag match (DEVICE_LOCAL + HOST_VISIBLE + HOST_COHERENT)
        VkMemoryPropertyFlags essential = want & (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        uint32_t idx = findMemoryType(shadowTypeBits, essential);
        if (idx != UINT32_MAX) return idx;

        // 2) If host-visible was requested, guarantee HOST_VISIBLE | HOST_COHERENT on GPU 1
        if (want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            idx = findMemoryType(shadowTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if (idx != UINT32_MAX) return idx;
            idx = findMemoryType(shadowTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
            if (idx != UINT32_MAX) return idx;
        }

        // 3) If device-local was requested, match DEVICE_LOCAL on GPU 1
        if (want & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
            idx = findMemoryType(shadowTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (idx != UINT32_MAX) return idx;
        }

        // 4) Fallback to any valid memory type bit supported by GPU 1
        return findMemoryType(shadowTypeBits, 0);
    }

    uint32_t findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags flags) const {
        for (uint32_t i = 0; i < memProps_.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) && ((memProps_.memoryTypes[i].propertyFlags & flags) == flags)) {
                return i;
            }
        }
        return UINT32_MAX;
    }

private:
    bool uploadPayloadLocked(const uint8_t* src, uint64_t sizeBytes, VkBuffer dstShadowBuf, uint64_t dstBaseOffset) {
        uint64_t offset = 0;
        while (offset < sizeBytes) {
            PingPongSlot& slot = pingPong_[activeSlot_];
            activeSlot_ ^= 1;

            if (slot.inFlight) {
                VkResult wr = fn_.waitForFences(shadowDevice_, 1, &slot.fence, VK_TRUE, kAntiTdrFenceTimeoutNs);
                if (wr == VK_TIMEOUT) {
                    tdrRecoveries_.fetch_add(1);
                    fn_.deviceWaitIdle(shadowDevice_);
                }
                slot.inFlight = false;
            }

            uint64_t chunk = std::min(slot.capacityBytes, sizeBytes - offset);
            std::memcpy(slot.mappedPtr, src + offset, static_cast<size_t>(chunk));

            fn_.resetCommandBuffer(slot.cmdBuf, 0);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            fn_.beginCommandBuffer(slot.cmdBuf, &bi);
            VkBufferCopy region{0, dstBaseOffset + offset, chunk};
            fn_.cmdCopyBuffer(slot.cmdBuf, slot.buffer, dstShadowBuf, 1, &region);
            fn_.endCommandBuffer(slot.cmdBuf);

            fn_.resetFences(shadowDevice_, 1, &slot.fence);
            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1;
            si.pCommandBuffers = &slot.cmdBuf;
            if (fn_.queueSubmit(shadowTransferQueue_, 1, &si, slot.fence) == VK_SUCCESS) {
                slot.inFlight = true;
                pingPongTransfers_.fetch_add(1);
            }
            offset += chunk;
        }
        for (int i = 0; i < 2; ++i) {
            if (pingPong_[i].inFlight) {
                VkResult wr = fn_.waitForFences(shadowDevice_, 1, &pingPong_[i].fence, VK_TRUE, kAntiTdrFenceTimeoutNs);
                if (wr == VK_TIMEOUT) {
                    tdrRecoveries_.fetch_add(1);
                    fn_.deviceWaitIdle(shadowDevice_);
                }
                pingPong_[i].inFlight = false;
            }
        }
        return true;
    }

    bool initPingPongSlot(PingPongSlot& slot, uint64_t bytes) {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (fn_.createBuffer(shadowDevice_, &bci, nullptr, &slot.buffer) != VK_SUCCESS) return false;

        VkMemoryRequirements req{};
        fn_.getBufMemReqs(shadowDevice_, slot.buffer, &req);
        uint32_t mt = findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mt == UINT32_MAX) return false;

        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, mt};
        if (fn_.allocateMemory(shadowDevice_, &mai, nullptr, &slot.memory) != VK_SUCCESS) return false;
        if (fn_.bindBufferMemory(shadowDevice_, slot.buffer, slot.memory, 0) != VK_SUCCESS) return false;
        if (fn_.mapMemory(shadowDevice_, slot.memory, 0, bytes, 0, &slot.mappedPtr) != VK_SUCCESS) return false;

        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cmdPool_, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        if (fn_.allocateCommandBuffers(shadowDevice_, &cbai, &slot.cmdBuf) != VK_SUCCESS) return false;

        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
        if (fn_.createFence(shadowDevice_, &fci, nullptr, &slot.fence) != VK_SUCCESS) return false;

        slot.capacityBytes = bytes;
        slot.inFlight = false;
        return true;
    }

    void destroyPingPongSlot(PingPongSlot& slot) {
        if (slot.fence != VK_NULL_HANDLE && fn_.destroyFence) fn_.destroyFence(shadowDevice_, slot.fence, nullptr);
        if (slot.mappedPtr && slot.memory != VK_NULL_HANDLE && fn_.unmapMemory) fn_.unmapMemory(shadowDevice_, slot.memory);
        if (slot.buffer != VK_NULL_HANDLE && fn_.destroyBuffer) fn_.destroyBuffer(shadowDevice_, slot.buffer, nullptr);
        if (slot.memory != VK_NULL_HANDLE && fn_.freeMemory) fn_.freeMemory(shadowDevice_, slot.memory, nullptr);
        slot = PingPongSlot{};
    }

    mutable std::mutex mutex_;
    bool valid_ = false;
    bool shadowIsIntegrated_ = false;
    std::string shadowName_;
    VkInstance ownedShadowInstance_ = VK_NULL_HANDLE;
    PFN_vkDestroyInstance pfnDestroyOwnedInstance_ = nullptr;
    VkPhysicalDevice shadowPhysDev_ = VK_NULL_HANDLE;
    VkDevice shadowDevice_ = VK_NULL_HANDLE;
    VkQueue shadowQueue_ = VK_NULL_HANDLE;
    VkQueue shadowTransferQueue_ = VK_NULL_HANDLE;
    uint32_t mainQueueFamily_ = 0;
    uint32_t transferQueueFamily_ = 0;
    VkCommandPool cmdPool_ = VK_NULL_HANDLE;
    VkFence frameSubmitFence_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memProps_{};
    uint64_t shadowDeviceLocalTotalBytes_ = 0;

    PingPongSlot pingPong_[2]{};
    int activeSlot_ = 0;
    LayerFramePacer pacer_;

    std::atomic<uint64_t> shadowVramAllocatedBytes_{0};
    std::atomic<uint64_t> tdrRecoveries_{0};
    std::atomic<uint64_t> pingPongTransfers_{0};
    std::atomic<uint64_t> shadowFramesExecuted_{0};

    ShadowDeviceDispatch fn_{};
};

} // namespace cfr::layer
