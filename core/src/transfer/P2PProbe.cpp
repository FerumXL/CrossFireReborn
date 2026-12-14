#include "cfr/transfer/P2PProbe.h"
#include "cfr/common/Logger.h"

#include <sstream>
#include <vector>

namespace cfr {

P2PProbeResult P2PProbe::probe(const VulkanContext& vkCtx) const {
    P2PProbeResult res;
    if (!vkCtx.isInitialized() || vkCtx.instance() == VK_NULL_HANDLE) {
        res.vulkanAvailable = false;
        res.p2pSupported = false;
        res.statusLabel = "P2P Unavailable (Fallback: System RAM Staging)";
        res.reason = "Vulkan недоступен на данной системе";
        return res;
    }

    res.vulkanAvailable = true;
    auto pfnGetInst = vkCtx.getInstanceProcAddr();
    auto pfnGetDev = vkCtx.getDeviceProcAddr();

    if (vkCtx.hasPrimary() && vkCtx.hasSecondary()) {
        res.gpuPairDescription = vkCtx.primaryDevice()->deviceName + " + " + vkCtx.secondaryDevice()->deviceName;
    } else if (vkCtx.hasPrimary()) {
        res.gpuPairDescription = vkCtx.primaryDevice()->deviceName + " (Single GPU)";
    }

    auto pfnEnumGroups = reinterpret_cast<PFN_vkEnumeratePhysicalDeviceGroups>(
        pfnGetInst(vkCtx.instance(), "vkEnumeratePhysicalDeviceGroups"));
    if (!pfnEnumGroups) {
        pfnEnumGroups = reinterpret_cast<PFN_vkEnumeratePhysicalDeviceGroups>(
            pfnGetInst(vkCtx.instance(), "vkEnumeratePhysicalDeviceGroupsKHR"));
    }

    if (!pfnEnumGroups) {
        res.p2pSupported = false;
        res.statusLabel = "P2P Unavailable (Fallback: System RAM Staging)";
        res.reason = "Драйвер не поддерживает vkEnumeratePhysicalDeviceGroups (требуется Vulkan 1.1+)";
        return res;
    }

    uint32_t groupCount = 0;
    if (pfnEnumGroups(vkCtx.instance(), &groupCount, nullptr) != VK_SUCCESS || groupCount == 0) {
        res.p2pSupported = false;
        res.statusLabel = "P2P Unavailable (Fallback: System RAM Staging)";
        res.reason = "Vulkan не вернул ни одной Device Group";
        return res;
    }

    std::vector<VkPhysicalDeviceGroupProperties> groups(groupCount);
    for (auto& g : groups) {
        g.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES;
        g.pNext = nullptr;
    }
    if (pfnEnumGroups(vkCtx.instance(), &groupCount, groups.data()) != VK_SUCCESS) {
        res.p2pSupported = false;
        res.statusLabel = "P2P Unavailable (Fallback: System RAM Staging)";
        res.reason = "Ошибка чтения VkPhysicalDeviceGroupProperties";
        return res;
    }

    res.deviceGroupCount = groupCount;

    const VkPhysicalDeviceGroupProperties* multiGroup = nullptr;
    for (const auto& g : groups) {
        if (g.physicalDeviceCount > res.maxPeerDevicesInGroup) {
            res.maxPeerDevicesInGroup = g.physicalDeviceCount;
        }
        if (g.physicalDeviceCount >= 2 && !multiGroup) {
            multiGroup = &g;
        }
    }

    if (!multiGroup) {
        res.p2pSupported = false;
        res.statusLabel = "P2P Unavailable (Fallback: System RAM Staging)";
        if (vkCtx.hasPrimary() && vkCtx.hasSecondary() &&
            vkCtx.primaryDevice()->vendorId != vkCtx.secondaryDevice()->vendorId) {
            res.reason = "Видеокарты разных производителей не объединяются в Vulkan Device Group — используется обмен через ОЗУ";
        } else if (!vkCtx.hasSecondary()) {
            res.reason = "Обнаружена только 1 видеокарта с поддержкой Vulkan — используется обмен GPU ↔ ОЗУ";
        } else {
            res.reason = "Драйвер/материнская плата не объединили GPU в единую Vulkan Device Group — используется System RAM Staging";
        }
        Logger::info("P2PProbe", "{} ({})", res.statusLabel, res.reason);
        return res;
    }

    // Found a real multi-GPU device group! Attempt to create a Device Group VkDevice
    // and query VK_PEER_MEMORY_FEATURE_COPY_SRC_BIT / COPY_DST_BIT honestly.
    auto pfnCreateDevice = reinterpret_cast<PFN_vkCreateDevice>(
        pfnGetInst(vkCtx.instance(), "vkCreateDevice"));
    auto pfnGetMemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        pfnGetInst(vkCtx.instance(), "vkGetPhysicalDeviceMemoryProperties"));

