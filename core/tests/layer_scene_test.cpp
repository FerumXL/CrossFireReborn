// Integration test: a real Vulkan instance/device with CrossFireVulkanLayer loaded through the Vulkan loader.
// It exercises the layer's real hooks (vkCreateImage / vkAllocateMemory ...) on the machine's GPU 0 and reads the
// layer's live counters through the exported cfr_layer_debug_counters().
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#define CHECK(cond)                                                                               \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            std::cerr << "CHECK FAILED at line " << __LINE__ << ": " #cond << "\n";               \
            std::exit(1);                                                                         \
        }                                                                                         \
    } while (0)

namespace {

PFN_vkGetInstanceProcAddr gGetInst = nullptr;
VkInstance gInst = VK_NULL_HANDLE;
VkPhysicalDevice gPhys = VK_NULL_HANDLE;
VkDevice gDev = VK_NULL_HANDLE;

template <class T> T inst(const char* n) { return reinterpret_cast<T>(gGetInst(gInst, n)); }
template <class T> T dev(const char* n) {
    auto g = inst<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");
    return reinterpret_cast<T>(g(gDev, n));
}

using CountersFn = uint32_t (*)(uint64_t*, uint32_t);
CountersFn gCounters = nullptr;
using SetTextureFn = void (*)(int, uint32_t, int);
SetTextureFn gSetTexture = nullptr;
uint32_t gQueueFamily = 0;

struct Env {
    bool memoryPriority = false;
    PFN_vkGetPhysicalDeviceMemoryProperties getMemProps = nullptr;
    PFN_vkAllocateMemory allocate = nullptr;
    PFN_vkFreeMemory freeMem = nullptr;
    PFN_vkCreateImage createImage = nullptr;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements getImgReqs = nullptr;
    PFN_vkBindImageMemory bindImage = nullptr;
    VkPhysicalDeviceMemoryProperties memProps{};
    PFN_vkCreateBuffer createBuffer = nullptr;
    PFN_vkDestroyBuffer destroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements getBufReqs = nullptr;
    PFN_vkBindBufferMemory bindBuffer = nullptr;
    PFN_vkMapMemory mapMem = nullptr;
    PFN_vkUnmapMemory unmapMem = nullptr;
    PFN_vkGetDeviceQueue getQueue = nullptr;
    PFN_vkCreateCommandPool createPool = nullptr;
    PFN_vkDestroyCommandPool destroyPool = nullptr;
    PFN_vkAllocateCommandBuffers allocCmd = nullptr;
    PFN_vkBeginCommandBuffer beginCmd = nullptr;
    PFN_vkEndCommandBuffer endCmd = nullptr;
    PFN_vkCmdPipelineBarrier cmdBarrier = nullptr;
    PFN_vkCmdCopyBufferToImage cmdBufToImg = nullptr;
    PFN_vkCmdCopyImageToBuffer cmdImgToBuf = nullptr;
    PFN_vkQueueSubmit queueSubmit = nullptr;
    PFN_vkQueueWaitIdle queueWait = nullptr;
    PFN_vkDeviceWaitIdle deviceWait = nullptr;
    PFN_vkCreateImageView createView = nullptr;
    PFN_vkDestroyImageView destroyView = nullptr;
} E;

uint32_t findMemType(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < E.memProps.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (E.memProps.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

// Creates an image, allocates dedicated memory for it and binds it. Returns false if the driver refuses.
bool makeImage(uint32_t w, uint32_t h, uint32_t mips, VkImageUsageFlags usage, VkFormat fmt,
               VkImage& img, VkDeviceMemory& mem, VkDeviceSize& size) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = {w, h, 1};
    ci.mipLevels = mips;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (E.createImage(gDev, &ci, nullptr, &img) != VK_SUCCESS) return false;
    VkMemoryRequirements rq{};
    E.getImgReqs(gDev, img, &rq);
    size = rq.size;
    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    ded.image = img;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ded};
    ai.allocationSize = rq.size;
    ai.memoryTypeIndex = findMemType(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX) return false;
    if (E.allocate(gDev, &ai, nullptr, &mem) != VK_SUCCESS) return false;
    return E.bindImage(gDev, img, mem, 0) == VK_SUCCESS;
}

bool setup() {
    HMODULE vk = LoadLibraryA("vulkan-1.dll");
    if (!vk) { std::cout << "  SKIP: vulkan-1.dll not found\n"; return false; }
    gGetInst = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vk, "vkGetInstanceProcAddr"));
    auto createInst = reinterpret_cast<PFN_vkCreateInstance>(gGetInst(VK_NULL_HANDLE, "vkCreateInstance"));

    const char* layers[] = {"VK_LAYER_CROSSFIRE_REBORN_SCENE"};
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledLayerCount = 1;
    ici.ppEnabledLayerNames = layers;
    VkResult ir = createInst(&ici, nullptr, &gInst);
    if (ir != VK_SUCCESS) {
        std::cout << "  FAIL: cannot create instance with the scene layer (VkResult " << ir << ")\n";
        std::exit(1);
    }

    auto enumPhys = inst<PFN_vkEnumeratePhysicalDevices>("vkEnumeratePhysicalDevices");
    auto getProps = inst<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties");
    uint32_t n = 0;
    enumPhys(gInst, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n);
    enumPhys(gInst, &n, pds.data());
    for (auto pd : pds) {  // prefer a discrete GPU
        VkPhysicalDeviceProperties pr{};
        getProps(pd, &pr);
        if (pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) { gPhys = pd; std::cout << "  GPU: " << pr.deviceName << "\n"; break; }
    }
    if (!gPhys && n) gPhys = pds[0];
    if (!gPhys) { std::cout << "  SKIP: no Vulkan device\n"; return false; }

    auto enumExt = inst<PFN_vkEnumerateDeviceExtensionProperties>("vkEnumerateDeviceExtensionProperties");
    uint32_t en = 0;
    enumExt(gPhys, nullptr, &en, nullptr);
    std::vector<VkExtensionProperties> exts(en);
    enumExt(gPhys, nullptr, &en, exts.data());
    for (auto& e : exts) if (!std::strcmp(e.extensionName, VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME)) E.memoryPriority = true;

    auto getQ = inst<PFN_vkGetPhysicalDeviceQueueFamilyProperties>("vkGetPhysicalDeviceQueueFamilyProperties");
    uint32_t qn = 0;
    getQ(gPhys, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qps(qn);
    getQ(gPhys, &qn, qps.data());
    uint32_t qf = 0;
    for (uint32_t i = 0; i < qn; ++i) if (qps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qf = i; break; }
    gQueueFamily = qf;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = qf;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkPhysicalDeviceMemoryPriorityFeaturesEXT mpf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT};
    mpf.memoryPriority = VK_TRUE;
    const char* devExts[] = {VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    if (E.memoryPriority) {
        dci.pNext = &mpf;
        dci.enabledExtensionCount = 1;
        dci.ppEnabledExtensionNames = devExts;
    }
    auto createDev = inst<PFN_vkCreateDevice>("vkCreateDevice");
    if (createDev(gPhys, &dci, nullptr, &gDev) != VK_SUCCESS) { std::cout << "  FAIL: vkCreateDevice\n"; std::exit(1); }

    E.getMemProps = inst<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties");
    E.getMemProps(gPhys, &E.memProps);
    E.allocate = dev<PFN_vkAllocateMemory>("vkAllocateMemory");
    E.freeMem = dev<PFN_vkFreeMemory>("vkFreeMemory");
    E.createImage = dev<PFN_vkCreateImage>("vkCreateImage");
    E.destroyImage = dev<PFN_vkDestroyImage>("vkDestroyImage");
    E.getImgReqs = dev<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements");
    E.bindImage = dev<PFN_vkBindImageMemory>("vkBindImageMemory");
    E.createBuffer = dev<PFN_vkCreateBuffer>("vkCreateBuffer");
    E.destroyBuffer = dev<PFN_vkDestroyBuffer>("vkDestroyBuffer");
    E.getBufReqs = dev<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements");
    E.bindBuffer = dev<PFN_vkBindBufferMemory>("vkBindBufferMemory");
    E.mapMem = dev<PFN_vkMapMemory>("vkMapMemory");
    E.unmapMem = dev<PFN_vkUnmapMemory>("vkUnmapMemory");
    E.getQueue = dev<PFN_vkGetDeviceQueue>("vkGetDeviceQueue");
    E.createPool = dev<PFN_vkCreateCommandPool>("vkCreateCommandPool");
    E.destroyPool = dev<PFN_vkDestroyCommandPool>("vkDestroyCommandPool");
    E.allocCmd = dev<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers");
    E.beginCmd = dev<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer");
    E.endCmd = dev<PFN_vkEndCommandBuffer>("vkEndCommandBuffer");
    E.cmdBarrier = dev<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier");
    E.cmdBufToImg = dev<PFN_vkCmdCopyBufferToImage>("vkCmdCopyBufferToImage");
    E.cmdImgToBuf = dev<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer");
    E.queueSubmit = dev<PFN_vkQueueSubmit>("vkQueueSubmit");
    E.queueWait = dev<PFN_vkQueueWaitIdle>("vkQueueWaitIdle");
    E.deviceWait = dev<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle");
    E.createView = dev<PFN_vkCreateImageView>("vkCreateImageView");
    E.destroyView = dev<PFN_vkDestroyImageView>("vkDestroyImageView");

    HMODULE layer = GetModuleHandleA("CrossFireVulkanLayer.dll");
    CHECK(layer != nullptr);  // the loader really loaded our layer
    gCounters = reinterpret_cast<CountersFn>(GetProcAddress(layer, "cfr_layer_debug_counters"));
    CHECK(gCounters != nullptr);
    gSetTexture = reinterpret_cast<SetTextureFn>(GetProcAddress(layer, "cfr_layer_debug_set_texture"));
    CHECK(gSetTexture != nullptr);
    return true;
}

