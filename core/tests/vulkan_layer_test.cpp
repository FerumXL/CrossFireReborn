#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <windows.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "cfr/hardware/HardwareManager.h"
#include "cfr/ipc/NamedPipeServer.h"
#include "cfr/monitor/GameFpsMonitor.h"
#include "cfr/monitor/GpuMonitor.h"
#include "cfr/scheduler/AdaptiveMultiGpuScheduler.h"
#include "cfr/transfer/VulkanContext.h"
#include "cfr/vram/BasicVramManager.h"

#include "../layer/HandleMapper.h"
#include "../layer/MemoryPriority.h"
#include "../layer/TextureTrim.h"
#include "../layer/ShadowGpuContext.h"

#define CFR_CHECK(cond)                                                                           \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            std::cerr << "CHECK FAILED at line " << __LINE__ << ": " #cond << "\n";               \
            std::exit(1);                                                                         \
        }                                                                                         \
    } while (0)

namespace {

std::filesystem::path getExeDir() {
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(std::wstring(buf, n)).parent_path();
}

void testManifestJson() {
    std::cout << "[Test 1] VK_LAYER_CROSSFIRE_REBORN.json manifest schema validation...\n";
    auto manifestPath = getExeDir() / L"VK_LAYER_CROSSFIRE_REBORN.json";
    CFR_CHECK(std::filesystem::exists(manifestPath));

    std::ifstream f(manifestPath);
    CFR_CHECK(f.is_open());
    auto j = nlohmann::json::parse(f);
    CFR_CHECK(j.at("file_format_version").get<std::string>() == "1.2.0");
    const auto& layer = j.at("layer");
    CFR_CHECK(layer.at("name").get<std::string>() == "VK_LAYER_CROSSFIRE_REBORN");
    CFR_CHECK(layer.at("library_path").get<std::string>() == ".\\CrossFireVulkanLayer.dll");
    CFR_CHECK(layer.at("api_version").get<std::string>() == "1.2.0");
    CFR_CHECK(layer.at("disable_environment").contains("DISABLE_CROSSFIRE_REBORN_LAYER"));
    std::cout << "  PASS\n";
}

void testLoadDllAndNegotiateAbi() {
    std::cout << "[Test 2] LoadLibrary CrossFireVulkanLayer.dll & Step 2 full Multi-GPU ABI hooks...\n";
    auto dllPath = getExeDir() / L"CrossFireVulkanLayer.dll";
    CFR_CHECK(std::filesystem::exists(dllPath));

    HMODULE hMod = LoadLibraryW(dllPath.c_str());
    CFR_CHECK(hMod != nullptr);

    using PfnNegotiate = VkResult (VKAPI_CALL*)(VkNegotiateLayerInterface*);
    auto pfnNegotiate = reinterpret_cast<PfnNegotiate>(GetProcAddress(hMod, "vkNegotiateLoaderLayerInterfaceVersion"));
    auto pfnGetInst = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(hMod, "vkGetInstanceProcAddr"));
    auto pfnGetDev = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetProcAddress(hMod, "vkGetDeviceProcAddr"));
    CFR_CHECK(pfnNegotiate != nullptr && pfnGetInst != nullptr && pfnGetDev != nullptr);

    VkNegotiateLayerInterface neg{};
    neg.sType = LAYER_NEGOTIATE_INTERFACE_STRUCT;
    neg.loaderLayerInterfaceVersion = 2;
    CFR_CHECK(pfnNegotiate(&neg) == VK_SUCCESS);
    CFR_CHECK(neg.loaderLayerInterfaceVersion == 2);

    // Instance hooks
    CFR_CHECK(neg.pfnGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance") != nullptr);
    CFR_CHECK(neg.pfnGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateDevice") != nullptr);
    CFR_CHECK(neg.pfnGetInstanceProcAddr(VK_NULL_HANDLE, "vkGetPhysicalDeviceMemoryProperties2") != nullptr);

    // Device hooks: Swapchain, Memory, Mirrored Objects/Pipelines, CommandBuffers, vkCmd*, vkQueueSubmit
    const char* kRequiredDeviceHooks[] = {
        "vkCreateSwapchainKHR", "vkDestroySwapchainKHR", "vkQueuePresentKHR", "vkQueueSubmit",
        "vkAllocateMemory", "vkFreeMemory", "vkMapMemory", "vkUnmapMemory", "vkFlushMappedMemoryRanges",
        "vkCreateBuffer", "vkDestroyBuffer", "vkCreateImage", "vkDestroyImage",
        "vkCreateImageView", "vkDestroyImageView", "vkCreateSampler", "vkDestroySampler",
        "vkCreateShaderModule", "vkDestroyShaderModule",
        "vkCreateDescriptorSetLayout", "vkCreatePipelineLayout", "vkCreateDescriptorPool", "vkAllocateDescriptorSets",
        "vkCreateRenderPass", "vkCreateFramebuffer", "vkCreateGraphicsPipelines", "vkCreateComputePipelines", "vkDestroyPipeline",
        "vkCreateCommandPool", "vkAllocateCommandBuffers", "vkBeginCommandBuffer", "vkEndCommandBuffer", "vkResetCommandBuffer",
        "vkCmdBeginRenderPass", "vkCmdEndRenderPass", "vkCmdBindPipeline", "vkCmdBindDescriptorSets",
        "vkCmdBindVertexBuffers", "vkCmdBindIndexBuffer", "vkCmdPushConstants",
        "vkCmdSetViewport", "vkCmdSetScissor", "vkCmdDraw", "vkCmdDrawIndexed",
        "vkCmdDispatch", "vkCmdCopyBuffer", "vkCmdCopyImage", "vkCmdPipelineBarrier"
    };
    for (const char* name : kRequiredDeviceHooks) {
        CFR_CHECK(neg.pfnGetDeviceProcAddr(VK_NULL_HANDLE, name) != nullptr);
    }

    FreeLibrary(hMod);
    std::cout << "  PASS (" << (sizeof(kRequiredDeviceHooks) / sizeof(kRequiredDeviceHooks[0])) << " hooked device entry points verified)\n";
}

void testLayerIpcAndLiveStrategyPush() {
    std::cout << "[Test 3] NamedPipeServer live strategy push & layer_heartbeat IPC round-trip...\n";
    cfr::HardwareManager hw;
    cfr::GpuMonitor mon(hw);
    cfr::BasicVramManager vram;
    cfr::AdaptiveMultiGpuScheduler scheduler;
    scheduler.setExperimentalMultiGpu(true);
    cfr::GameFpsMonitor gfMon;
    cfr::NamedPipeServer ipc(hw, mon, vram, R"(\\.\pipe\CrossFireLayerTestPipe)",
                             nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &scheduler, &gfMon);

    // Set strategy to CapacityMode and confirm layer_heartbeat receives it live!
    scheduler.setRequestedStrategy(cfr::SchedulerStrategy::CapacityMode);
    scheduler.evaluate(mon.getLatestSnapshot(), vram.getSummary(), nullptr, nullptr);

    auto rCfg = nlohmann::json::parse(ipc.handleRequestJson(
        R"({"cmd":"layer_set_config","fsrEnabled":true,"rcasSharpness":0.82})"));
    CFR_CHECK(rCfg.value("ok", false));
    CFR_CHECK(rCfg.value("strategy", "") == "CapacityMode");

    auto rHb = nlohmann::json::parse(ipc.handleRequestJson(
        R"({"cmd":"layer_heartbeat","pid":4242,"exeName":"DOOMEternalx64vk.exe","width":1920,"height":1080,"instantFps":144.0,"avgFps":142.5,"low1PercentFps":118.0,"low01PercentFps":105.0,"frameTimeMs":6.94,"framesCaptured":240,"fsrActive":true,"vramTrackedBytes":536870912,"vramGpu0Bytes":402653184,"vramGpu1Bytes":134217728,"offloadedCount":4,"activeGpuCount":2,"layerStrategy":"Capacity Mode"})"));
    CFR_CHECK(rHb.value("ok", false));
    CFR_CHECK(rHb.value("fsrEnabled", false) == true);
    CFR_CHECK(rHb.value("strategy", "") == "CapacityMode");

    // Switch live to Adaptive AFR and verify instant propagation
    scheduler.setRequestedStrategy(cfr::SchedulerStrategy::AdaptiveAfr);
    scheduler.evaluate(mon.getLatestSnapshot(), vram.getSummary(), nullptr, nullptr);
    auto rHb2 = nlohmann::json::parse(ipc.handleRequestJson(
        R"({"cmd":"layer_heartbeat","pid":4242,"exeName":"DOOMEternalx64vk.exe","width":1920,"height":1080,"instantFps":180.0,"avgFps":175.0,"low1PercentFps":130.0,"low01PercentFps":115.0,"frameTimeMs":5.55,"framesCaptured":300,"fsrActive":true,"vramTrackedBytes":536870912,"vramGpu0Bytes":402653184,"vramGpu1Bytes":134217728,"offloadedCount":4,"activeGpuCount":2,"layerStrategy":"Adaptive AFR"})"));
    CFR_CHECK(rHb2.value("strategy", "") == "AdaptiveAfr");

    auto m = gfMon.getMetrics();
    CFR_CHECK(m.layerConnected && m.layerFsrActive && m.layerActiveGpuCount == 2);
    CFR_CHECK(m.layerStrategy == "Adaptive AFR");
    CFR_CHECK(m.activeProvider == "VulkanLayer");

    auto resList = vram.listResources();
    bool foundGpu0 = false, foundGpu1 = false;
    for (const auto& r : resList) {
        if (r.name == "GameVRAM_GPU0_DOOMEternalx64vk.exe") foundGpu0 = true;
        if (r.name == "GameOffload_GPU1_DOOMEternalx64vk.exe") foundGpu1 = true;
    }
    CFR_CHECK(foundGpu0 && foundGpu1);
    std::cout << "  [Layer IPC] Live Strategy Switch CapacityMode -> AdaptiveAfr verified | CatalogSynced=YES\n";
    std::cout << "  PASS\n";
}

void testHandleMapperDirtyRangesAndAllStrategies() {
    std::cout << "[Test 4] HandleMapper full object/pipeline/cmd mirroring, Dirty-Range coalescing & all 7 modes...\n";

    // 1) HandleMapper full object suite
    cfr::layer::HandleMapper mapper;
    VkBuffer b0 = reinterpret_cast<VkBuffer>(0x1001), b1 = reinterpret_cast<VkBuffer>(0x2001);
    VkImage i0 = reinterpret_cast<VkImage>(0x1002), i1 = reinterpret_cast<VkImage>(0x2002);
    VkImageView iv0 = reinterpret_cast<VkImageView>(0x1003), iv1 = reinterpret_cast<VkImageView>(0x2003);
    VkPipeline p0 = reinterpret_cast<VkPipeline>(0x1004), p1 = reinterpret_cast<VkPipeline>(0x2004);
    VkRenderPass rp0 = reinterpret_cast<VkRenderPass>(0x1005), rp1 = reinterpret_cast<VkRenderPass>(0x2005);
    VkCommandBuffer cb0 = reinterpret_cast<VkCommandBuffer>(0x1006), cb1 = reinterpret_cast<VkCommandBuffer>(0x2006);

    mapper.mapBuffer(b0, b1);
    mapper.mapImage(i0, i1);
    mapper.mapImageView(iv0, iv1);
    mapper.mapPipeline(p0, p1);
    mapper.mapRenderPass(rp0, rp1);
    mapper.mapCommandBuffer(cb0, cfr::layer::ShadowCmdBufferRecord{cb1, VK_NULL_HANDLE, true, false, 0});
    mapper.incrementMirroredCmdCount(cb0);
    mapper.incrementMirroredCmdCount(cb0);

    CFR_CHECK(mapper.getShadowBuffer(b0) == b1);
    CFR_CHECK(mapper.getShadowImage(i0) == i1);
    CFR_CHECK(mapper.getShadowImageView(iv0) == iv1);
    CFR_CHECK(mapper.getShadowPipeline(p0) == p1);
    CFR_CHECK(mapper.getShadowRenderPass(rp0) == rp1);
    cfr::layer::ShadowCmdBufferRecord cbRec{};
    CFR_CHECK(mapper.getShadowCommandBuffer(cb0, cbRec) && cbRec.shadowCmdBuf == cb1 && cbRec.mirroredCmdCount == 2);

    // 2) Dirty-Range Tracking + Coalescing
    VkDeviceMemory m0 = reinterpret_cast<VkDeviceMemory>(0x5001);
    int dummyBuf[16]{};
    mapper.recordHostMap(m0, dummyBuf, 0, 4096);
    mapper.removeHostMap(m0); // Marks [0..4096) dirty
    mapper.markDirtyRange(m0, 4096, 4096); // Adjacent -> coalesces into [0..8192)
    auto dirty = mapper.drainDirtyRanges();
    CFR_CHECK(dirty.size() == 1);
    CFR_CHECK(dirty[0].primaryMem == m0 && dirty[0].offset == 0 && dirty[0].size == 8192);
    CFR_CHECK(mapper.pendingDirtyRangeCount() == 0);

    // 3) Mode parser & EMA LayerFramePacer across all modes
    CFR_CHECK(cfr::layer::parseLayerMode("AdaptiveAfr") == cfr::layer::LayerMultiGpuMode::ShadowAfr);
    CFR_CHECK(cfr::layer::parseLayerMode("ClassicAfr1to1") == cfr::layer::LayerMultiGpuMode::ClassicAfr1to1);
    CFR_CHECK(cfr::layer::parseLayerMode("CapacityMode") == cfr::layer::LayerMultiGpuMode::CapacityMode);
    CFR_CHECK(cfr::layer::parseLayerMode("HybridAfrCompute") == cfr::layer::LayerMultiGpuMode::HybridAfrCompute);
    CFR_CHECK(cfr::layer::parseLayerMode("SingleGpu") == cfr::layer::LayerMultiGpuMode::SingleGpu);
    CFR_CHECK(cfr::layer::parseLayerMode("Auto") == cfr::layer::LayerMultiGpuMode::Auto);

    cfr::layer::LayerFramePacer pacer;
    pacer.recordGpu0Ms(10.0);
    pacer.recordGpu1EffectiveMs(11.0); // Symmetric -> 1:1
    CFR_CHECK(pacer.activeAfrCadence(cfr::layer::LayerMultiGpuMode::ShadowAfr) == 1);
    CFR_CHECK(pacer.activeAfrCadence(cfr::layer::LayerMultiGpuMode::ClassicAfr1to1) == 1);
    CFR_CHECK(pacer.activeAfrCadence(cfr::layer::LayerMultiGpuMode::HybridAfrCompute) == 2); // Hybrid caps at 2:1
    CFR_CHECK(pacer.activeAfrCadence(cfr::layer::LayerMultiGpuMode::CapacityMode) == 0);
    CFR_CHECK(pacer.activeAfrCadence(cfr::layer::LayerMultiGpuMode::SingleGpu) == 0);

    // Asymmetric GPU 1 (e.g. PCIe x4 slower) -> Adaptive AFR shifts to 2:1 and then 3:1 automatically
    for (int k = 0; k < 20; ++k) pacer.recordGpu1EffectiveMs(15.0);
    CFR_CHECK(pacer.activeAfrCadence(cfr::layer::LayerMultiGpuMode::ShadowAfr) == 2);
    for (int k = 0; k < 20; ++k) pacer.recordGpu1EffectiveMs(22.0);
    CFR_CHECK(pacer.activeAfrCadence(cfr::layer::LayerMultiGpuMode::ShadowAfr) == 3);

    // 4) CapabilityGate: incompatible extension transitions gracefully to DualPostVramAssist (never crashes/disables GPU 1)
    auto gOk = cfr::layer::evaluateCapabilityGate(true, false, {"VK_KHR_swapchain"});
    CFR_CHECK(gOk.mode == cfr::layer::LayerMultiGpuMode::ShadowAfr && gOk.afrCapable);
    auto gBda = cfr::layer::evaluateCapabilityGate(true, false, {"VK_KHR_swapchain", "VK_KHR_buffer_device_address"});
    CFR_CHECK(gBda.mode == cfr::layer::LayerMultiGpuMode::DualPostVramAssist && !gBda.afrCapable && gBda.hasIncompatibleAfrExtensions);

    std::cout << "  PASS\n";
}

void testHardwareShadowExecutionSpilloverAndBudget() {
    std::cout << "[Test 5] Real HW Shadow GPU 1: CommandBuffer Watchdog, Pool Spillover & VK_EXT_memory_budget...\n";
    cfr::HardwareManager hw;
    hw.refresh();
    cfr::VulkanContext vkCtx;
    if (vkCtx.initialize(hw.getGpus()) && vkCtx.hasPrimary() && vkCtx.hasSecondary()) {
        cfr::layer::ShadowGpuContext shadow;
        bool ok = shadow.initialize(
            vkCtx.instance(),
            vkCtx.primaryDevice()->physicalDevice,
            vkCtx.getInstanceProcAddr(),
            vkCtx.getDeviceProcAddr());
        CFR_CHECK(ok && shadow.isValid());

        // Check expanded VK_EXT_memory_budget across modes: Capacity ~75% > AFR 50% > SingleGpu 0
        uint64_t capExpand = shadow.computeExpandedBudgetBytes(cfr::layer::LayerMultiGpuMode::CapacityMode);
        uint64_t afrExpand = shadow.computeExpandedBudgetBytes(cfr::layer::LayerMultiGpuMode::ShadowAfr);
        uint64_t singleExpand = shadow.computeExpandedBudgetBytes(cfr::layer::LayerMultiGpuMode::SingleGpu);
        CFR_CHECK(capExpand > afrExpand && afrExpand > 0 && singleExpand == 0);

        // Pool Spillover trigger check (high pressure in Capacity mode)
        uint64_t fakePrimaryTotal = 2048ULL * 1024ULL * 1024ULL;
        uint64_t fakePrimaryUsed = 1500ULL * 1024ULL * 1024ULL;
        CFR_CHECK(shadow.shouldSpillToShadowVram(fakePrimaryUsed, fakePrimaryTotal, 6ULL * 1024ULL * 1024ULL, cfr::layer::LayerMultiGpuMode::CapacityMode));
        CFR_CHECK(!shadow.shouldSpillToShadowVram(fakePrimaryUsed, fakePrimaryTotal, 6ULL * 1024ULL * 1024ULL, cfr::layer::LayerMultiGpuMode::SingleGpu));

        // Cross-vendor memoryTypeIndex mapping: GPU 0 (NVIDIA) -> GPU 1 (Intel/AMD) must always map by flags!
        VkPhysicalDeviceMemoryProperties fakeNvidiaProps{};
        fakeNvidiaProps.memoryTypeCount = 3;
        fakeNvidiaProps.memoryTypes[0].propertyFlags = 0;
        fakeNvidiaProps.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        fakeNvidiaProps.memoryTypes[2].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

        uint32_t mappedDevLocal = shadow.mapPrimaryMemoryTypeIndex(fakeNvidiaProps, 1);
        uint32_t mappedHostVis = shadow.mapPrimaryMemoryTypeIndex(fakeNvidiaProps, 2);
        uint32_t mappedOutOfRange = shadow.mapPrimaryMemoryTypeIndex(fakeNvidiaProps, 99);
        CFR_CHECK(mappedDevLocal < shadow.memoryProperties().memoryTypeCount);
        CFR_CHECK((shadow.memoryProperties().memoryTypes[mappedDevLocal].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0);
        CFR_CHECK(mappedHostVis < shadow.memoryProperties().memoryTypeCount);
        CFR_CHECK((shadow.memoryProperties().memoryTypes[mappedHostVis].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0);
        CFR_CHECK(mappedOutOfRange < shadow.memoryProperties().memoryTypeCount);

        // Real physical DEVICE_LOCAL offload + Dirty-Range Ping-Pong update on GPU 1
        std::vector<uint8_t> payload(6ULL * 1024ULL * 1024ULL, 0x5Au);
        VkBuffer sBuf = VK_NULL_HANDLE;
        VkDeviceMemory sMem = VK_NULL_HANDLE;
        CFR_CHECK(shadow.allocateAndOffloadToShadowVram(payload.size(), payload.data(), sBuf, sMem));
        CFR_CHECK(shadow.allocatedOffloadBytes() == payload.size());
        CFR_CHECK(shadow.pingPongTransfers() >= 2);

        std::vector<uint8_t> patch(1024ULL * 1024ULL, 0xA5u);
        CFR_CHECK(shadow.uploadDirtyRangeToShadow(patch.data(), patch.size(), sBuf, 512ULL * 1024ULL));

        // Real Shadow CommandBuffer submission with Anti-TDR Watchdog on GPU 1
        VkCommandPool sPool = VK_NULL_HANDLE;
        VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, shadow.mainQueueFamily()};
        CFR_CHECK(shadow.fn().createCommandPool(shadow.device(), &cpci, nullptr, &sPool) == VK_SUCCESS);

        VkCommandBuffer sCmd = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, sPool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        CFR_CHECK(shadow.fn().allocateCommandBuffers(shadow.device(), &cbai, &sCmd) == VK_SUCCESS);

        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        CFR_CHECK(shadow.fn().beginCommandBuffer(sCmd, &bi) == VK_SUCCESS);
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT};
        shadow.fn().cmdPipelineBarrier(sCmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        CFR_CHECK(shadow.fn().endCommandBuffer(sCmd) == VK_SUCCESS);

        CFR_CHECK(shadow.submitShadowCommandBuffersWithWatchdog({sCmd}));
        CFR_CHECK(shadow.shadowFramesExecuted() >= 1);
        CFR_CHECK(shadow.tdrRecoveries() == 0);

        shadow.fn().freeCommandBuffers(shadow.device(), sPool, 1, &sCmd);
        shadow.fn().destroyCommandPool(shadow.device(), sPool, nullptr);

        std::cout << "  [Shadow GPU 1] Device='" << shadow.deviceName()
                  << "' | CapExpand=" << (capExpand / (1024 * 1024)) << " MB"
                  << " | Offloaded=" << (shadow.allocatedOffloadBytes() / (1024 * 1024)) << " MB"
                  << " | ShadowFrames=" << shadow.shadowFramesExecuted()
                  << " | PingPong=" << shadow.pingPongTransfers()
                  << " | TDRRecoveries=" << shadow.tdrRecoveries() << "\n";

        shadow.freeShadowOffload(sBuf, sMem, payload.size());
        CFR_CHECK(shadow.allocatedOffloadBytes() == 0);
        shadow.shutdown();
    } else {
        std::cout << "  [Shadow GPU 1] Single-GPU host вЂ” hardware shadow execution skipped cleanly\n";
    }
    std::cout << "  PASS\n";
}


void testMemoryPriorityPolicy() {
    std::cout << "[Test 6] VK_EXT_memory_priority policy: class by usage/size, priorities, buckets, pNext lookup, IPC telemetry...\n";
    using namespace cfr::layer;
    CFR_CHECK(classifyImage(VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 1 << 20) == AllocClass::DepthStencil);
    CFR_CHECK(classifyImage(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 64u << 20) == AllocClass::RenderTarget);
    CFR_CHECK(classifyImage(VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 1u << 20) == AllocClass::Texture);
    CFR_CHECK(classifyImage(VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 32u << 20) == AllocClass::LargeTexture);
    CFR_CHECK(classifyImage(VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 1u << 20) == AllocClass::Unknown);

    // Render targets must outrank everything; big textures must be the first to be demoted.
    float depth = selectMemoryPriority(AllocClass::DepthStencil, 0);
    float rt = selectMemoryPriority(AllocClass::RenderTarget, 0);
    float buf = selectMemoryPriority(AllocClass::Buffer, 1u << 20);
    float tex = selectMemoryPriority(AllocClass::Texture, 0);
    float big = selectMemoryPriority(AllocClass::LargeTexture, 0);
    CFR_CHECK(depth >= rt && rt > buf && buf > tex && tex > big);
    CFR_CHECK(big >= 0.0f && depth <= 1.0f);
    CFR_CHECK(bucketOf(depth) == PriorityBucket::High && bucketOf(tex) == PriorityBucket::Normal && bucketOf(big) == PriorityBucket::Low);

    PriorityStats st;
    st.record(depth, 100);
    st.record(big, 50);
    st.record(big, 25);
    CFR_CHECK(st.count[0].load() == 1 && st.count[2].load() == 2 && st.bytes[2].load() == 75);

    VkMemoryPriorityAllocateInfoEXT pr{VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT, nullptr, 0.3f};
    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, &pr, VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ded, 4096, 0};
    CFR_CHECK(findPriorityInfo(&ai) == &pr);
    CFR_CHECK(findDedicatedInfo(&ai) == &ded);
    ai.pNext = nullptr;
    CFR_CHECK(findPriorityInfo(&ai) == nullptr && findDedicatedInfo(&ai) == nullptr);

    // IPC: the layer's memPriority block reaches GameFpsMetrics.
    cfr::HardwareManager hw;
    cfr::GpuMonitor mon(hw);
    cfr::BasicVramManager vram;
    cfr::GameFpsMonitor gfMon;
    cfr::NamedPipeServer ipc(hw, mon, vram, R"(\\.\pipe\CrossFireLayerTestPipe2)",
                             nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &gfMon);
    auto r = nlohmann::json::parse(ipc.handleRequestJson(
        R"({"cmd":"layer_heartbeat","pid":77,"exeName":"game.exe","width":1920,"height":1080,"instantFps":60.0,"avgFps":60.0,"low1PercentFps":50.0,"low01PercentFps":40.0,"frameTimeMs":16.6,"framesCaptured":10,"fsrActive":false,"vramTrackedBytes":1000,"activeGpuCount":1,"layerStrategy":"Single GPU","memPriority":{"active":true,"highCount":3,"normalCount":5,"lowCount":2,"highBytes":300,"normalBytes":500,"lowBytes":200,"gameProvided":1,"injected":9}})"));
    CFR_CHECK(r.value("ok", false));
    auto m = gfMon.getMetrics();
    CFR_CHECK(m.layerMemPriority.active && m.layerMemPriority.lowCount == 2 && m.layerMemPriority.injected == 9 &&
              m.layerMemPriority.highBytes == 300 && m.layerMemPriority.gameProvided == 1);
    std::cout << "  PASS\n";
}


void testTextureTrimPolicyAndRemap() {
    std::cout << "[Test 7] Texture quality policy: eligibility, thresholds, region/range remapping...\n";
    using namespace cfr::layer;
    TrimImageDesc big;
    big.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    big.extent = {2048, 2048, 1};
    big.mipLevels = 12;

    CFR_CHECK(decideTrimLevels(big, TextureQuality::Off, 99, 85, true) == 0);
    CFR_CHECK(decideTrimLevels(big, TextureQuality::Soft, 84, 85, true) == 0);     // below the pressure threshold
    CFR_CHECK(decideTrimLevels(big, TextureQuality::Soft, 85, 85, true) == 1);
    CFR_CHECK(decideTrimLevels(big, TextureQuality::Strong, 90, 85, true) == 2);
    CFR_CHECK(decideTrimLevels(big, TextureQuality::Strong, 90, 85, false) == 0);   // game uses commands we cannot remap

    TrimImageDesc small = big; small.extent = {512, 512, 1};                        // ~1.4 MB, not worth it
    CFR_CHECK(decideTrimLevels(small, TextureQuality::Strong, 99, 85, true) == 0);
    TrimImageDesc rt = big; rt.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;        // render target
    CFR_CHECK(decideTrimLevels(rt, TextureQuality::Strong, 99, 85, true) == 0);
    TrimImageDesc stor = big; stor.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    CFR_CHECK(decideTrimLevels(stor, TextureQuality::Strong, 99, 85, true) == 0);
    TrimImageDesc src = big; src.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;         // mip generation / readback
    CFR_CHECK(decideTrimLevels(src, TextureQuality::Strong, 99, 85, true) == 0);
    CFR_CHECK(decideTrimLevels(src, TextureQuality::Strong, 99, 85, true, true) == 2); // lab flag only
    TrimImageDesc cube = big; cube.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    CFR_CHECK(decideTrimLevels(cube, TextureQuality::Strong, 99, 85, true) == 0);
    TrimImageDesc sparse = big; sparse.flags = VK_IMAGE_CREATE_SPARSE_BINDING_BIT;
    CFR_CHECK(decideTrimLevels(sparse, TextureQuality::Strong, 99, 85, true) == 0);
    TrimImageDesc ms = big; ms.samples = VK_SAMPLE_COUNT_4_BIT;
    CFR_CHECK(decideTrimLevels(ms, TextureQuality::Strong, 99, 85, true) == 0);
    TrimImageDesc linear = big; linear.tiling = VK_IMAGE_TILING_LINEAR;
    CFR_CHECK(decideTrimLevels(linear, TextureQuality::Strong, 99, 85, true) == 0);
    TrimImageDesc fewMips = big; fewMips.mipLevels = 4;                              // would leave < 3 levels at k=2
    CFR_CHECK(decideTrimLevels(fewMips, TextureQuality::Strong, 99, 85, true) == 1);
    TrimImageDesc tooFlat = big; tooFlat.extent = {4096, 64, 1};                     // thin: would drop below 64 px
    CFR_CHECK(decideTrimLevels(tooFlat, TextureQuality::Soft, 99, 85, true) == 0);

    auto e = trimExtent({2048, 1024, 1}, 2);
    CFR_CHECK(e.width == 512 && e.height == 256 && e.depth == 1);

    VkBufferImageCopy r{};
    r.imageSubresource.mipLevel = 0;
    CFR_CHECK(!remapBufferImageRegion(r, 1));        // dropped level -> region skipped
    r.imageSubresource.mipLevel = 3;
    CFR_CHECK(remapBufferImageRegion(r, 2) && r.imageSubresource.mipLevel == 1);

    uint32_t base = 0, cnt = 12;                     // whole chain
    CFR_CHECK(remapMipRange(base, cnt, 2) && base == 0 && cnt == 10);
    base = 1; cnt = 3;                               // original levels 1..3, k=2 -> new levels 0..1
    CFR_CHECK(remapMipRange(base, cnt, 2) && base == 0 && cnt == 2);
    base = 5; cnt = 2;                               // original 5..6 -> new 3..4
    CFR_CHECK(remapMipRange(base, cnt, 2) && base == 3 && cnt == 2);
    base = 0; cnt = 2;                               // only dropped levels
    CFR_CHECK(!remapMipRange(base, cnt, 2));
    base = 4; cnt = VK_REMAINING_MIP_LEVELS;
    CFR_CHECK(remapMipRange(base, cnt, 2) && base == 2 && cnt == VK_REMAINING_MIP_LEVELS);
    base = 1; cnt = 1;
    clampToFirstLevel(base, cnt);
    CFR_CHECK(base == 0 && cnt == 1);

    // IPC: Core stores the quality setting and hands it to the layer in every heartbeat reply; layer stats come back.
    cfr::HardwareManager hw;
    cfr::GpuMonitor mon(hw);
    cfr::BasicVramManager vram;
    cfr::GameFpsMonitor gfMon;
    cfr::NamedPipeServer ipc(hw, mon, vram, R"(\\.\pipe\CrossFireLayerTestPipe3)",
                             nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &gfMon);
    auto rq = nlohmann::json::parse(ipc.handleRequestJson(R"({"cmd":"layer_set_texture_quality","quality":2,"thresholdPct":80})"));
    CFR_CHECK(rq.value("ok", false) && rq.value("textureQuality", -1) == 2 && rq.value("trimThresholdPct", 0u) == 80u);
    auto rh = nlohmann::json::parse(ipc.handleRequestJson(
        R"({"cmd":"layer_heartbeat","pid":77,"exeName":"game.exe","width":1920,"height":1080,"instantFps":60.0,"avgFps":60.0,"low1PercentFps":50.0,"low01PercentFps":40.0,"frameTimeMs":16.6,"framesCaptured":10,"fsrActive":false,"vramTrackedBytes":1000,"activeGpuCount":1,"layerStrategy":"Single GPU","textureTrim":{"quality":2,"thresholdPct":80,"images":7,"savedBytes":123456,"deviceLocalBytes":999}})"));
    CFR_CHECK(rh.value("textureQuality", -1) == 2 && rh.value("trimThresholdPct", 0u) == 80u);
    auto tm = gfMon.getMetrics().layerTextureTrim;
    CFR_CHECK(tm.images == 7 && tm.savedBytes == 123456 && tm.quality == 2);
    auto rq2 = nlohmann::json::parse(ipc.handleRequestJson(R"({"cmd":"layer_set_texture_quality","quality":9})"));
    CFR_CHECK(rq2.value("textureQuality", -1) == 2);   // out-of-range values are clamped
    std::cout << "  PASS\n";
}

} // namespace

int main() {
    std::cout << "=== CrossFire Reborn Vulkan Implicit Layer Tests (Step 2 Full Multi-GPU) ===\n";
    testManifestJson();
    testLoadDllAndNegotiateAbi();
    testLayerIpcAndLiveStrategyPush();
    testHandleMapperDirtyRangesAndAllStrategies();
    testHardwareShadowExecutionSpilloverAndBudget();
    testMemoryPriorityPolicy();
    testTextureTrimPolicyAndRemap();
    std::cout << "=== ALL VULKAN LAYER TESTS PASSED ===\n";
    return 0;
}
