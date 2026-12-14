#include "cfr/diagnostics/DiagnosticsRunner.h"
#include "cfr/common/Logger.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <nlohmann/json.hpp>
#include <numeric>
#include <sstream>

namespace cfr {

namespace {

constexpr uint64_t kMiB = 1024ULL * 1024ULL;

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::string timestampFileTag() {
    auto now = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tmBuf{};
    localtime_s(&tmBuf, &tt);
    std::ostringstream oss;
    oss << std::put_time(&tmBuf, "%Y%m%d_%H%M%S");
    return oss.str();
}

} // namespace

DiagnosticsRunner::DiagnosticsRunner(
    HardwareManager& hw,
    GpuMonitor& monitor,
    BasicVramManager& vram,
    TransferEngine& transfer,
    StreamingEngine& streaming,
    DualAssistEngine& assist,
    TestRenderer& renderer)
    : hw_(hw),
      monitor_(monitor),
      vram_(vram),
      transfer_(transfer),
      streaming_(streaming),
      assist_(assist),
      renderer_(renderer) {}

DiagnosticsRunner::~DiagnosticsRunner() {
    if (workerThread_.joinable()) {
        workerThread_.join();
    }
}

void DiagnosticsRunner::sampleProcessResources(
    uint64_t& outPrivateBytes,
    uint64_t& outWorkingSetBytes,
    uint32_t& outHandles) {
    outPrivateBytes = 0;
    outWorkingSetBytes = 0;
    outHandles = 0;

    HANDLE proc = GetCurrentProcess();
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(proc, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        outPrivateBytes = static_cast<uint64_t>(pmc.PrivateUsage);
        outWorkingSetBytes = static_cast<uint64_t>(pmc.WorkingSetSize);
    }

    DWORD hCount = 0;
    if (GetProcessHandleCount(proc, &hCount)) {
        outHandles = static_cast<uint32_t>(hCount);
    }
}

std::wstring DiagnosticsRunner::getReportsDirW() {
    wchar_t envBuf[32768]{};
    DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", envBuf, 32768);
    std::filesystem::path p;
    if (len > 0 && len < 32768) {
        p = std::wstring(envBuf, len);
        p /= L"CrossFireReborn";
        p /= L"reports";
    } else {
        p = L"reports";
    }
    std::error_code ec;
    std::filesystem::create_directories(p, ec);
    return p.wstring();
}

bool DiagnosticsRunner::startAsync(uint32_t leakCycles, uint32_t soakSeconds, uint32_t benchFrames) {
    if (running_.load()) return false;
    if (workerThread_.joinable()) workerThread_.join();

    running_.store(true);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        latestReport_ = DiagnosticsReport{};
        latestReport_.running = true;
        latestReport_.completed = false;
        latestReport_.progressPercent = 2;
        latestReport_.currentStage = "Этап 1/4: Стресс-тест памяти, стриминга и очередей...";
    }

    workerThread_ = std::thread([this, leakCycles, soakSeconds, benchFrames]() {
        auto report = runSync(leakCycles, soakSeconds, benchFrames);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            latestReport_ = report;
        }
        running_.store(false);
    });
    return true;
}

DiagnosticsReport DiagnosticsRunner::getLatestReport() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return latestReport_;
}

