#include "cfr/ipc/NamedPipeServer.h"
#include "cfr/common/Logger.h"

#include <windows.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstring>

using json = nlohmann::json;

namespace cfr {

namespace {

uint64_t nowMs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

template <typename T>
json optToJson(const std::optional<T>& opt) {
    if (opt.has_value()) return json(*opt);
    return nullptr;
}

json serializeGpuInfo(const GpuInfo& g) {
    json heaps = json::array();
    for (const auto& h : g.vulkan.memoryHeaps) {
        heaps.push_back({
            {"heapIndex", h.heapIndex},
            {"sizeBytes", h.sizeBytes},
            {"deviceLocal", h.deviceLocal},
            {"multiInstance", h.multiInstance}
        });
    }

    return {
        {"id", g.id},
        {"dxgiAdapterIndex", g.dxgiAdapterIndex},
        {"dxgiNodeIndex", g.dxgiNodeIndex},
        {"linkedNodeCount", g.linkedNodeCount},
        {"luid", g.luid.toHexString()},
        {"name", g.name},
        {"vendor", g.vendorName},
        {"vendorId", g.vendorId},
        {"deviceId", g.deviceId},
        {"subSysId", g.subSysId},
        {"revision", g.revision},
        {"architecture", g.architecture},
        {"memoryType", g.memoryType},
        {"driverVersion", g.driverVersion},
        {"dedicatedVramBytes", g.dedicatedVramBytes},
        {"sharedSystemMemoryBytes", g.sharedSystemMemoryBytes},
        {"isIntegrated", g.isIntegrated},
        {"hasAttachedDisplay", g.hasAttachedDisplay},
        {"attachedDisplayCount", g.attachedDisplayCount},
        {"role", toString(g.role)},
        {"state", toString(g.state)},
        {"supportsDirectX12", g.supportsDirectX12},
        {"notes", g.notes},
        {"pcie", {
            {"bus", optToJson(g.pcie.bus)},
            {"device", optToJson(g.pcie.device)},
            {"function", optToJson(g.pcie.function)},
            {"currentLinkWidth", optToJson(g.pcie.currentLinkWidth)},
            {"currentLinkSpeedGen", optToJson(g.pcie.currentLinkSpeedGen)},
            {"maxLinkWidth", optToJson(g.pcie.maxLinkWidth)},
            {"maxLinkSpeedGen", optToJson(g.pcie.maxLinkSpeedGen)},
            {"pnpDeviceId", g.pcie.pnpDeviceId}
        }},
        {"vulkan", {
            {"supported", g.vulkan.supported},
            {"apiVersion", g.vulkan.apiVersion},
            {"deviceType", g.vulkan.deviceType},
            {"hasGraphicsQueue", g.vulkan.hasGraphicsQueue},
            {"hasComputeQueue", g.vulkan.hasComputeQueue},
            {"hasDedicatedTransferQueue", g.vulkan.hasDedicatedTransferQueue},
            {"graphicsQueueCount", g.vulkan.graphicsQueueCount},
            {"computeQueueCount", g.vulkan.computeQueueCount},
            {"transferQueueCount", g.vulkan.transferQueueCount},
            {"supportsHostVisibleDeviceLocal", g.vulkan.supportsHostVisibleDeviceLocal},
            {"supportsHostCoherent", g.vulkan.supportsHostCoherent},
            {"supportsExternalMemoryWin32", g.vulkan.supportsExternalMemoryWin32},
            {"supportsDeviceGroup", g.vulkan.supportsDeviceGroup},
            {"memoryHeaps", heaps},
            {"keyExtensions", g.vulkan.keyExtensions}
        }}
    };
}

json serializeMultiGpuCaps(const MultiGpuCapabilities& c) {
    return {
        {"vulkanRuntimeAvailable", c.vulkanRuntimeAvailable},
        {"vulkanPhysicalDeviceCount", c.vulkanPhysicalDeviceCount},
        {"vulkanDeviceGroupCount", c.vulkanDeviceGroupCount},
        {"hasMultiDeviceGroup", c.hasMultiDeviceGroup},
        {"subsetAllocationSupported", c.subsetAllocationSupported},
        {"p2pLikelyAvailable", c.p2pLikelyAvailable},
        {"p2pStatusReason", c.p2pStatusReason},
        {"dxgiMultiAdapterDetected", c.dxgiMultiAdapterDetected},
        {"d3d12Available", c.d3d12Available}
    };
}

json serializeTelemetry(const SystemTelemetrySnapshot& snap) {
    json gpus = json::array();
    for (const auto& s : snap.gpus) {
        gpus.push_back({
            {"gpuId", s.gpuId},
            {"luid", s.luid.toHexString()},
            {"state", toString(s.state)},
            {"gpuUsagePercent", optToJson(s.gpuUsagePercent)},
            {"memoryControllerUsagePercent", optToJson(s.memoryControllerUsagePercent)},
            {"vramUsageBytes", s.vramUsageBytes},
            {"vramBudgetBytes", s.vramBudgetBytes},
            {"vramDedicatedTotalBytes", s.vramDedicatedTotalBytes},
            {"sharedMemoryUsageBytes", s.sharedMemoryUsageBytes},
            {"sharedMemoryBudgetBytes", s.sharedMemoryBudgetBytes},
            {"temperatureCelsius", optToJson(s.temperatureCelsius)},
            {"coreClockMHz", optToJson(s.coreClockMHz)},
            {"memoryClockMHz", optToJson(s.memoryClockMHz)},
            {"fanSpeedPercent", optToJson(s.fanSpeedPercent)},
            {"powerDrawWatts", optToJson(s.powerDrawWatts)},
            {"sensorProvider", s.sensorProvider}
        });
    }

    return {
        {"timestampMs", snap.timestampMs},
        {"cpuUsagePercent", optToJson(snap.cpuUsagePercent)},
        {"systemRamUsedBytes", snap.systemRamUsedBytes},
        {"systemRamTotalBytes", snap.systemRamTotalBytes},
        {"gpus", gpus}
    };
}

json serializeVramSummary(const VramManagerSummary& v) {
    json pools = json::array();
    for (const auto& p : v.pools) {
        pools.push_back({
            {"gpuId", p.gpuId},
            {"gpuName", p.gpuName},
            {"role", toString(p.role)},
            {"isIntegrated", p.isIntegrated},
            {"dedicatedTotalBytes", p.dedicatedTotalBytes},
            {"osAvailableBudgetBytes", p.osAvailableBudgetBytes},
            {"osCurrentUsageBytes", p.osCurrentUsageBytes},
            {"trackedActiveBytes", p.trackedActiveBytes},
            {"trackedColdCacheBytes", p.trackedColdCacheBytes},
            {"reservedHeadroomBytes", p.reservedHeadroomBytes},
            {"vramPressure", p.vramPressure}
        });
    }
    return {
        {"pools", pools},
        {"coldCacheTargetMaxBytes", v.coldCacheTargetMaxBytes},
        {"coldCacheCurrentBytes", v.coldCacheCurrentBytes},
        {"coldCacheAdaptiveBudgetBytes", v.coldCacheAdaptiveBudgetBytes},
        {"totalRegisteredResources", v.totalRegisteredResources},
        {"uniqueResources", v.uniqueResources},
        {"duplicatedResources", v.duplicatedResources},
        {"localResidentResources", v.localResidentResources},
        {"evictedResources", v.evictedResources},
        {"totalMigrations", v.totalMigrations},
        {"totalEvictions", v.totalEvictions},
        {"currentFrame", v.currentFrame},
        {"placementPolicy", v.placementPolicy}
    };
}

json serializeP2PResult(const P2PProbeResult& p) {
    return {
        {"vulkanAvailable", p.vulkanAvailable},
        {"p2pSupported", p.p2pSupported},
        {"deviceGroupCount", p.deviceGroupCount},
        {"maxPeerDevicesInGroup", p.maxPeerDevicesInGroup},
        {"peerCopySrcSupported", p.peerCopySrcSupported},
        {"peerCopyDstSupported", p.peerCopyDstSupported},
        {"statusLabel", p.statusLabel},
        {"reason", p.reason},
        {"gpuPairDescription", p.gpuPairDescription}
    };
}

json serializeTransferStatus(const TransferEngineStatus& st) {
    return {
        {"initialized", st.initialized},
        {"hasPrimaryDevice", st.hasPrimaryDevice},
        {"hasSecondaryDevice", st.hasSecondaryDevice},
        {"activeRoute", toString(st.activeRoute)},
        {"routeDisplay", st.routeDisplay},
        {"primaryQueueType", st.primaryQueueType},
        {"secondaryQueueType", st.secondaryQueueType},
        {"p2p", serializeP2PResult(st.p2p)},
        {"activeTransfers", st.activeTransfers},
        {"queuedTransfers", st.queuedTransfers},
        {"completedTransfers", st.completedTransfers},
        {"failedTransfers", st.failedTransfers},
        {"totalBytesTransferred", st.totalBytesTransferred},
        {"transferBandwidthGBps", st.lastBandwidthGBps},
        {"syncLatencyMs", st.lastSyncLatencyMs},
        {"hasMeasuredMetrics", st.hasMeasuredMetrics},
        {"stagingBuffersAllocated", st.stagingBuffersAllocated},
        {"stagingBytesAllocated", st.stagingBytesAllocated}
    };
}

json serializeBenchmarkReport(const TransferBenchmarkReport& r) {
    json rows = json::array();
    for (const auto& row : r.rows) {
        rows.push_back({
            {"sizeMb", row.sizeMb},
            {"readbackGBps", row.readbackGBps},
            {"uploadGBps", row.uploadGBps},
            {"roundtripGBps", row.roundtripGBps},
            {"avgLatencyMs", row.avgLatencyMs},
            {"p95LatencyMs", row.p95LatencyMs},
            {"routeLabel", row.routeLabel},
            {"verified", row.verified}
        });
    }
    return {
        {"running", r.running},
        {"completed", r.completed},
        {"progressPercent", r.progressPercent},
        {"hasDualGpu", r.hasDualGpu},
        {"primaryGpuName", r.primaryGpuName},
        {"secondaryGpuName", r.secondaryGpuName},
        {"routeUsed", r.routeUsed},
        {"peakBandwidthGBps", r.peakBandwidthGBps},
        {"avgLatencyMs", r.avgLatencyMs},
        {"p95LatencyMs", r.p95LatencyMs},
        {"userVerdict", r.userVerdict},
        {"errorMessage", r.errorMessage},
        {"rows", rows}
    };
}

json serializeStreamingMetrics(const StreamingMetrics& m) {
    return {
        {"activeStreams", m.activeStreams},
        {"completedStreamIns", m.completedStreamIns},
        {"completedMipDemotions", m.completedMipDemotions},
        {"frameProtectionBlocks", m.frameProtectionBlocks},
        {"hysteresisSuppressions", m.hysteresisSuppressions},
        {"activeMipFallbackResources", m.activeMipFallbackResources},
        {"dynamicHeadroomBytes", m.dynamicHeadroomBytes},
        {"dynamicHeadroomPercent", m.dynamicHeadroomPercent},
        {"headroomSpikeActive", m.headroomSpikeActive},
        {"highWatermarkPercent", m.highWatermarkPercent},
        {"lowWatermarkPercent", m.lowWatermarkPercent},
        {"hysteresisState", m.hysteresisState},
        {"transferBudgetBytesPerFrame", m.transferBudgetBytesPerFrame},
        {"lastTickFrame", m.lastTickFrame}
    };
}

json serializeDualAssistStatus(const DualAssistStatus& a) {
    return {
        {"requestedProfile", toString(a.requestedProfile)},
        {"effectiveMode", toString(a.effectiveMode)},
        {"effectiveModeDisplay", a.effectiveModeDisplay},
        {"schedulerReason", a.schedulerReason},
        {"secondaryAvailable", a.secondaryAvailable},
        {"secondaryOverloaded", a.secondaryOverloaded},
        {"secondaryThermalThrottled", a.secondaryThermalThrottled},
        {"vramAssistActive", a.vramAssistActive},
        {"computeAssistActive", a.computeAssistActive},
        {"vramOffloadedCount", a.vramOffloadedCount},
        {"vramSavedOnPrimaryBytes", a.vramSavedOnPrimaryBytes},
        {"computeTasksDispatched", a.computeTasksDispatched},
        {"computeTasksOffloadedToSecondary", a.computeTasksOffloadedToSecondary},
        {"computeTasksKeptOnPrimary", a.computeTasksKeptOnPrimary},
        {"computeTimeSavedMs", a.computeTimeSavedMs},
        {"currentBusBandwidthGBps", a.currentBusBandwidthGBps}
    };
}

json serializeFrameMetrics(const FrameMetrics& f) {
    return {
        {"running", f.running},
        {"dualGpuActive", f.dualGpuActive},
        {"fsrEnabled", f.fsrEnabled},
        {"previewOpen", f.previewOpen},
        {"splitCompare", f.splitCompare},
        {"activeRenderMode", f.activeRenderMode},
        {"fsrPresetName", f.fsrPresetName},
        {"internalWidth", f.internalWidth},
        {"internalHeight", f.internalHeight},
        {"outputWidth", f.outputWidth},
        {"outputHeight", f.outputHeight},
        {"instantFps", f.instantFps},
        {"avgFps", f.avgFps},
        {"low1PercentFps", f.low1PercentFps},
        {"low01PercentFps", f.low01PercentFps},
        {"frameTimeMs", f.frameTimeMs},
        {"gpu0RenderMs", f.gpu0RenderMs},
        {"gpu1RenderMs", f.gpu1RenderMs},
        {"transferAndComposeMs", f.transferAndComposeMs},
        {"fsrMs", f.fsrMs},
        {"framesRendered", f.framesRendered}
    };
}

json serializeRenderBenchmark(const RenderBenchmarkReport& r) {
    json rows = json::array();
    for (const auto& row : r.rows) {
        rows.push_back({
            {"modeName", row.modeName},
            {"internalRes", row.internalRes},
            {"outputRes", row.outputRes},
            {"avgFps", row.avgFps},
            {"low1PercentFps", row.low1PercentFps},
            {"low01PercentFps", row.low01PercentFps},
            {"avgFrameTimeMs", row.avgFrameTimeMs},
            {"transferCostMs", row.transferCostMs},
            {"fpsGainPercent", row.fpsGainPercent}
        });
    }
    return {
        {"running", r.running},
        {"completed", r.completed},
        {"progressPercent", r.progressPercent},
        {"hasDualGpu", r.hasDualGpu},
        {"outputRes", r.outputRes},
        {"summaryVerdict", r.summaryVerdict},
        {"errorMessage", r.errorMessage},
        {"rows", rows}
    };
}

json serializeDiagnosticsReport(const DiagnosticsReport& d) {
    return {
        {"running", d.running},
        {"completed", d.completed},
        {"allPassed", d.allPassed},
        {"progressPercent", d.progressPercent},
        {"currentStage", d.currentStage},
        {"stress", {
            {"passed", d.stress.passed},
            {"frameProtectionBlocks", d.stress.frameProtectionBlocks},
            {"hysteresisSuppressions", d.stress.hysteresisSuppressions},
            {"parallelTransfersSucceeded", d.stress.parallelTransfersSucceeded},
            {"computeTasksEvaluated", d.stress.computeTasksEvaluated},
            {"summary", d.stress.summary}
        }},
        {"leaks", {
            {"passed", d.leaks.passed},
            {"cyclesRun", d.leaks.cyclesRun},
            {"privateDeltaBytes", d.leaks.privateDeltaBytes},
            {"handleDelta", d.leaks.handleDelta},
            {"summary", d.leaks.summary}
        }},
        {"soak", {
            {"passed", d.soak.passed},
            {"durationSeconds", d.soak.durationSeconds},
            {"framesCompleted", d.soak.framesCompleted},
            {"degradationPercent", d.soak.degradationPercent},
            {"summary", d.soak.summary}
        }},
        {"comparison", serializeRenderBenchmark(d.comparison)},
        {"reportJsonPath", d.reportJsonPath},
        {"reportMarkdownPath", d.reportMarkdownPath},
        {"finalVerdict", d.finalVerdict},
        {"errorMessage", d.errorMessage}
    };
}

json serializeDualGpuMeasure(const DualGpuMeasureResult& r) {
    return {
        {"started", r.started}, {"running", r.running}, {"finished", r.finished}, {"ok", r.ok},
        {"progress", r.progress}, {"error", r.error},
        {"gpu0Name", r.gpu0Name}, {"gpu1Name", r.gpu1Name}, {"hasGpu1", r.hasGpu1},
        {"gpu0HostToDeviceGBs", r.gpu0HostToDeviceGBs}, {"gpu0DeviceToHostGBs", r.gpu0DeviceToHostGBs},
        {"gpu1HostToDeviceGBs", r.gpu1HostToDeviceGBs}, {"gpu1DeviceToHostGBs", r.gpu1DeviceToHostGBs},
        {"frameBytesMB", r.frameBytesMB}, {"frameTransferMs", r.frameTransferMs},
        {"gpu0FrameMs", r.gpu0FrameMs}, {"gpu1FrameMs", r.gpu1FrameMs},
        {"singleFps", r.singleFps}, {"afrFps", r.afrFps},
        {"scalingPct", r.scalingPct}, {"theoreticalMaxPct", r.theoreticalMaxPct},
        {"efficiencyPct", r.efficiencyPct}, {"goalPct", r.goalPct}, {"goalReached", r.goalReached},
        {"splitRan", r.splitRan}, {"splitError", r.splitError},
        {"splitTexGpu0MB", r.splitTexGpu0MB}, {"splitTexGpu1MB", r.splitTexGpu1MB}, {"splitTexSingleMB", r.splitTexSingleMB},
        {"splitFrameMs", r.splitFrameMs}, {"splitSingleMs", r.splitSingleMs}, {"splitTransferMs", r.splitTransferMs},
        {"splitMergeMs", r.splitMergeMs}, {"splitGainPct", r.splitGainPct}, {"splitDiffPixels", r.splitDiffPixels},
        {"verdict", r.verdict}, {"reportJsonPath", r.reportJsonPath}, {"reportMarkdownPath", r.reportMarkdownPath}
    };
}

json serializeSchedulerDecision(const SchedulerDecision& s) {
    return {
        {"requestedStrategy", toString(s.requestedStrategy)},
        {"activeStrategy", toString(s.activeStrategy)},
        {"activeStrategyDisplay", s.activeStrategyDisplay},
        {"afrRatioLabel", s.afrRatioLabel},
        {"temporalPolicy", toString(s.temporalPolicy)},
        {"computePressure", s.pressures.computePressure},
        {"vramPressure", s.pressures.vramPressure},
        {"transferPressure", s.pressures.transferPressure},
        {"secondaryAvailable", s.secondaryAvailable},
        {"gpu0EmaMs", s.gpu0EmaMs},
        {"gpu1EffectiveEmaMs", s.gpu1EffectiveEmaMs},
        {"pacedPresentIntervalMs", s.pacedPresentIntervalMs},
        {"switchCount", s.switchCount},
        {"trialPhase", s.trialPhase},
        {"trialSummary", s.trialSummary},
        {"trialBaselineFps", s.trialBaselineFps},
        {"trialCandidateFps", s.trialCandidateFps},
        {"trialGainPct", s.trialGainPct},
        {"trialLastAtMs", s.trialLastAtMs},
        {"trialCount", s.trialCount},
        {"trialRollbacks", s.trialRollbacks},
        {"reason", s.reason}
    };
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), needed);
    return w;
}