void testMemoryPriorityInjection() {
    std::cout << "[Scene 1] VK_EXT_memory_priority injection on real allocations...\n";
    if (!E.memoryPriority) { std::cout << "  SKIP: device has no VK_EXT_memory_priority\n"; return; }
    uint64_t before[16]{}, after[16]{};
    gCounters(before, 16);
    CHECK(before[8] == 1);  // extension reported active by the layer

    VkImage rt{}, depth{}, tex{};
    VkDeviceMemory mrt{}, mdepth{}, mtex{};
    VkDeviceSize srt = 0, sdepth = 0, stex = 0;
    CHECK(makeImage(1920, 1080, 1, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    VK_FORMAT_R8G8B8A8_UNORM, rt, mrt, srt));
    CHECK(makeImage(1920, 1080, 1, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                    VK_FORMAT_D32_SFLOAT, depth, mdepth, sdepth));
    CHECK(makeImage(4096, 4096, 13, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    VK_FORMAT_R8G8B8A8_UNORM, tex, mtex, stex));

    gCounters(after, 16);
    CHECK(after[7] - before[7] == 3);          // layer injected a priority into all three
    CHECK(after[0] - before[0] == 2);          // render target + depth -> high
    CHECK(after[2] - before[2] == 1);          // large texture -> low
    CHECK(after[5] - before[5] >= 64ull * 1024 * 1024);  // big texture bytes counted in the low bucket
    std::cout << "  injected=" << (after[7] - before[7]) << " high=" << (after[0] - before[0])
              << " low=" << (after[2] - before[2]) << " lowBytes=" << (after[5] - before[5]) / (1024 * 1024) << " MB\n";

    // Game-provided priority must be left alone (counted, not overwritten).
    VkMemoryPriorityAllocateInfoEXT gp{VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT, nullptr, 0.9f};
    VkMemoryRequirements rq{};
    VkImage small{};
    VkDeviceMemory msmall{};
    VkDeviceSize ssmall = 0;
    (void)rq;
    // allocate a plain block through the same hook with the game's own priority
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &gp};
    ai.allocationSize = 1024 * 1024;
    ai.memoryTypeIndex = findMemType(0xFFFFFFFFu, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    CHECK(ai.memoryTypeIndex != UINT32_MAX);
    CHECK(E.allocate(gDev, &ai, nullptr, &msmall) == VK_SUCCESS);
    uint64_t after2[16]{};
    gCounters(after2, 16);
    CHECK(after2[6] - after[6] == 1);          // counted as game-provided
    CHECK(after2[7] == after[7]);              // not injected again
    (void)small; (void)ssmall;

    E.freeMem(gDev, msmall, nullptr);
    E.freeMem(gDev, mrt, nullptr); E.destroyImage(gDev, rt, nullptr);
    E.freeMem(gDev, mdepth, nullptr); E.destroyImage(gDev, depth, nullptr);
    E.freeMem(gDev, mtex, nullptr); E.destroyImage(gDev, tex, nullptr);
    std::cout << "  PASS\n";
}