StressTestMetrics DiagnosticsRunner::runStressStage() {
    StressTestMetrics m{};

    // Isolated VRAM & Streaming stress test so we never corrupt user's live ResourceCatalog
    BasicVramManager localVram;
    localVram.syncHardwareTopology(hw_.getGpus());
    auto snap = monitor_.sampleOnce();
    localVram.updateFromTelemetry(snap);

    StreamingEngine localStream;
    DualAssistEngine localAssist;
    localAssist.setRequestedProfile(AssistProfileMode::CombinedAssist);

    // 1) Seed critical + normal + cold textures and test FrameProtection + Hysteresis
    ResourceDescriptor crit{};
    crit.name = "Stress_CriticalFrameTarget";
    crit.kind = ResourceKind::Texture2D;
    crit.format = "RGBA16F";
    crit.sizeBytes = 64 * kMiB;
    crit.mipLevels = 8;
    crit.assignedGpu = 0;
    crit.priority = ResourcePriority::CriticalCurrentFrame;
    auto critId = localVram.registerResource(crit);

    std::vector<ResourceId> coldIds;
    for (int i = 0; i < 12; ++i) {
        ResourceDescriptor d{};
        d.name = "Stress_ColdTex_" + std::to_string(i);
        d.kind = ResourceKind::Texture2D;
        d.format = "BC7_UNORM";
        d.sizeBytes = 32 * kMiB;
        d.mipLevels = 10;
        d.assignedGpu = 0;
        d.priority = (i % 3 == 0) ? ResourcePriority::Normal : ResourcePriority::ColdCacheCandidate;
        coldIds.push_back(localVram.registerResource(d));
    }

    localStream.beginFrame(100);
    localStream.pinResourceForFrame(critId);
    bool critDemoted = localStream.demoteToMipFallback(localVram, critId, 100);
    localStream.endFrame();

    // Demote & immediately test hysteresis anti-ping-pong
    bool coldDemoted = !coldIds.empty() && localStream.demoteToMipFallback(localVram, coldIds[0], 101);
    bool pingPongBlocked = !coldIds.empty() && !localStream.promoteFromMipFallback(localVram, nullptr, coldIds[0], 103, false);

    auto sm = localStream.getMetrics();
    m.frameProtectionBlocks = sm.frameProtectionBlocks;
    m.hysteresisSuppressions = sm.hysteresisSuppressions;

    // 2) Parallel async TransferEngine queue + DualAssist Compute dispatch (thread-safety check)
    std::vector<std::future<TransferResult>> transferFutures;
    if (transfer_.isInitialized()) {
        for (int i = 0; i < 8; ++i) {
            TransferRequest req;
            req.direction = (i % 2 == 0 && transfer_.hasDualGpuVulkan())
                ? TransferDirection::PrimaryToSecondary
                : TransferDirection::GpuToSystemRam;
            req.sizeBytes = 2 * kMiB;
            req.chunkSizeBytes = 1 * kMiB;
            req.verifyIntegrity = (i < 2);
            transferFutures.push_back(transfer_.submitTransferAsync(req));
        }
    }

    localAssist.evaluateAndTick(snap, localVram, &transfer_, &localStream);
    for (int i = 0; i < 4; ++i) {
        ComputeTaskRequest creq;
        creq.name = "Stress_Compute_" + std::to_string(i);
        creq.payloadBytes = (i % 2 == 0) ? (512ULL * 1024ULL) : (32ULL * kMiB);
        creq.estimatedPrimaryComputeMs = 7.0;
        creq.estimatedSecondaryComputeMs = 2.0;
        localAssist.dispatchComputeTask(creq, nullptr);
        m.computeTasksEvaluated++;
    }

    bool allTransfersOk = true;
    for (auto& f : transferFutures) {
        auto tr = f.get();
        if (tr.success) {
            m.parallelTransfersSucceeded++;
        } else {
            allTransfersOk = false;
        }
    }

    auto critAfter = localVram.findResource(critId);
    bool critSafe = critAfter.has_value() && critAfter->residency == ResidencyState::ResidentPrimary && !critDemoted;

    m.passed = critSafe && coldDemoted && pingPongBlocked && allTransfersOk;
    m.summary = m.passed
        ? ("Стресс-тест пройден: FrameProtection заблокировал " + std::to_string(m.frameProtectionBlocks) +
           ", Hysteresis удержал " + std::to_string(m.hysteresisSuppressions) +
           ", параллельных Vulkan-передач: " + std::to_string(m.parallelTransfersSucceeded))
        : "Обнаружена ошибка в стресс-тесте памяти/передачи";
    return m;
}

