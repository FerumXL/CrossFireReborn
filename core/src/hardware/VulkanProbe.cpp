#include "cfr/hardware/VulkanProbe.h"
#include "cfr/common/Logger.h"

#include <windows.h>

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstring>
#include <sstream>
#include <unordered_set>

namespace cfr {

namespace {

std::string formatVkVersion(uint32_t ver) {
    std::ostringstream oss;
    oss << VK_API_VERSION_MAJOR(ver) << '.'
        << VK_API_VERSION_MINOR(ver) << '.'
        << VK_API_VERSION_PATCH(ver);
    return oss.str();
}

std::string vkDeviceTypeToString(VkPhysicalDeviceType t) {
    switch (t) {
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "Discrete GPU";
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "Integrated GPU";
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "Virtual GPU";
        case VK_PHYSICAL_DEVICE_TYPE_CPU: return "CPU";
        default: return "Other";
    }
}

} // namespace

VulkanProbeResult VulkanProbe::probe() const {
    VulkanProbeResult result;

    HMODULE vkModule = LoadLibraryW(L"vulkan-1.dll");
    if (!vkModule) {
        result.errorMessage = "vulkan-1.dll не найден в системе";
        result.multiGpu.vulkanRuntimeAvailable = false;
        result.multiGpu.p2pStatusReason = "Vulkan runtime недоступен";
        Logger::warn("VulkanProbe", "vulkan-1.dll not found on this system");
        return result;
    }

    struct ModuleGuard {
        HMODULE mod;
        ~ModuleGuard() { if (mod) FreeLibrary(mod); }
    } guard{vkModule};

    auto pfnGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        GetProcAddress(vkModule, "vkGetInstanceProcAddr"));
    if (!pfnGetInstanceProcAddr) {
        result.errorMessage = "vkGetInstanceProcAddr не найден в vulkan-1.dll";
        return result;
    }

    result.runtimeLoaded = true;
    result.multiGpu.vulkanRuntimeAvailable = true;

    auto pfnEnumerateInstanceVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        pfnGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"));
    uint32_t loaderVersion = VK_API_VERSION_1_0;
    if (pfnEnumerateInstanceVersion && pfnEnumerateInstanceVersion(&loaderVersion) == VK_SUCCESS) {
        result.loaderApiVersion = formatVkVersion(loaderVersion);
    } else {
        result.loaderApiVersion = "1.0.0";
    }