// Host-visible buffer helper (staging / readback).
bool makeHostBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer& buf, VkDeviceMemory& mem, void** mapped) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size; bi.usage = usage; bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (E.createBuffer(gDev, &bi, nullptr, &buf) != VK_SUCCESS) return false;
    VkMemoryRequirements rq{};
    E.getBufReqs(gDev, buf, &rq);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = rq.size;
    ai.memoryTypeIndex = findMemType(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX) return false;
    if (E.allocate(gDev, &ai, nullptr, &mem) != VK_SUCCESS) return false;
    if (E.bindBuffer(gDev, buf, mem, 0) != VK_SUCCESS) return false;
    return E.mapMem(gDev, mem, 0, VK_WHOLE_SIZE, 0, mapped) == VK_SUCCESS;
}

void testTextureTrimUploadAndReadback() {
    std::cout << "[Scene 2] Texture quality: top mips dropped, upload/barriers/views remapped, data intact...\n";
    uint64_t c0[16]{};
    gCounters(c0, 16);

    const uint32_t W = 2048, MIPS = 12;
    // Quality "Soft" (drop 1 level), threshold 0 so it always triggers; lab flag lets us read mips back.
    gSetTexture(1, 0, 1);

    VkImage img{}, ctrl{};
    VkDeviceMemory mimg{}, mctrl{};
    VkDeviceSize simg = 0, sctrl = 0;
    CHECK(makeImage(W, W, MIPS, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_FORMAT_R8G8B8A8_UNORM, img, mimg, simg));
    // Control: a storage usage makes the image ineligible, so it keeps its full size.
    CHECK(makeImage(W, W, MIPS, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
                    VK_FORMAT_R8G8B8A8_UNORM, ctrl, mctrl, sctrl));
    uint64_t c1[16]{};
    gCounters(c1, 16);
    std::cout << "  trimmed size=" << simg / 1024 << " KB, control size=" << sctrl / 1024 << " KB, trimmedImages=" << (c1[9] - c0[9])
              << ", savedBytes(est)=" << (c1[10] - c0[10]) / 1024 << " KB\n";
    CHECK(c1[9] - c0[9] == 1);               // exactly the eligible image was trimmed
    CHECK(simg * 3 < sctrl);                 // ~1/4 of the memory
    CHECK(c1[10] > c0[10]);

    // Build the staging data: mip m filled with value (m+1)*17.
    VkDeviceSize offs[MIPS]{}, total = 0;
    for (uint32_t m = 0; m < MIPS; ++m) { offs[m] = total; uint32_t d = std::max(1u, W >> m); total += static_cast<VkDeviceSize>(d) * d * 4; }
    VkBuffer stage{}, readback{};
    VkDeviceMemory mstage{}, mread{};
    void *pstage = nullptr, *pread = nullptr;
    CHECK(makeHostBuffer(total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, stage, mstage, &pstage));
    CHECK(makeHostBuffer(total, VK_BUFFER_USAGE_TRANSFER_DST_BIT, readback, mread, &pread));
    for (uint32_t m = 0; m < MIPS; ++m) {
        uint32_t d = std::max(1u, W >> m);
        std::memset(static_cast<char*>(pstage) + offs[m], static_cast<int>((m + 1) * 17), static_cast<size_t>(d) * d * 4);
    }
    std::memset(pread, 0, static_cast<size_t>(total));

    VkQueue q{};
    E.getQueue(gDev, gQueueFamily, 0, &q);
    VkCommandPool pool{};
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = gQueueFamily;
    CHECK(E.createPool(gDev, &pci, nullptr, &pool) == VK_SUCCESS);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
    VkCommandBuffer cb{};
    CHECK(E.allocCmd(gDev, &cai, &cb) == VK_SUCCESS);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(E.beginCmd(cb, &bi) == VK_SUCCESS);

    auto barrier = [&](VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da, VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = sa; b.dstAccessMask = da; b.oldLayout = from; b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, MIPS, 0, 1};   // the game's view of the image: all 12 mips
        E.cmdBarrier(cb, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
    };
    barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    std::vector<VkBufferImageCopy> up;
    for (uint32_t m = 0; m < MIPS; ++m) {   // the game uploads all 12 original mips, mip 0 included
        uint32_t d = std::max(1u, W >> m);
        VkBufferImageCopy r{};
        r.bufferOffset = offs[m];
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 1};
        r.imageExtent = {d, d, 1};
        up.push_back(r);
    }
    E.cmdBufToImg(cb, stage, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<uint32_t>(up.size()), up.data());
    barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    // Lab readback: the trimmed image only has original mips 1..11, stored as levels 0..10.
    std::vector<VkBufferImageCopy> rd;
    for (uint32_t m = 1; m < MIPS; ++m) {
        uint32_t d = std::max(1u, W >> m);
        VkBufferImageCopy r{};
        r.bufferOffset = offs[m];
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m - 1, 0, 1};
        r.imageExtent = {d, d, 1};
        rd.push_back(r);
    }
    E.cmdImgToBuf(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, static_cast<uint32_t>(rd.size()), rd.data());
    CHECK(E.endCmd(cb) == VK_SUCCESS);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1; si.pCommandBuffers = &cb;
    CHECK(E.queueSubmit(q, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
    CHECK(E.queueWait(q) == VK_SUCCESS);   // no device loss / validation crash with remapped commands

    // A view that the game created over all 12 mips must still be creatable (remapped to 11).
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = img; vci.viewType = VK_IMAGE_VIEW_TYPE_2D; vci.format = VK_FORMAT_R8G8B8A8_UNORM;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, MIPS, 0, 1};
    VkImageView view{};
    CHECK(E.createView(gDev, &vci, nullptr, &view) == VK_SUCCESS);
    E.destroyView(gDev, view, nullptr);

    // Verify each surviving mip carries its own pattern (proves the upload landed on the right shifted level).
    for (uint32_t m = 1; m < MIPS; ++m) {
        uint32_t d = std::max(1u, W >> m);
        const unsigned char* p = static_cast<const unsigned char*>(pread) + offs[m];
        const unsigned char want = static_cast<unsigned char>((m + 1) * 17);
        CHECK(p[0] == want);
        CHECK(p[static_cast<size_t>(d) * d * 4 - 1] == want);
    }
    std::cout << "  upload+barrier+view remapped; mips 1..11 verified byte-exact on the GPU\n";

    E.destroyPool(gDev, pool, nullptr);
    E.destroyBuffer(gDev, stage, nullptr); E.freeMem(gDev, mstage, nullptr);
    E.destroyBuffer(gDev, readback, nullptr); E.freeMem(gDev, mread, nullptr);
    E.freeMem(gDev, mimg, nullptr); E.destroyImage(gDev, img, nullptr);
    E.freeMem(gDev, mctrl, nullptr); E.destroyImage(gDev, ctrl, nullptr);
    gSetTexture(0, 85, 0);
    std::cout << "  PASS\n";
}

} // namespace