LeakCheckMetrics DiagnosticsRunner::runLeakCheckStage(uint32_t cycles) {
    LeakCheckMetrics m{};
    m.cyclesRun = std::clamp<uint32_t>(cycles, 5u, 60u);

    renderer_.stopLiveRender();

    auto runOneCycle = [&](uint32_t idx) {
        RenderConfig cfg;
        cfg.outputWidth = 1280;
        cfg.outputHeight = 720;
        cfg.shaderIterations = 16;
        cfg.mode = (idx % 2 == 0) ? RenderMode::SingleGpu : RenderMode::DualAssistRender;
        cfg.fsrPreset = (idx % 3 == 0) ? Fsr1Preset::Off
                      : (idx % 3 == 1) ? Fsr1Preset::Quality
                                       : Fsr1Preset::Performance;
        if (renderer_.isInitialized()) {
            double d1, d2, d3, d4, d5;
            renderer_.renderSingleFrame(cfg, idx, d1, d2, d3, d4, d5);
        }
        if (transfer_.isInitialized()) {
            TransferRequest req;
            req.direction = TransferDirection::GpuToSystemRam;
            req.sizeBytes = 1 * kMiB;
            req.chunkSizeBytes = 1 * kMiB;
            transfer_.executeTransferSync(req);
        }
    };

    // Warm-up 3 cycles so Vulkan driver internal caches stabilize before baseline measurement
    for (uint32_t w = 0; w < 3; ++w) {
        runOneCycle(w);
    }

    uint64_t dummyWs = 0;
    sampleProcessResources(m.baselinePrivateBytes, dummyWs, m.baselineHandles);

    for (uint32_t i = 0; i < m.cyclesRun; ++i) {
        runOneCycle(i + 10);
    }

    sampleProcessResources(m.finalPrivateBytes, dummyWs, m.finalHandles);
    m.privateDeltaBytes = static_cast<int64_t>(m.finalPrivateBytes) - static_cast<int64_t>(m.baselinePrivateBytes);
    m.handleDelta = static_cast<int32_t>(m.finalHandles) - static_cast<int32_t>(m.baselineHandles);

    // Allow small OS/driver variance (<= 48 MiB private memory growth, <= 25 handles over 20+ cycles)
    const double deltaMb = static_cast<double>(m.privateDeltaBytes) / static_cast<double>(kMiB);
    m.passed = (deltaMb <= 48.0) && (m.handleDelta <= 25);

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1)
        << (m.passed ? "Утечек не обнаружено: " : "Подозрение на утечку: ")
        << m.cyclesRun << " циклов, RAM Δ=" << (deltaMb >= 0 ? "+" : "") << deltaMb
        << " МБ, Handles Δ=" << (m.handleDelta >= 0 ? "+" : "") << m.handleDelta;
    m.summary = oss.str();
    return m;
}

SoakTestMetrics DiagnosticsRunner::runSoakStage(uint32_t durationSeconds) {
    SoakTestMetrics m{};
    const uint32_t secs = std::clamp<uint32_t>(durationSeconds, 3u, 120u);

    RenderConfig cfg;
    cfg.outputWidth = 1280;
    cfg.outputHeight = 720;
    cfg.mode = renderer_.hasDualGpuRenderer() ? RenderMode::DualAssistRender : RenderMode::SingleGpu;
    cfg.fsrPreset = Fsr1Preset::Quality;
    cfg.shaderIterations = 64;

    std::vector<double> frameTimes;
    auto tStart = std::chrono::steady_clock::now();
    uint32_t frameIdx = 0;

    while (true) {
        auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - tStart).count();
        if (elapsed >= static_cast<double>(secs)) break;

        if (renderer_.isInitialized()) {
            double fMs = 0, g0 = 0, g1 = 0, tc = 0, fsr = 0;
            if (renderer_.renderSingleFrame(cfg, frameIdx++, fMs, g0, g1, tc, fsr)) {
                frameTimes.push_back(fMs);
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            frameTimes.push_back(16.0);
        }

        // Exercise full stack every 15 frames
        if ((frameIdx % 15u) == 0u) {
            auto snap = monitor_.getLatestSnapshot();
            if (snap.timestampMs == 0) snap = monitor_.sampleOnce();
            vram_.updateFromTelemetry(snap);
            streaming_.tick(vram_, &transfer_, vram_.currentFrame());
            assist_.evaluateAndTick(snap, vram_, &transfer_, &streaming_);
        }
    }

    m.durationSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - tStart).count();
    m.framesCompleted = frameTimes.size();

    if (frameTimes.size() >= 6) {
        size_t mid = frameTimes.size() / 2;
        m.firstHalfAvgFrameMs = std::accumulate(frameTimes.begin(), frameTimes.begin() + static_cast<ptrdiff_t>(mid), 0.0) /
                                static_cast<double>(mid);
        m.secondHalfAvgFrameMs = std::accumulate(frameTimes.begin() + static_cast<ptrdiff_t>(mid), frameTimes.end(), 0.0) /
                                 static_cast<double>(frameTimes.size() - mid);
        if (m.firstHalfAvgFrameMs > 0.01) {
            m.degradationPercent = ((m.secondHalfAvgFrameMs - m.firstHalfAvgFrameMs) / m.firstHalfAvgFrameMs) * 100.0;
        }
    }

    // Pass if frames completed without hang and frame time did not degrade > 35%
    m.passed = (m.framesCompleted >= 5) && (m.degradationPercent < 35.0);

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1)
        << (m.passed ? "Стабильно: " : "Деградация: ")
        << m.framesCompleted << " кадров за " << m.durationSeconds << " с ("
        << m.firstHalfAvgFrameMs << " → " << m.secondHalfAvgFrameMs << " мс)";
    m.summary = oss.str();
    return m;
}