    if (!pfnCreateDevice || !pfnGetMemProps) {
        res.p2pSupported = false;
        res.statusLabel = "P2P Unavailable (Fallback: System RAM Staging)";
        res.reason = "Функции создания Device Group недоступны";
        return res;
    }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = 0;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;

    VkDeviceGroupDeviceCreateInfo groupCi{};
    groupCi.sType = VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO;
    groupCi.physicalDeviceCount = multiGroup->physicalDeviceCount;
    groupCi.pPhysicalDevices = multiGroup->physicalDevices;

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = &groupCi;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;

    VkDevice groupDevice = VK_NULL_HANDLE;
    VkResult createRes = pfnCreateDevice(multiGroup->physicalDevices[0], &dci, nullptr, &groupDevice);
    if (createRes != VK_SUCCESS || groupDevice == VK_NULL_HANDLE) {
        res.p2pSupported = false;
        res.statusLabel = "P2P Unavailable (Fallback: System RAM Staging)";
        res.reason = "Не удалось создать логическое устройство Device Group (VkResult=" +
                     std::to_string(static_cast<int>(createRes)) + ")";
        Logger::info("P2PProbe", "{} ({})", res.statusLabel, res.reason);
        return res;
    }

    auto pfnDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(pfnGetDev(groupDevice, "vkDestroyDevice"));
    auto pfnGetPeerFeatures = reinterpret_cast<PFN_vkGetDeviceGroupPeerMemoryFeatures>(
        pfnGetDev(groupDevice, "vkGetDeviceGroupPeerMemoryFeatures"));
    if (!pfnGetPeerFeatures) {
        pfnGetPeerFeatures = reinterpret_cast<PFN_vkGetDeviceGroupPeerMemoryFeatures>(
            pfnGetDev(groupDevice, "vkGetDeviceGroupPeerMemoryFeaturesKHR"));
    }

    if (pfnGetPeerFeatures) {
        VkPhysicalDeviceMemoryProperties memProps{};
        pfnGetMemProps(multiGroup->physicalDevices[0], &memProps);
        for (uint32_t heapIdx = 0; heapIdx < memProps.memoryHeapCount; ++heapIdx) {
            if (!(memProps.memoryHeaps[heapIdx].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
            VkPeerMemoryFeatureFlags flags = 0;
            pfnGetPeerFeatures(groupDevice, heapIdx, 0, 1, &flags);
            if (flags & VK_PEER_MEMORY_FEATURE_COPY_SRC_BIT) res.peerCopySrcSupported = true;
            if (flags & VK_PEER_MEMORY_FEATURE_COPY_DST_BIT) res.peerCopyDstSupported = true;
        }
    }

    if (pfnDestroyDevice) {
        pfnDestroyDevice(groupDevice, nullptr);
    }

    if (res.peerCopySrcSupported && res.peerCopyDstSupported) {
        res.p2pSupported = true;
        res.statusLabel = "P2P Supported (Vulkan Linked Device Group / Bridge)";
        res.reason = "Подтверждена аппаратная поддержка Vulkan Linked Device Group (COPY_SRC + COPY_DST) для " +
                     res.gpuPairDescription + " — активен прямой P2P обмен без копирования через CPU";
    } else {
        res.p2pSupported = false;
        res.statusLabel = "P2P Unavailable (Fallback: System RAM Staging)";
        res.reason = "Device Group найдена, но флаги VK_PEER_MEMORY_FEATURE_COPY_SRC/DST не поддерживаются";
    }

    Logger::info("P2PProbe", "{} ({})", res.statusLabel, res.reason);
    return res;
}

} // namespace cfr