json serializeGameFpsMetrics(const GameFpsMetrics& g) {
    return {
        {"active", g.active},
        {"pid", g.pid},
        {"gameName", g.gameName},
        {"exeName", g.exeName},
        {"detectedApi", g.detectedApi},
        {"etwActive", g.etwActive},
        {"etwAccessDenied", g.etwAccessDenied},
        {"layerConnected", g.layerConnected},
        {"layerFsrActive", g.layerFsrActive},
        {"layerWidth", g.layerWidth},
        {"layerHeight", g.layerHeight},
        {"layerActiveGpuCount", g.layerActiveGpuCount},
        {"layerStrategy", g.layerStrategy},
        {"layerVramTrackedBytes", g.layerVramTrackedBytes},
        {"layerVramGpu0Bytes", g.layerVramGpu0Bytes},
        {"layerVramGpu1Bytes", g.layerVramGpu1Bytes},
        {"layerOffloadedCount", g.layerOffloadedCount},
        {"layerTextureTrim", {
            {"quality", g.layerTextureTrim.quality},
            {"thresholdPct", g.layerTextureTrim.thresholdPct},
            {"images", g.layerTextureTrim.images},
            {"savedBytes", g.layerTextureTrim.savedBytes},
            {"deviceLocalBytes", g.layerTextureTrim.deviceLocalBytes}
        }},
        {"layerMemPriority", {
            {"active", g.layerMemPriority.active},
            {"highCount", g.layerMemPriority.highCount},
            {"normalCount", g.layerMemPriority.normalCount},
            {"lowCount", g.layerMemPriority.lowCount},
            {"highBytes", g.layerMemPriority.highBytes},
            {"normalBytes", g.layerMemPriority.normalBytes},
            {"lowBytes", g.layerMemPriority.lowBytes},
            {"gameProvided", g.layerMemPriority.gameProvided},
            {"injected", g.layerMemPriority.injected}
        }},
        {"activeProvider", g.activeProvider},
        {"statusMessage", g.statusMessage},
        {"instantFps", g.instantFps},
        {"avgFps", g.avgFps},
        {"low1PercentFps", g.low1PercentFps},
        {"low01PercentFps", g.low01PercentFps},
        {"frameTimeMs", g.frameTimeMs},
        {"framesCaptured", g.framesCaptured}
    };
}

} // namespace