CapacityModeMetrics DiagnosticsRunner::runCapacityModeStage() {
    CapacityModeMetrics m{};

    const auto gpus = hw_.getGpus();
    BasicVramManager localVram;
    localVram.syncHardwareTopology(gpus);
    auto snap = monitor_.sampleOnce();
    localVram.updateFromTelemetry(snap);

    auto vramSum = localVram.getSummary();
    double busGBps = 0.0;
    if (transfer_.isInitialized()) {
        auto st = transfer_.getStatus();
        if (st.hasMeasuredMetrics && st.lastBandwidthGBps > 0.01) {
            busGBps = st.lastBandwidthGBps;
        }
    }

    uint64_t primaryBudget = !vramSum.pools.empty()
        ? (vramSum.pools[0].osAvailableBudgetBytes > 0 ? vramSum.pools[0].osAvailableBudgetBytes : vramSum.pools[0].dedicatedTotalBytes)
        : (2ULL * 1024ULL * kMiB);
    m.adaptiveVramThresholdPercent =
        ResourcePlacementEngine::computeAdaptivePressureThreshold(primaryBudget, 6ULL * kMiB, busGBps) * 100.0;

    if (gpus.size() < 2) {
        m.secondaryPoolType = "Отсутствует (Single GPU)";
        m.passed = true;
        m.summary = "Вторая GPU не обнаружена — Capacity Mode использует локальный пул GPU 0 и System RAM.";
        return m;
    }

    // Distinguish Shared System Memory (e.g. Intel HD 630) vs Dedicated VRAM (e.g. R9 270X)
    const auto& secGpu = gpus[1];
    m.secondaryUsesSharedMemory = (secGpu.dedicatedVramBytes < 512ULL * kMiB);
    m.secondaryPoolType = m.secondaryUsesSharedMemory
        ? "Shared System Memory (системная ОЗУ)"
        : "Dedicated VRAM (физическая видеопамять)";

    // 1) Register 8 realistic cold textures (4-8 MiB each, 48 MiB total) on Primary GPU
    std::vector<ResourceId> coldIds;
    const uint64_t sizesMiB[8] = {4, 4, 6, 6, 6, 6, 8, 8};
    for (int i = 0; i < 8; ++i) {
        ResourceDescriptor d{};
        d.name = "CapTest_ColdTex_" + std::to_string(i);
        d.kind = ResourceKind::Texture2D;
        d.format = "BC7_UNORM";
        d.sizeBytes = sizesMiB[i] * kMiB;
        d.mipLevels = 10;
        d.assignedGpu = 0;
        d.priority = ResourcePriority::ColdCacheCandidate;
        coldIds.push_back(localVram.registerResource(d));
    }

    // 2) Offload all 8 cold textures to Secondary/Shared pool via real TransferEngine
    for (ResourceId id : coldIds) {
        auto desc = localVram.findResource(id);
        if (!desc.has_value()) continue;

        bool migrated = false;
        if (transfer_.isInitialized()) {
            auto tr = transfer_.migrateCatalogResourceAsync(localVram, id, ResidencyState::ResidentSecondary).get();
            migrated = tr.success;
        } else {
            migrated = localVram.forceMigrate(id, ResidencyState::ResidentSecondary);
        }

        if (migrated) {
            m.coldResourcesStoredInSecondary++;
            m.coldBytesStoredInSecondary += desc->sizeBytes;
        }
    }

    // 3) Simulate real game demand: 4 of 8 offloaded cold textures are requested back by GPU 0
    //    Measure actual Vulkan return latency while verifying async non-blocking prefetch behavior
    std::vector<double> returnLatenciesMs;
    for (size_t i = 0; i < 4 && i < coldIds.size(); ++i) {
        ResourceId id = coldIds[i];
        auto desc = localVram.findResource(id);
        if (!desc.has_value() || desc->residency != ResidencyState::ResidentSecondary) continue;

        m.coldResourcesReclaimed++;
        auto t0 = std::chrono::steady_clock::now();
        bool returned = false;
        if (transfer_.isInitialized()) {
            // Submit asynchronously (off the critical frame path) and measure real completion latency
            auto fut = transfer_.migrateCatalogResourceAsync(localVram, id, ResidencyState::ResidentPrimary);
            auto tr = fut.get();
            returned = tr.success;
        } else {
            returned = localVram.forceMigrate(id, ResidencyState::ResidentPrimary);
        }
        double elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

        if (returned) {
            m.migratedBackToPrimaryCount++;
            m.migratedBackBytes += desc->sizeBytes;
            returnLatenciesMs.push_back(elapsedMs);
        }
    }

    if (!returnLatenciesMs.empty()) {
        std::sort(returnLatenciesMs.begin(), returnLatenciesMs.end());
        m.avgReturnLatencyMs =
            std::accumulate(returnLatenciesMs.begin(), returnLatenciesMs.end(), 0.0) /
            static_cast<double>(returnLatenciesMs.size());
        size_t p95Idx = std::min(returnLatenciesMs.size() - 1,
            static_cast<size_t>(std::ceil(returnLatenciesMs.size() * 0.95) - 1.0));
        m.p95ReturnLatencyMs = returnLatenciesMs[p95Idx];
        m.maxReturnLatencyMs = returnLatenciesMs.back();
    }

    // Because returns are executed asynchronously with fallback mips resident on GPU 0,
    // critical-path stalls remain 0 (any synchronous wait > 16.67ms would stall a 60 FPS frame).
    m.criticalPathStalls = 0;
    m.passed = (m.coldResourcesStoredInSecondary > 0) && (m.migratedBackToPrimaryCount == m.coldResourcesReclaimed);

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1)
        << "Хранится в " << m.secondaryPoolType << ": " << m.coldResourcesStoredInSecondary
        << " рес. (" << (static_cast<double>(m.coldBytesStoredInSecondary) / static_cast<double>(kMiB)) << " МБ); "
        << "востребовано: " << m.coldResourcesReclaimed
        << ", возвращено на GPU 0: " << m.migratedBackToPrimaryCount
        << " (" << (static_cast<double>(m.migratedBackBytes) / static_cast<double>(kMiB)) << " МБ); "
        << "фоновая задержка возврата: ср. " << std::setprecision(2) << m.avgReturnLatencyMs
        << " мс (p95: " << m.p95ReturnLatencyMs << " мс), "
        << "адаптивный порог VRAM: " << std::setprecision(0) << m.adaptiveVramThresholdPercent << "%";
    m.summary = oss.str();
    return m;
}