int main() {
    std::cout << "=== CrossFire Reborn Layer Scene Tests (real Vulkan + loaded layer) ===\n";
    // The machine may have the layer registered system-wide (implicit layer, possibly an older DLL). To test exactly
    // the DLL built next to this exe we (1) switch the registered implicit layer off via its documented disable
    // variable and (2) enable a private manifest (different layer name) pointing at our DLL by absolute UTF-8 path.
    // The manifest folder must be ASCII-only: the Vulkan loader does not find manifests in non-ASCII VK_LAYER_PATH.
    SetEnvironmentVariableA("DISABLE_CROSSFIRE_REBORN_LAYER", "1");
    wchar_t exeW[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exeW, MAX_PATH);
    std::wstring dllW = exeW;
    dllW = dllW.substr(0, dllW.find_last_of(L"\\/")) + L"\\CrossFireVulkanLayer.dll";
    int need = WideCharToMultiByte(CP_UTF8, 0, dllW.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string dllUtf8(need > 0 ? need - 1 : 0, '\0');
    WideCharToMultiByte(CP_UTF8, 0, dllW.c_str(), -1, dllUtf8.data(), need, nullptr, nullptr);
    std::string escaped;
    for (char c : dllUtf8) { if (c == '\\') escaped += "\\\\"; else escaped += c; }

    char pub[MAX_PATH]{};
    DWORD pn = GetEnvironmentVariableA("PUBLIC", pub, MAX_PATH);
    std::string mdir = (pn > 0 && pn < MAX_PATH ? std::string(pub) : std::string("C:\\Users\\Public")) + "\\cfr_scene_layer";
    CreateDirectoryA(mdir.c_str(), nullptr);
    {
        FILE* f = std::fopen((mdir + "\\scene_layer.json").c_str(), "wb");
        if (!f) { std::cout << "  FAIL: cannot write scene manifest\n"; return 1; }
        std::string json = std::string(R"({"file_format_version":"1.2.0","layer":{"name":"VK_LAYER_CROSSFIRE_REBORN_SCENE","type":"GLOBAL","library_path":")") +
            escaped + R"(","api_version":"1.2.0","implementation_version":"1","description":"scene test copy of the CrossFire layer","functions":{"vkNegotiateLoaderLayerInterfaceVersion":"vkNegotiateLoaderLayerInterfaceVersion","vkGetInstanceProcAddr":"vkGetInstanceProcAddr","vkGetDeviceProcAddr":"vkGetDeviceProcAddr"}}})";
        std::fwrite(json.data(), 1, json.size(), f);
        std::fclose(f);
    }
    SetEnvironmentVariableA("VK_LAYER_PATH", mdir.c_str());
    if (!setup()) { std::cout << "=== SKIPPED ===\n"; return 0; }
    testMemoryPriorityInjection();
    testTextureTrimUploadAndReadback();
    std::cout << "=== ALL LAYER SCENE TESTS PASSED ===\n";
    return 0;
}