NamedPipeServer::NamedPipeServer(
    HardwareManager& hardwareManager,
    GpuMonitor& gpuMonitor,
    BasicVramManager& vramManager,
    std::string pipeName,
    TransferEngine* transferEngine,
    TransferBenchmark* transferBenchmark,
    StreamingEngine* streamingEngine,
    DualAssistEngine* dualAssistEngine,
    TestRenderer* testRenderer,
    DiagnosticsRunner* diagnosticsRunner,
    AdaptiveMultiGpuScheduler* scheduler,
    GameFpsMonitor* gameFpsMonitor)
    : hardwareManager_(hardwareManager),
      gpuMonitor_(gpuMonitor),
      vramManager_(vramManager),
      transferEngine_(transferEngine),
      transferBenchmark_(transferBenchmark),
      streamingEngine_(streamingEngine),
      dualAssistEngine_(dualAssistEngine),
      testRenderer_(testRenderer),
      diagnosticsRunner_(diagnosticsRunner),
      scheduler_(scheduler),
      gameFpsMonitor_(gameFpsMonitor),
      pipeName_(std::move(pipeName)) {}

NamedPipeServer::~NamedPipeServer() {
    stop();
}

bool NamedPipeServer::start() {
    if (running_.load()) return true;
    startTimeMs_ = nowMs();
    shutdownRequested_.store(false);
    running_.store(true);
    serverThread_ = std::thread(&NamedPipeServer::serverLoop, this);
    Logger::info("NamedPipeServer", "IPC server listening on {}", pipeName_);
    return true;
}