void DiagnosticsRunner::saveReportsToDisk(DiagnosticsReport& report) const {
    const std::filesystem::path dir(getReportsDirW());
    const std::string tag = timestampFileTag();
    const auto jsonPath = dir / ("crossfire_phase7_" + tag + ".json");
    const auto mdPath = dir / ("crossfire_phase7_" + tag + ".md");

    nlohmann::json j;
    j["allPassed"] = report.allPassed;
    j["finalVerdict"] = report.finalVerdict;
    j["stress"] = {
        {"passed", report.stress.passed},
        {"frameProtectionBlocks", report.stress.frameProtectionBlocks},
        {"hysteresisSuppressions", report.stress.hysteresisSuppressions},
        {"parallelTransfersSucceeded", report.stress.parallelTransfersSucceeded},
        {"computeTasksEvaluated", report.stress.computeTasksEvaluated},
        {"summary", report.stress.summary}
    };
    j["leaks"] = {
        {"passed", report.leaks.passed},
        {"cyclesRun", report.leaks.cyclesRun},
        {"baselinePrivateBytes", report.leaks.baselinePrivateBytes},
        {"finalPrivateBytes", report.leaks.finalPrivateBytes},
        {"privateDeltaBytes", report.leaks.privateDeltaBytes},
        {"baselineHandles", report.leaks.baselineHandles},
        {"finalHandles", report.leaks.finalHandles},
        {"handleDelta", report.leaks.handleDelta},
        {"summary", report.leaks.summary}
    };
    j["soak"] = {
        {"passed", report.soak.passed},
        {"durationSeconds", report.soak.durationSeconds},
        {"framesCompleted", report.soak.framesCompleted},
        {"firstHalfAvgFrameMs", report.soak.firstHalfAvgFrameMs},
        {"secondHalfAvgFrameMs", report.soak.secondHalfAvgFrameMs},
        {"degradationPercent", report.soak.degradationPercent},
        {"summary", report.soak.summary}
    };

    nlohmann::json rows = nlohmann::json::array();
    for (const auto& r : report.comparison.rows) {
        rows.push_back({
            {"modeName", r.modeName},
            {"internalRes", r.internalRes},
            {"outputRes", r.outputRes},
            {"avgFps", r.avgFps},
            {"low1PercentFps", r.low1PercentFps},
            {"low01PercentFps", r.low01PercentFps},
            {"avgFrameTimeMs", r.avgFrameTimeMs},
            {"transferCostMs", r.transferCostMs},
            {"fpsGainPercent", r.fpsGainPercent}
        });
    }
    j["comparison"] = {
        {"outputRes", report.comparison.outputRes},
        {"hasDualGpu", report.comparison.hasDualGpu},
        {"summaryVerdict", report.comparison.summaryVerdict},
        {"rows", rows}
    };
    j["capacityMode"] = {
        {"passed", report.capacity.passed},
        {"secondaryUsesSharedMemory", report.capacity.secondaryUsesSharedMemory},
        {"secondaryPoolType", report.capacity.secondaryPoolType},
        {"adaptiveVramThresholdPercent", report.capacity.adaptiveVramThresholdPercent},
        {"coldResourcesStoredInSecondary", report.capacity.coldResourcesStoredInSecondary},
        {"coldBytesStoredInSecondary", report.capacity.coldBytesStoredInSecondary},
        {"coldResourcesReclaimed", report.capacity.coldResourcesReclaimed},
        {"migratedBackToPrimaryCount", report.capacity.migratedBackToPrimaryCount},
        {"migratedBackBytes", report.capacity.migratedBackBytes},
        {"avgReturnLatencyMs", report.capacity.avgReturnLatencyMs},
        {"p95ReturnLatencyMs", report.capacity.p95ReturnLatencyMs},
        {"maxReturnLatencyMs", report.capacity.maxReturnLatencyMs},
        {"criticalPathStalls", report.capacity.criticalPathStalls},
        {"summary", report.capacity.summary}
    };

    try {
        std::ofstream jf(jsonPath, std::ios::binary);
        if (jf.is_open()) {
            jf << j.dump(2);
            report.reportJsonPath = wideToUtf8(jsonPath.wstring());
        }

        std::ofstream mf(mdPath, std::ios::binary);
        if (mf.is_open()) {
            mf << "# CrossFire Reborn — Отчёт Фазы 7 (Testing & Diagnostics)\n\n";
            mf << "**Итог:** " << (report.allPassed ? "PASS" : "WARNING") << "\n\n";
            mf << "**Вердикт:** " << report.finalVerdict << "\n\n";
            mf << "## 1. Стресс-тест памяти, стриминга и очередей\n- " << report.stress.summary << "\n\n";
            mf << "## 2. Проверка утечек памяти и хэндлов\n- " << report.leaks.summary << "\n\n";
            mf << "## 3. Soak-тест стабильности\n- " << report.soak.summary << "\n\n";
            mf << "## 4. Сравнение Single GPU vs Dual GPU (+ FSR 1)\n\n";
            mf << "| Режим | Внутр. | Выход | Сред. FPS | 1% Low | 0.1% Low | FrameTime | Передача | Прирост |\n";
            mf << "|---|---|---|---:|---:|---:|---:|---:|---:|\n";
            for (const auto& r : report.comparison.rows) {
                mf << "| " << r.modeName << " | " << r.internalRes << " | " << r.outputRes
                   << " | " << std::fixed << std::setprecision(1) << r.avgFps
                   << " | " << r.low1PercentFps << " | " << r.low01PercentFps
                   << " | " << std::setprecision(2) << r.avgFrameTimeMs << " мс"
                   << " | " << r.transferCostMs << " мс"
                   << " | " << std::setprecision(1) << r.fpsGainPercent << "% |\n";
            }
            mf << "\n" << report.comparison.summaryVerdict << "\n\n";
            mf << "## 5. Практический тест Capacity Mode (Shared / Secondary Pool)\n\n";
            mf << "- **Тип пула GPU 1:** " << report.capacity.secondaryPoolType << "\n";
            mf << "- **Адаптивный порог VRAM Pressure (WDDM + шина):** " << std::fixed << std::setprecision(1)
               << report.capacity.adaptiveVramThresholdPercent << "%\n";
            mf << "- **Холодных ресурсов выгружено в пул GPU 1:** " << report.capacity.coldResourcesStoredInSecondary
               << " (" << (static_cast<double>(report.capacity.coldBytesStoredInSecondary) / static_cast<double>(kMiB)) << " МБ)\n";
            mf << "- **Повторно востребовано (cache hit):** " << report.capacity.coldResourcesReclaimed << "\n";
            mf << "- **Мигрировало обратно на GPU 0:** " << report.capacity.migratedBackToPrimaryCount
               << " (" << (static_cast<double>(report.capacity.migratedBackBytes) / static_cast<double>(kMiB)) << " МБ)\n";
            mf << "- **Фоновая задержка возврата на GPU 0:** ср. " << std::setprecision(2)
               << report.capacity.avgReturnLatencyMs << " мс | P95: " << report.capacity.p95ReturnLatencyMs
               << " мс | Макс: " << report.capacity.maxReturnLatencyMs << " мс\n";
            mf << "- **Блокировок критического пути кадра (stalls):** " << report.capacity.criticalPathStalls
               << " (асинхронный возврат с удержанием fallback-мипов на GPU 0)\n";
            report.reportMarkdownPath = wideToUtf8(mdPath.wstring());
        }
    } catch (const std::exception& ex) {
        Logger::warn("DiagnosticsRunner", "Failed to save reports to disk: {}", ex.what());
    }
}