    auto pfnEnumerateInstanceExtensionProperties = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        pfnGetInstanceProcAddr(nullptr, "vkEnumerateInstanceExtensionProperties"));
    auto pfnCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(
        pfnGetInstanceProcAddr(nullptr, "vkCreateInstance"));

    if (!pfnCreateInstance) {
        result.errorMessage = "vkCreateInstance недоступен";
        return result;
    }

    // Check available instance extensions (keep Vulkan 1.0/1.1/1.2 compatible for GCN 1.0!)
    std::unordered_set<std::string> availInstExts;
    if (pfnEnumerateInstanceExtensionProperties) {
        uint32_t extCount = 0;
        if (pfnEnumerateInstanceExtensionProperties(nullptr, &extCount, nullptr) == VK_SUCCESS && extCount > 0) {
            std::vector<VkExtensionProperties> exts(extCount);
            if (pfnEnumerateInstanceExtensionProperties(nullptr, &extCount, exts.data()) == VK_SUCCESS) {
                for (const auto& e : exts) {
                    availInstExts.insert(e.extensionName);
                }
            }
        }
    }

    // Request Vulkan 1.1 if loader supports it (needed for VkPhysicalDeviceIDProperties & DeviceGroups)
    // GCN 1.0 on Adrenalin 21.5.2/22.6.1 supports up to Vulkan 1.2.
    uint32_t requestedApi = (loaderVersion >= VK_API_VERSION_1_1) ? VK_API_VERSION_1_1 : VK_API_VERSION_1_0;

    std::vector<const char*> enabledInstExts;
    if (requestedApi == VK_API_VERSION_1_0) {
        if (availInstExts.count(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) {
            enabledInstExts.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
        }
        if (availInstExts.count(VK_KHR_DEVICE_GROUP_CREATION_EXTENSION_NAME)) {
            enabledInstExts.push_back(VK_KHR_DEVICE_GROUP_CREATION_EXTENSION_NAME);
        }
    }

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "CrossFire Reborn Core";
    appInfo.applicationVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    appInfo.pEngineName = "CrossFireReborn";
    appInfo.engineVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    appInfo.apiVersion = requestedApi;

    VkInstanceCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    createInfo.pApplicationInfo = &appInfo;
    createInfo.enabledExtensionCount = static_cast<uint32_t>(enabledInstExts.size());
    createInfo.ppEnabledExtensionNames = enabledInstExts.empty() ? nullptr : enabledInstExts.data();

    VkInstance instance = VK_NULL_HANDLE;
    VkResult vkRes = pfnCreateInstance(&createInfo, nullptr, &instance);
    if (vkRes != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        result.errorMessage = "vkCreateInstance завершился с кодом " + std::to_string(static_cast<int>(vkRes));
        Logger::warn("VulkanProbe", "vkCreateInstance failed with VkResult={}", static_cast<int>(vkRes));
        return result;
    }

    auto pfnDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(
        pfnGetInstanceProcAddr(instance, "vkDestroyInstance"));
    struct InstanceGuard {
        VkInstance inst;
        PFN_vkDestroyInstance destroy;
        ~InstanceGuard() { if (inst && destroy) destroy(inst, nullptr); }
    } instGuard{instance, pfnDestroyInstance};

    auto pfnEnumeratePhysicalDevices = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
        pfnGetInstanceProcAddr(instance, "vkEnumeratePhysicalDevices"));
    auto pfnGetPhysicalDeviceProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        pfnGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties"));
    auto pfnGetPhysicalDeviceProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
        pfnGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2"));
    if (!pfnGetPhysicalDeviceProperties2) {
        pfnGetPhysicalDeviceProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
            pfnGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2KHR"));
    }
    auto pfnGetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        pfnGetInstanceProcAddr(instance, "vkGetPhysicalDeviceMemoryProperties"));
    auto pfnGetPhysicalDeviceQueueFamilyProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        pfnGetInstanceProcAddr(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
    auto pfnEnumerateDeviceExtensionProperties = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        pfnGetInstanceProcAddr(instance, "vkEnumerateDeviceExtensionProperties"));
    auto pfnEnumeratePhysicalDeviceGroups = reinterpret_cast<PFN_vkEnumeratePhysicalDeviceGroups>(
        pfnGetInstanceProcAddr(instance, "vkEnumeratePhysicalDeviceGroups"));
    if (!pfnEnumeratePhysicalDeviceGroups) {
        pfnEnumeratePhysicalDeviceGroups = reinterpret_cast<PFN_vkEnumeratePhysicalDeviceGroups>(
            pfnGetInstanceProcAddr(instance, "vkEnumeratePhysicalDeviceGroupsKHR"));
    }

    if (!pfnEnumeratePhysicalDevices || !pfnGetPhysicalDeviceProperties) {
        result.errorMessage = "Не удалось получить базовые функции Vulkan";
        return result;
    }

    uint32_t devCount = 0;
    if (pfnEnumeratePhysicalDevices(instance, &devCount, nullptr) != VK_SUCCESS || devCount == 0) {
        result.multiGpu.vulkanPhysicalDeviceCount = 0;
        result.multiGpu.p2pStatusReason = "Физические устройства Vulkan не обнаружены";
        Logger::warn("VulkanProbe", "No Vulkan physical devices found");
        return result;
    }

    std::vector<VkPhysicalDevice> physDevs(devCount);
    if (pfnEnumeratePhysicalDevices(instance, &devCount, physDevs.data()) != VK_SUCCESS) {
        result.errorMessage = "Ошибка перечисления физических устройств Vulkan";
        return result;
    }

    result.multiGpu.vulkanPhysicalDeviceCount = devCount;

    static const std::vector<std::string> kInterestingExtensions = {
        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
        VK_KHR_EXTERNAL_FENCE_WIN32_EXTENSION_NAME,
        VK_KHR_DEVICE_GROUP_EXTENSION_NAME,
        VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
        VK_EXT_MEMORY_BUDGET_EXTENSION_NAME,
        VK_EXT_PCI_BUS_INFO_EXTENSION_NAME,
        VK_KHR_SWAPCHAIN_EXTENSION_NAME
    };

    for (VkPhysicalDevice phys : physDevs) {
        VulkanProbedDevice dev;
        VkPhysicalDeviceProperties props{};
        pfnGetPhysicalDeviceProperties(phys, &props);

        dev.deviceName = props.deviceName;
        dev.vendorId = props.vendorID;
        dev.deviceId = props.deviceID;
        dev.caps.supported = true;
        dev.caps.apiVersionRaw = props.apiVersion;
        dev.caps.apiVersion = formatVkVersion(props.apiVersion);
        dev.caps.driverVersionRaw = props.driverVersion;
        dev.caps.deviceType = vkDeviceTypeToString(props.deviceType);

        // Query LUID via VkPhysicalDeviceIDProperties (Vulkan 1.1+)
        if (pfnGetPhysicalDeviceProperties2 && props.apiVersion >= VK_API_VERSION_1_1) {
            VkPhysicalDeviceIDProperties idProps{};
            idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
            VkPhysicalDeviceProperties2 props2{};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            props2.pNext = &idProps;
            pfnGetPhysicalDeviceProperties2(phys, &props2);

            if (idProps.deviceLUIDValid == VK_TRUE) {
                LUID winLuid{};
                std::memcpy(&winLuid, idProps.deviceLUID, sizeof(LUID));
                AdapterLuid luid;
                luid.lowPart = winLuid.LowPart;
                luid.highPart = winLuid.HighPart;
                dev.luid = luid;
            }
        }

        // Memory heaps & properties
        if (pfnGetPhysicalDeviceMemoryProperties) {
            VkPhysicalDeviceMemoryProperties memProps{};
            pfnGetPhysicalDeviceMemoryProperties(phys, &memProps);

            for (uint32_t h = 0; h < memProps.memoryHeapCount; ++h) {
                VulkanMemoryHeapInfo hi;
                hi.heapIndex = h;
                hi.sizeBytes = memProps.memoryHeaps[h].size;
                hi.deviceLocal = (memProps.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0;
                hi.multiInstance = (memProps.memoryHeaps[h].flags & VK_MEMORY_HEAP_MULTI_INSTANCE_BIT) != 0;
                dev.caps.memoryHeaps.push_back(hi);
            }

            for (uint32_t t = 0; t < memProps.memoryTypeCount; ++t) {
                VkMemoryPropertyFlags flags = memProps.memoryTypes[t].propertyFlags;
                if ((flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
                    (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
                    dev.caps.supportsHostCoherent = true;
                }
                if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
                    (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
                    dev.caps.supportsHostVisibleDeviceLocal = true;
                }
            }
        }

        // Queue families
        if (pfnGetPhysicalDeviceQueueFamilyProperties) {
            uint32_t qCount = 0;
            pfnGetPhysicalDeviceQueueFamilyProperties(phys, &qCount, nullptr);
            if (qCount > 0) {
                std::vector<VkQueueFamilyProperties> queues(qCount);
                pfnGetPhysicalDeviceQueueFamilyProperties(phys, &qCount, queues.data());
                for (const auto& q : queues) {
                    bool gfx = (q.queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
                    bool comp = (q.queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
                    bool xfer = (q.queueFlags & VK_QUEUE_TRANSFER_BIT) != 0;
                    if (gfx) {
                        dev.caps.hasGraphicsQueue = true;
                        dev.caps.graphicsQueueCount += q.queueCount;
                    }
                    if (comp) {
                        dev.caps.hasComputeQueue = true;
                        dev.caps.computeQueueCount += q.queueCount;
                    }
                    if (xfer && !gfx && !comp) {
                        dev.caps.hasDedicatedTransferQueue = true;
                        dev.caps.transferQueueCount += q.queueCount;
                    }
                }
            }
        }

        // Device extensions
        if (pfnEnumerateDeviceExtensionProperties) {
            uint32_t extCount = 0;
            if (pfnEnumerateDeviceExtensionProperties(phys, nullptr, &extCount, nullptr) == VK_SUCCESS && extCount > 0) {
                std::vector<VkExtensionProperties> exts(extCount);
                if (pfnEnumerateDeviceExtensionProperties(phys, nullptr, &extCount, exts.data()) == VK_SUCCESS) {
                    std::unordered_set<std::string> extSet;
                    for (const auto& e : exts) {
                        extSet.insert(e.extensionName);
                    }
                    dev.caps.supportsExternalMemoryWin32 = extSet.count(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) > 0;
                    dev.caps.supportsDeviceGroup =
                        (props.apiVersion >= VK_API_VERSION_1_1) ||
                        (extSet.count(VK_KHR_DEVICE_GROUP_EXTENSION_NAME) > 0);

                    for (const auto& interesting : kInterestingExtensions) {
                        if (extSet.count(interesting) > 0) {
                            dev.caps.keyExtensions.push_back(interesting);
                        }
                    }
                }
            }
        }

        result.devices.push_back(std::move(dev));
    }

    // Probe Vulkan Device Groups for Multi-GPU / Peer-to-Peer support
    if (pfnEnumeratePhysicalDeviceGroups) {
        uint32_t groupCount = 0;
        if (pfnEnumeratePhysicalDeviceGroups(instance, &groupCount, nullptr) == VK_SUCCESS && groupCount > 0) {
            std::vector<VkPhysicalDeviceGroupProperties> groups(groupCount);
            for (auto& g : groups) {
                g.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES;
            }
            if (pfnEnumeratePhysicalDeviceGroups(instance, &groupCount, groups.data()) == VK_SUCCESS) {
                result.multiGpu.vulkanDeviceGroupCount = groupCount;
                for (const auto& g : groups) {
                    if (g.physicalDeviceCount > 1) {
                        result.multiGpu.hasMultiDeviceGroup = true;
                        if (g.subsetAllocation == VK_TRUE) {
                            result.multiGpu.subsetAllocationSupported = true;
                        }
                    }
                }
            }
        }
    }

    if (result.multiGpu.hasMultiDeviceGroup) {
        result.multiGpu.p2pLikelyAvailable = true;
        result.multiGpu.p2pStatusReason =
            "Обнаружена Vulkan Device Group (>1 GPU); требуется бенчмарк P2P в Фазе 3";
    } else if (devCount >= 2) {
        result.multiGpu.p2pLikelyAvailable = false;
        result.multiGpu.p2pStatusReason =
            "Видеокарты находятся в отдельных Device Group — основной маршрут обмена: Staging через системную RAM";
    } else {
        result.multiGpu.p2pLikelyAvailable = false;
        result.multiGpu.p2pStatusReason =
            "Обнаружена только одна Vulkan GPU — режим Single GPU";
    }

    Logger::info("VulkanProbe", "Loaded Vulkan loader {}, found {} physical devices, {} device groups",
        result.loaderApiVersion, devCount, result.multiGpu.vulkanDeviceGroupCount);

    return result;
}

} // namespace cfr