void NamedPipeServer::stop() {
    if (!running_.exchange(false)) return;
    shutdownRequested_.store(true);

    // Wake up blocking ConnectNamedPipe by opening & closing a dummy client connection
    std::wstring wPipe = utf8ToWide(pipeName_);
    HANDLE wake = CreateFileW(wPipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (wake != INVALID_HANDLE_VALUE) {
        CloseHandle(wake);
    }

    if (serverThread_.joinable()) {
        serverThread_.join();
    }
    Logger::info("NamedPipeServer", "IPC server stopped");
}

std::string NamedPipeServer::handleRequestJson(const std::string& requestJson) {
    try {
        auto req = json::parse(requestJson);
        std::string cmd = req.value("cmd", "");

        if (cmd == "ping") {
            return json{
                {"ok", true},
                {"version", "0.1.0-alpha"},
                {"uptimeMs", nowMs() - startTimeMs_}
            }.dump();
        }

        if (cmd == "get_status") {
            auto gpus = hardwareManager_.getGpus();
            return json{
                {"ok", true},
                {"version", "0.1.0-alpha"},
                {"phase", "Phase 1 - Foundation"},
                {"uptimeMs", nowMs() - startTimeMs_},
                {"monitorRunning", gpuMonitor_.isRunning()},
                {"pollingIntervalMs", gpuMonitor_.getPollingIntervalMs()},
                {"logLevel", Logger::instance().getLevel()},
                {"gpuCount", gpus.size()},
                {"hasSecondaryGpu", hardwareManager_.getSecondaryGpu().has_value()}
            }.dump();
        }

        if (cmd == "get_hardware") {
            auto gpus = hardwareManager_.getGpus();
            json arr = json::array();
            for (const auto& g : gpus) {
                arr.push_back(serializeGpuInfo(g));
            }
            return json{
                {"ok", true},
                {"gpus", arr},
                {"multiGpu", serializeMultiGpuCaps(hardwareManager_.getMultiGpuCapabilities())}
            }.dump();
        }

        if (cmd == "get_telemetry") {
            auto snap = gpuMonitor_.getLatestSnapshot();
            if (snap.timestampMs == 0) {
                snap = gpuMonitor_.sampleOnce();
            }
            vramManager_.updateFromTelemetry(snap);
            if (streamingEngine_) {
                vramManager_.advanceFrame(1);
                streamingEngine_->tick(vramManager_, transferEngine_, vramManager_.currentFrame());
            }
            json resp{
                {"ok", true},
                {"telemetry", serializeTelemetry(snap)},
                {"vram", serializeVramSummary(vramManager_.getSummary())}
            };
            if (transferEngine_) {
                resp["transfer"] = serializeTransferStatus(transferEngine_->getStatus());
            }
            if (streamingEngine_) {
                resp["streaming"] = serializeStreamingMetrics(streamingEngine_->getMetrics());
            }
            if (dualAssistEngine_) {
                auto aStatus = dualAssistEngine_->evaluateAndTick(snap, vramManager_, transferEngine_, streamingEngine_);
                resp["assist"] = serializeDualAssistStatus(aStatus);
            }
            if (testRenderer_) {
                resp["render"] = serializeFrameMetrics(testRenderer_->getMetrics());
            }
            if (gameFpsMonitor_) {
                resp["gameFps"] = serializeGameFpsMetrics(gameFpsMonitor_->getMetrics());
            }
            if (scheduler_) {
                auto vSum = vramManager_.getSummary();
                TransferEngineStatus trSt{};
                const TransferEngineStatus* trPtr = nullptr;
                if (transferEngine_) {
                    trSt = transferEngine_->getStatus();
                    trPtr = &trSt;
                }
                FrameMetrics rm{};
                const FrameMetrics* rmPtr = nullptr;
                if (testRenderer_) {
                    rm = testRenderer_->getMetrics();
                    rmPtr = &rm;
                }
                auto dec = scheduler_->evaluate(snap, vSum, trPtr, rmPtr);
                resp["scheduler"] = serializeSchedulerDecision(dec);
            }
            return resp.dump();
        }

        if (cmd == "get_vram_summary") {
            auto snap = gpuMonitor_.getLatestSnapshot();
            if (snap.timestampMs > 0) {
                vramManager_.updateFromTelemetry(snap);
            }
            auto resources = vramManager_.listResources();
            json resArr = json::array();
            for (const auto& r : resources) {
                resArr.push_back({
                    {"id", r.id},
                    {"name", r.name},
                    {"kind", toString(r.kind)},
                    {"format", r.format},
                    {"sizeBytes", r.sizeBytes},
                    {"mipLevels", r.mipLevels},
                    {"fallbackMipLevels", r.residentFallbackMipLevels},
                    {"fallbackResidentBytes", r.fallbackResidentBytes},
                    {"assignedGpu", r.assignedGpu},
                    {"sharedByBothGpus", r.sharedByBothGpus},
                    {"residency", toString(r.residency)},
                    {"priority", toString(r.priority)},
                    {"lastUsedFrame", r.lastUsedFrame},
                    {"usageCount", r.usageCount},
                    {"migrationCount", r.migrationCount}
                });
            }
            return json{
                {"ok", true},
                {"vram", serializeVramSummary(vramManager_.getSummary())},
                {"resources", resArr}
            }.dump();
        }

        if (cmd == "vram_set_cold_cache_max") {
            uint64_t maxMb = req.value("maxMb", uint64_t{1024});
            vramManager_.setColdCacheMaxBytes(maxMb * 1024ULL * 1024ULL);
            return json{
                {"ok", true},
                {"vram", serializeVramSummary(vramManager_.getSummary())}
            }.dump();
        }

        if (cmd == "vram_seed_workload") {
            bool highPressure = req.value("highPressure", false);
            size_t added = vramManager_.seedTestWorkload(highPressure);
            return json{
                {"ok", true},
                {"added", added},
                {"vram", serializeVramSummary(vramManager_.getSummary())}
            }.dump();
        }

        if (cmd == "vram_clear_catalog") {
            vramManager_.clearCatalog();
            return json{
                {"ok", true},
                {"vram", serializeVramSummary(vramManager_.getSummary())}
            }.dump();
        }

        if (cmd == "vram_rebalance") {
            auto stats = vramManager_.rebalance();
            return json{
                {"ok", true},
                {"migrations", stats.migrationsPerformed},
                {"evictions", stats.evictionsPerformed},
                {"vram", serializeVramSummary(vramManager_.getSummary())}
            }.dump();
        }

        if (cmd == "vram_evict_resource") {
            if (!req.contains("resourceId")) {
                return json{{"ok", false}, {"error", "Missing resourceId"}}.dump();
            }
            ResourceId id = req["resourceId"].get<ResourceId>();
            bool ok = false;
            double transferMs = 0.0;
            double transferGBps = 0.0;
            if (transferEngine_ && transferEngine_->isInitialized()) {
                auto tr = transferEngine_->migrateCatalogResourceAsync(
                    vramManager_, id, ResidencyState::EvictedToSystemRam).get();
                ok = tr.success;
                transferMs = tr.durationMs;
                transferGBps = tr.bandwidthGBps;
            } else {
                ok = vramManager_.forceEvict(id);
            }
            return json{
                {"ok", ok},
                {"durationMs", transferMs},
                {"bandwidthGBps", transferGBps},
                {"vram", serializeVramSummary(vramManager_.getSummary())}
            }.dump();
        }

        if (cmd == "vram_migrate_resource") {
            if (!req.contains("resourceId") || !req.contains("target")) {
                return json{{"ok", false}, {"error", "Missing resourceId or target"}}.dump();
            }
            ResourceId id = req["resourceId"].get<ResourceId>();
            std::string target = req["target"].get<std::string>();
            ResidencyState state = ResidencyState::ResidentPrimary;
            if (target == "secondary" || target == "ResidentSecondary") state = ResidencyState::ResidentSecondary;
            else if (target == "mirrored" || target == "MirroredBothGpus") state = ResidencyState::MirroredBothGpus;
            else if (target == "ram" || target == "EvictedToSystemRam") state = ResidencyState::EvictedToSystemRam;
            else state = ResidencyState::ResidentPrimary;

            bool ok = false;
            double transferMs = 0.0;
            double transferGBps = 0.0;
            if (transferEngine_ && transferEngine_->isInitialized()) {
                auto tr = transferEngine_->migrateCatalogResourceAsync(vramManager_, id, state).get();
                ok = tr.success;
                transferMs = tr.durationMs;
                transferGBps = tr.bandwidthGBps;
            } else {
                ok = vramManager_.forceMigrate(id, state);
            }
            return json{
                {"ok", ok},
                {"durationMs", transferMs},
                {"bandwidthGBps", transferGBps},
                {"vram", serializeVramSummary(vramManager_.getSummary())}
            }.dump();
        }

        if (cmd == "get_transfer_status") {
            if (!transferEngine_) {
                return json{{"ok", false}, {"error", "TransferEngine not attached"}}.dump();
            }
            return json{
                {"ok", true},
                {"transfer", serializeTransferStatus(transferEngine_->getStatus())}
            }.dump();
        }

        if (cmd == "start_transfer_benchmark") {
            if (!transferBenchmark_) {
                return json{{"ok", false}, {"error", "TransferBenchmark not attached"}}.dump();
            }
            std::vector<uint32_t> sizes = {4, 16, 64, 128};
            if (req.contains("sizesMb") && req["sizesMb"].is_array() && !req["sizesMb"].empty()) {
                sizes.clear();
                for (const auto& el : req["sizesMb"]) {
                    if (el.is_number_unsigned()) sizes.push_back(el.get<uint32_t>());
                }
            }
            int iters = req.value("iterations", 3);
            bool started = transferBenchmark_->startAsync(sizes, iters);
            return json{
                {"ok", started},
                {"alreadyRunning", !started && transferBenchmark_->isRunning()},
                {"report", serializeBenchmarkReport(transferBenchmark_->getLatestReport())}
            }.dump();
        }

        if (cmd == "get_transfer_benchmark") {
            if (!transferBenchmark_) {
                return json{{"ok", false}, {"error", "TransferBenchmark not attached"}}.dump();
            }
            return json{
                {"ok", true},
                {"report", serializeBenchmarkReport(transferBenchmark_->getLatestReport())}
            }.dump();
        }

        if (cmd == "get_streaming_metrics") {
            if (!streamingEngine_) {
                return json{{"ok", false}, {"error", "StreamingEngine not attached"}}.dump();
            }
            return json{
                {"ok", true},
                {"streaming", serializeStreamingMetrics(streamingEngine_->getMetrics())}
            }.dump();
        }

        if (cmd == "get_assist_status") {
            if (!dualAssistEngine_) {
                return json{{"ok", false}, {"error", "DualAssistEngine not attached"}}.dump();
            }
            return json{
                {"ok", true},
                {"assist", serializeDualAssistStatus(dualAssistEngine_->getStatus())}
            }.dump();
        }

        if (cmd == "set_assist_mode") {
            if (!dualAssistEngine_) {
                return json{{"ok", false}, {"error", "DualAssistEngine not attached"}}.dump();
            }
            std::string modeStr = req.value("mode", std::string("Auto"));
            dualAssistEngine_->setRequestedProfile(parseAssistProfileMode(modeStr));
            auto snap = gpuMonitor_.getLatestSnapshot();
            auto st = dualAssistEngine_->evaluateAndTick(snap, vramManager_, transferEngine_, streamingEngine_);
            return json{
                {"ok", true},
                {"assist", serializeDualAssistStatus(st)}
            }.dump();
        }

        if (cmd == "assist_dispatch_compute") {
            if (!dualAssistEngine_) {
                return json{{"ok", false}, {"error", "DualAssistEngine not attached"}}.dump();
            }
            ComputeTaskRequest treq;
            treq.name = req.value("name", std::string("BackgroundPostProcess_Pass"));
            treq.payloadBytes = req.value("payloadBytes", uint64_t{1024ULL * 1024ULL});
            treq.estimatedPrimaryComputeMs = req.value("estimatedPrimaryMs", 6.5);
            treq.estimatedSecondaryComputeMs = req.value("estimatedSecondaryMs", 2.0);
            auto tres = dualAssistEngine_->dispatchComputeTask(treq, transferEngine_);
            return json{
                {"ok", tres.success},
                {"executedOnSecondary", tres.executedOnSecondary},
                {"offloadBeneficial", tres.offloadBeneficial},
                {"durationMs", tres.durationMs},
                {"transferOverheadMs", tres.transferOverheadMs},
                {"timeSavedMs", tres.timeSavedMs},
                {"reason", tres.reason},
                {"assist", serializeDualAssistStatus(dualAssistEngine_->getStatus())}
            }.dump();
        }

        if (cmd == "render_set_config" || cmd == "render_start") {
            if (!testRenderer_) {
                return json{{"ok", false}, {"error", "TestRenderer not attached"}}.dump();
            }
            RenderConfig cfg = testRenderer_->getConfig();
            if (req.contains("mode") && req["mode"].is_string()) {
                cfg.mode = parseRenderMode(req["mode"].get<std::string>());
            }
            if (req.contains("fsrPreset") && req["fsrPreset"].is_string()) {
                cfg.fsrPreset = parseFsr1Preset(req["fsrPreset"].get<std::string>());
            }
            if (req.contains("sharpness") && req["sharpness"].is_number()) {
                cfg.rcasSharpness = req["sharpness"].get<float>();
            }
            if (req.contains("outputWidth") && req["outputWidth"].is_number_unsigned()) {
                cfg.outputWidth = req["outputWidth"].get<uint32_t>();
            }
            if (req.contains("outputHeight") && req["outputHeight"].is_number_unsigned()) {
                cfg.outputHeight = req["outputHeight"].get<uint32_t>();
            }
            testRenderer_->setConfig(cfg);
            bool ok = true;
            if (cmd == "render_start" && !testRenderer_->isLiveRenderRunning()) {
                ok = testRenderer_->startLiveRender();
            }
            return json{
                {"ok", ok},
                {"render", serializeFrameMetrics(testRenderer_->getMetrics())}
            }.dump();
        }

        if (cmd == "render_stop") {
            if (!testRenderer_) {
                return json{{"ok", false}, {"error", "TestRenderer not attached"}}.dump();
            }
            testRenderer_->closePreviewWindow();
            testRenderer_->stopLiveRender();
            return json{
                {"ok", true},
                {"render", serializeFrameMetrics(testRenderer_->getMetrics())}
            }.dump();
        }

        if (cmd == "render_preview_open") {
            if (!testRenderer_) {
                return json{{"ok", false}, {"error", "TestRenderer not attached"}}.dump();
            }
            if (req.contains("splitCompare") && req["splitCompare"].is_boolean()) {
                testRenderer_->setSplitCompare(req["splitCompare"].get<bool>());
            }
            bool opened = testRenderer_->openPreviewWindow(1280, 720);
            return json{
                {"ok", opened},
                {"render", serializeFrameMetrics(testRenderer_->getMetrics())}
            }.dump();
        }

        if (cmd == "render_preview_close") {
            if (!testRenderer_) {
                return json{{"ok", false}, {"error", "TestRenderer not attached"}}.dump();
            }
            testRenderer_->closePreviewWindow();
            return json{
                {"ok", true},
                {"render", serializeFrameMetrics(testRenderer_->getMetrics())}
            }.dump();
        }

        if (cmd == "render_split_compare") {
            if (!testRenderer_) {
                return json{{"ok", false}, {"error", "TestRenderer not attached"}}.dump();
            }
            bool enabled = req.value("enabled", true);
            testRenderer_->setSplitCompare(enabled);
            return json{
                {"ok", true},
                {"splitCompare", testRenderer_->isSplitCompare()},
                {"render", serializeFrameMetrics(testRenderer_->getMetrics())}
            }.dump();
        }

        if (cmd == "render_start_benchmark") {
            if (!testRenderer_) {
                return json{{"ok", false}, {"error", "TestRenderer not attached"}}.dump();
            }
            RenderConfig cfg = testRenderer_->getConfig();
            if (req.contains("fsrPreset") && req["fsrPreset"].is_string()) {
                cfg.fsrPreset = parseFsr1Preset(req["fsrPreset"].get<std::string>());
            }
            if (req.contains("sharpness") && req["sharpness"].is_number()) {
                cfg.rcasSharpness = req["sharpness"].get<float>();
            }
            if (req.contains("outputWidth") && req["outputWidth"].is_number_unsigned()) {
                cfg.outputWidth = req["outputWidth"].get<uint32_t>();
            }
            if (req.contains("outputHeight") && req["outputHeight"].is_number_unsigned()) {
                cfg.outputHeight = req["outputHeight"].get<uint32_t>();
            }
            testRenderer_->setConfig(cfg);
            uint32_t frames = req.value("framesPerMode", uint32_t{25});
            bool started = testRenderer_->startComparativeBenchmarkAsync(frames);
            return json{
                {"ok", started},
                {"report", serializeRenderBenchmark(testRenderer_->getLatestBenchmarkReport())}
            }.dump();
        }

        if (cmd == "render_get_benchmark") {
            if (!testRenderer_) {
                return json{{"ok", false}, {"error", "TestRenderer not attached"}}.dump();
            }
            return json{
                {"ok", true},
                {"report", serializeRenderBenchmark(testRenderer_->getLatestBenchmarkReport())}
            }.dump();
        }

        if (cmd == "diagnostics_start") {
            if (!diagnosticsRunner_) {
                return json{{"ok", false}, {"error", "DiagnosticsRunner not attached"}}.dump();
            }
            uint32_t cycles = req.value("leakCycles", uint32_t{15});
            uint32_t soakSec = req.value("soakSeconds", uint32_t{8});
            uint32_t frames = req.value("benchFrames", uint32_t{15});
            bool started = diagnosticsRunner_->startAsync(cycles, soakSec, frames);
            return json{
                {"ok", started},
                {"report", serializeDiagnosticsReport(diagnosticsRunner_->getLatestReport())}
            }.dump();
        }

        if (cmd == "diagnostics_get_report") {
            if (!diagnosticsRunner_) {
                return json{{"ok", false}, {"error", "DiagnosticsRunner not attached"}}.dump();
            }
            return json{
                {"ok", true},
                {"report", serializeDiagnosticsReport(diagnosticsRunner_->getLatestReport())}
            }.dump();
        }

        if (cmd == "scheduler_set_strategy") {
            if (!scheduler_) {
                return json{{"ok", false}, {"error", "AdaptiveMultiGpuScheduler not attached"}}.dump();
            }
            std::string stratStr = req.value("strategy", std::string("Auto"));
            auto strat = parseSchedulerStrategy(stratStr);
            scheduler_->setRequestedStrategy(strat);
            if (dualAssistEngine_) {
                dualAssistEngine_->setRequestedProfile(parseAssistProfileMode(stratStr));
            }
            auto snap = gpuMonitor_.getLatestSnapshot();
            auto vSum = vramManager_.getSummary();
            TransferEngineStatus trSt{};
            const TransferEngineStatus* trPtr = nullptr;
            if (transferEngine_) {
                trSt = transferEngine_->getStatus();
                trPtr = &trSt;
            }
            auto dec = scheduler_->evaluate(snap, vSum, trPtr, nullptr);
            return json{
                {"ok", true},
                {"scheduler", serializeSchedulerDecision(dec)}
            }.dump();
        }

        if (cmd == "scheduler_get_status") {
            if (!scheduler_) {
                return json{{"ok", false}, {"error", "AdaptiveMultiGpuScheduler not attached"}}.dump();
            }
            return json{
                {"ok", true},
                {"scheduler", serializeSchedulerDecision(scheduler_->getLastDecision())}
            }.dump();
        }

        if (cmd == "dual_measure_start") {
            if (!transferEngine_ || !transferEngine_->isInitialized()) {
                return json{{"ok", false}, {"error", "TransferEngine not initialized"}}.dump();
            }
            const bool started = dualMeasure_.startAsync(transferEngine_->vulkanContext(), req.value("frames", 90u));
            return json{{"ok", started}, {"result", serializeDualGpuMeasure(dualMeasure_.getResult())}}.dump();
        }

        if (cmd == "dual_measure_status") {
            return json{{"ok", true}, {"result", serializeDualGpuMeasure(dualMeasure_.getResult())}}.dump();
        }

        if (cmd == "render_start_strategy_benchmark") {
            if (!testRenderer_) {
                return json{{"ok", false}, {"error", "TestRenderer not attached"}}.dump();
            }
            uint32_t frames = req.value("framesPerMode", uint32_t{20});
            bool started = testRenderer_->startStrategyBenchmarkAsync(frames);
            return json{
                {"ok", started},
                {"report", serializeRenderBenchmark(testRenderer_->getLatestBenchmarkReport())}
            }.dump();
        }

        if (cmd == "get_logs") {
            uint64_t afterSeq = req.value("afterSeq", uint64_t{0});
            size_t maxCount = req.value("maxCount", size_t{200});
            auto logs = Logger::instance().getRecentLogs(afterSeq, maxCount);
            json arr = json::array();
            for (const auto& l : logs) {
                arr.push_back({
                    {"seq", l.sequence},
                    {"timestamp", l.timestamp},
                    {"level", l.level},
                    {"source", l.source},
                    {"message", l.message}
                });
            }
            return json{{"ok", true}, {"logs", arr}}.dump();
        }

        if (cmd == "rescan_hardware") {
            bool ok = hardwareManager_.refresh();
            vramManager_.syncHardwareTopology(hardwareManager_.getGpus());
            auto snap = gpuMonitor_.sampleOnce();
            vramManager_.updateFromTelemetry(snap);
            return json{{"ok", ok}, {"gpuCount", hardwareManager_.getGpus().size()}}.dump();
        }

        if (cmd == "set_gpu_roles") {
            if (!req.contains("primaryId")) {
                return json{{"ok", false}, {"error", "Missing primaryId"}}.dump();
            }
            GpuId primaryId = req["primaryId"].get<GpuId>();
            std::optional<GpuId> secondaryId;
            if (req.contains("secondaryId") && !req["secondaryId"].is_null()) {
                secondaryId = req["secondaryId"].get<GpuId>();
            }
            bool ok = hardwareManager_.setGpuRoles(primaryId, secondaryId);
            if (ok) {
                auto gpus = hardwareManager_.getGpus();
                vramManager_.syncHardwareTopology(gpus);
                if (scheduler_) {
                    scheduler_->updateTopologyInfo(gpus);
                }
            }
            return json{{"ok", ok}}.dump();
        }

        if (cmd == "game_set_active") {
            if (!gameFpsMonitor_) {
                return json{{"ok", false}, {"error", "GameFpsMonitor not attached"}}.dump();
            }
            uint32_t pid = req.value("pid", 0u);
            std::string gameName = req.value("gameName", std::string{});
            std::string exeName = req.value("exeName", std::string{});
            std::string apiHint = req.value("apiHint", std::string{});
            gameFpsMonitor_->setActiveGame(pid, gameName, exeName, apiHint);
            return json{
                {"ok", true},
                {"gameFps", serializeGameFpsMetrics(gameFpsMonitor_->getMetrics())}
            }.dump();
        }

        if (cmd == "layer_heartbeat") {
            if (!gameFpsMonitor_) {
                return json{{"ok", false}, {"error", "GameFpsMonitor not attached"}}.dump();
            }
            const std::string exeName = req.value("exeName", std::string{});
            const uint64_t vramTotal = req.value("vramTrackedBytes", 0ULL);
            const uint64_t vramGpu0 = req.value("vramGpu0Bytes", vramTotal);
            const uint64_t vramGpu1 = req.value("vramGpu1Bytes", 0ULL);
            const uint32_t offCount = req.value("offloadedCount", 0u);
            const uint32_t activeGpus = req.value("activeGpuCount", 1u);
            const std::string strat = req.value("layerStrategy", std::string("Single GPU"));

            gameFpsMonitor_->updateFromVulkanLayer(
                req.value("pid", 0u),
                exeName,
                req.value("width", 0u),
                req.value("height", 0u),
                req.value("instantFps", 0.0),
                req.value("avgFps", 0.0),
                req.value("low1PercentFps", 0.0),
                req.value("low01PercentFps", 0.0),
                req.value("frameTimeMs", 0.0),
                req.value("framesCaptured", 0ULL),
                req.value("fsrActive", false),
                vramTotal,
                vramGpu0,
                vramGpu1,
                offCount,
                activeGpus,
                strat);

            if (scheduler_) {
                scheduler_->observeGameFps(GetTickCount64(), req.value("avgFps", 0.0), req.value("low1PercentFps", 0.0));
            }
            if (req.contains("memPriority") && req["memPriority"].is_object()) {
                const auto& mp = req["memPriority"];
                LayerMemPriorityStats st;
                st.active = mp.value("active", false);
                st.highCount = mp.value("highCount", 0ULL);
                st.normalCount = mp.value("normalCount", 0ULL);
                st.lowCount = mp.value("lowCount", 0ULL);
                st.highBytes = mp.value("highBytes", 0ULL);
                st.normalBytes = mp.value("normalBytes", 0ULL);
                st.lowBytes = mp.value("lowBytes", 0ULL);
                st.gameProvided = mp.value("gameProvided", 0ULL);
                st.injected = mp.value("injected", 0ULL);
                gameFpsMonitor_->setLayerMemPriority(st);
            }
            if (req.contains("textureTrim") && req["textureTrim"].is_object()) {
                const auto& tt = req["textureTrim"];
                LayerTextureTrimStats ts;
                ts.quality = tt.value("quality", 0);
                ts.thresholdPct = tt.value("thresholdPct", 85u);
                ts.images = tt.value("images", 0ULL);
                ts.savedBytes = tt.value("savedBytes", 0ULL);
                ts.deviceLocalBytes = tt.value("deviceLocalBytes", 0ULL);
                gameFpsMonitor_->setLayerTextureTrimStats(ts);
            }

            // Propagate live game GPU 0 & GPU 1 VRAM pools into ResourceCatalog so VRAM Manager shows real game memory!
            auto syncLiveGamePool = [&](const std::string& resName, uint64_t bytes, GpuId targetGpu, ResidencyState targetState) {
                if (bytes == 0) return;
                auto existing = vramManager_.listResources();
                for (const auto& r : existing) {
                    if (r.name == resName) {
                        vramManager_.advanceFrame(1);
                        return;
                    }
                }
                ResourceDescriptor desc{};
                desc.name = resName;
                desc.kind = ResourceKind::Texture2D;
                desc.format = "LiveGameVulkan";
                desc.sizeBytes = bytes;
                desc.assignedGpu = targetGpu;
                desc.priority = (targetGpu == 0) ? ResourcePriority::HighActive : ResourcePriority::ColdCacheCandidate;
                auto rid = vramManager_.registerResource(desc);
                if (targetState == ResidencyState::ResidentSecondary) {
                    vramManager_.forceMigrate(rid, ResidencyState::ResidentSecondary);
                }
            };
            if (!exeName.empty()) {
                syncLiveGamePool("GameVRAM_GPU0_" + exeName, vramGpu0, 0, ResidencyState::ResidentPrimary);
                if (vramGpu1 > 0) {
                    syncLiveGamePool("GameOffload_GPU1_" + exeName, vramGpu1, 1, ResidencyState::ResidentSecondary);
                }
            }

            std::string activeStrategy = "Auto";
            if (scheduler_) {
                auto dec = scheduler_->getLastDecision();
                activeStrategy = toString(dec.requestedStrategy == SchedulerStrategy::Auto
                    ? dec.activeStrategy
                    : dec.requestedStrategy);
            }

            return json{
                {"ok", true},
                {"fsrEnabled", gameFpsMonitor_->getLayerFsrEnabled()},
                {"rcasSharpness", gameFpsMonitor_->getLayerRcasSharpness()},
                {"textureQuality", gameFpsMonitor_->getLayerTextureQuality()},
                {"trimThresholdPct", gameFpsMonitor_->getLayerTrimThresholdPct()},
                {"strategy", activeStrategy}
            }.dump();
        }

        if (cmd == "layer_set_texture_quality") {
            if (!gameFpsMonitor_) {
                return json{{"ok", false}, {"error", "GameFpsMonitor not attached"}}.dump();
            }
            gameFpsMonitor_->setLayerTextureQuality(req.value("quality", 0),
                                                    req.value("thresholdPct", gameFpsMonitor_->getLayerTrimThresholdPct()));
            return json{
                {"ok", true},
                {"textureQuality", gameFpsMonitor_->getLayerTextureQuality()},
                {"trimThresholdPct", gameFpsMonitor_->getLayerTrimThresholdPct()}
            }.dump();
        }

        if (cmd == "layer_set_config") {
            if (!gameFpsMonitor_) {
                return json{{"ok", false}, {"error", "GameFpsMonitor not attached"}}.dump();
            }
            bool fsrOn = req.value("fsrEnabled", false);
            float sharp = req.value("rcasSharpness", 0.75f);
            gameFpsMonitor_->setLayerFsrConfig(fsrOn, sharp);
            std::string activeStrategy = "Auto";
            if (scheduler_) {
                auto dec = scheduler_->getLastDecision();
                activeStrategy = toString(dec.requestedStrategy == SchedulerStrategy::Auto
                    ? dec.activeStrategy
                    : dec.requestedStrategy);
            }

            return json{
                {"ok", true},
                {"fsrEnabled", gameFpsMonitor_->getLayerFsrEnabled()},
                {"rcasSharpness", gameFpsMonitor_->getLayerRcasSharpness()},
                {"strategy", activeStrategy}
            }.dump();
        }

        if (cmd == "set_config") {
            if (req.contains("pollingIntervalMs") && req["pollingIntervalMs"].is_number_unsigned()) {
                gpuMonitor_.setPollingIntervalMs(req["pollingIntervalMs"].get<uint32_t>());
            }
            if (req.contains("logLevel") && req["logLevel"].is_string()) {
                Logger::instance().setLevel(req["logLevel"].get<std::string>());
            }
            if (gameFpsMonitor_ && req.contains("textureQuality") && req["textureQuality"].is_number_integer()) {
                gameFpsMonitor_->setLayerTextureQuality(
                    req["textureQuality"].get<int>(),
                    req.value("trimThresholdPct", gameFpsMonitor_->getLayerTrimThresholdPct()));
            }
            if (req.contains("coldCacheMaxMb") && req["coldCacheMaxMb"].is_number_unsigned()) {
                uint64_t mb = req["coldCacheMaxMb"].get<uint64_t>();
                vramManager_.setColdCacheMaxBytes(mb * 1024ULL * 1024ULL);
            }
            return json{{"ok", true}}.dump();
        }

        if (cmd == "shutdown") {
            Logger::info("NamedPipeServer", "Shutdown requested via IPC");
            shutdownRequested_.store(true);
            running_.store(false);
            return json{{"ok", true}, {"message", "Shutting down core"}}.dump();
        }

        return json{{"ok", false}, {"error", "Unknown command: " + cmd}}.dump();
    } catch (const std::exception& ex) {
        Logger::error("NamedPipeServer", "Failed to process IPC request: {}", ex.what());
        return json{{"ok", false}, {"error", ex.what()}}.dump();
    }
}

void NamedPipeServer::serverLoop() {
    std::wstring wPipe = utf8ToWide(pipeName_);

    while (running_.load() && !shutdownRequested_.load()) {
        HANDLE hPipe = CreateNamedPipeW(
            wPipe.c_str(),
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            PIPE_UNLIMITED_INSTANCES,
            65536,
            65536,
            0,
            nullptr);

        if (hPipe == INVALID_HANDLE_VALUE) {
            Logger::error("NamedPipeServer", "CreateNamedPipeW failed: GetLastError={}", GetLastError());
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        BOOL connected = ConnectNamedPipe(hPipe, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
        if (!running_.load() || shutdownRequested_.load()) {
            CloseHandle(hPipe);
            break;
        }

        if (connected) {
            handleClientPipe(hPipe);
        }

        FlushFileBuffers(hPipe);
        DisconnectNamedPipe(hPipe);
        CloseHandle(hPipe);
    }
}

void NamedPipeServer::handleClientPipe(void* pipeHandle) {
    HANDLE hPipe = static_cast<HANDLE>(pipeHandle);
    std::string buffer;
    char chunk[4096];

    while (running_.load() && !shutdownRequested_.load()) {
        DWORD bytesRead = 0;
        BOOL ok = ReadFile(hPipe, chunk, sizeof(chunk), &bytesRead, nullptr);
        if (!ok || bytesRead == 0) {
            break;
        }
        buffer.append(chunk, bytesRead);

        size_t nlPos = 0;
        while ((nlPos = buffer.find('\n')) != std::string::npos) {
            std::string line = buffer.substr(0, nlPos);
            buffer.erase(0, nlPos + 1);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty()) continue;

            std::string response = handleRequestJson(line);
            response.push_back('\n');

            DWORD bytesWritten = 0;
            if (!WriteFile(hPipe, response.data(), static_cast<DWORD>(response.size()), &bytesWritten, nullptr)) {
                return;
            }
        }
    }
}

} // namespace cfr