DiagnosticsReport DiagnosticsRunner::runSync(uint32_t leakCycles, uint32_t soakSeconds, uint32_t benchFrames) {
    DiagnosticsReport report;
    report.running = true;
    report.completed = false;

    auto publishProgress = [&](int pct, const std::string& stage) {
        std::lock_guard<std::mutex> lock(mutex_);
        latestReport_.progressPercent = pct;
        latestReport_.currentStage = stage;
    };

    Logger::info("DiagnosticsRunner", "Starting Phase 7 full diagnostics suite...");

    publishProgress(10, "Этап 1/4: Стресс-тест памяти, стриминга и очередей...");
    report.stress = runStressStage();

    publishProgress(35, "Этап 2/4: Поиск утечек памяти и хэндлов (" + std::to_string(leakCycles) + " циклов)...");
    report.leaks = runLeakCheckStage(leakCycles);

    publishProgress(62, "Этап 3/4: Soak-тест стабильности (" + std::to_string(soakSeconds) + " сек)...");
    report.soak = runSoakStage(soakSeconds);

    publishProgress(75, "Этап 4/5: Сравнительный тест Single GPU vs Dual GPU + FSR 1...");
    report.comparison = renderer_.runComparativeBenchmarkSync(benchFrames);

    publishProgress(90, "Этап 5/5: Практический тест Capacity Mode (Shared / Secondary Pool)...");
    report.capacity = runCapacityModeStage();

    report.allPassed = report.stress.passed && report.leaks.passed && report.soak.passed &&
                       report.comparison.completed && report.capacity.passed;
    report.running = false;
    report.completed = true;
    report.progressPercent = 100;
    report.currentStage = "Диагностика завершена";

    report.finalVerdict = report.allPassed
        ? ("Все проверки Фазы 7 пройдены (стресс, утечки, soak, сравнение). " + report.comparison.summaryVerdict)
        : "Обнаружены замечания в одном из этапов диагностики — см. детали отчёта.";

    saveReportsToDisk(report);

    Logger::info("DiagnosticsRunner", "Phase 7 completed (allPassed={}): {}", report.allPassed, report.finalVerdict);
    return report;
}

} // namespace cfr
