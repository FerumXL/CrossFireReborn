#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "cfr/assist/DualAssistEngine.h"
#include "cfr/hardware/HardwareManager.h"
#include "cfr/monitor/GpuMonitor.h"
#include "cfr/render/TestRenderer.h"
#include "cfr/streaming/StreamingEngine.h"
#include "cfr/transfer/TransferBenchmark.h"
#include "cfr/transfer/TransferEngine.h"
#include "cfr/vram/BasicVramManager.h"

namespace cfr {

struct LeakCheckMetrics {
    bool passed = false;
    uint32_t cyclesRun = 0;
    uint64_t baselinePrivateBytes = 0;
    uint64_t finalPrivateBytes = 0;
    int64_t privateDeltaBytes = 0;
    uint32_t baselineHandles = 0;
    uint32_t finalHandles = 0;
    int32_t handleDelta = 0;
    std::string summary;
};

struct SoakTestMetrics {
    bool passed = false;
    double durationSeconds = 0.0;
    uint64_t framesCompleted = 0;
    double firstHalfAvgFrameMs = 0.0;
    double secondHalfAvgFrameMs = 0.0;
    double degradationPercent = 0.0;
    std::string summary;
};

struct StressTestMetrics {
    bool passed = false;
    uint64_t frameProtectionBlocks = 0;
    uint64_t hysteresisSuppressions = 0;
    uint64_t parallelTransfersSucceeded = 0;
    uint64_t computeTasksEvaluated = 0;
    std::string summary;
};

struct CapacityModeMetrics {
    bool passed = false;
    bool secondaryUsesSharedMemory = false;
    std::string secondaryPoolType = "Н/Д";
    double adaptiveVramThresholdPercent = 78.0;

    uint32_t coldResourcesStoredInSecondary = 0;
    uint64_t coldBytesStoredInSecondary = 0;
    uint32_t coldResourcesReclaimed = 0;
    uint32_t migratedBackToPrimaryCount = 0;
    uint64_t migratedBackBytes = 0;

    double avgReturnLatencyMs = 0.0;
    double p95ReturnLatencyMs = 0.0;
    double maxReturnLatencyMs = 0.0;
    uint32_t criticalPathStalls = 0;
    std::string summary;
};

struct DiagnosticsReport {
    bool running = false;
    bool completed = false;
    bool allPassed = false;
    int progressPercent = 0;
    std::string currentStage = "Готов";

    StressTestMetrics stress{};
    LeakCheckMetrics leaks{};
    SoakTestMetrics soak{};
    RenderBenchmarkReport comparison{};
    CapacityModeMetrics capacity{};

    std::string reportJsonPath;
    std::string reportMarkdownPath;
    std::string finalVerdict;
    std::string errorMessage;
};

// Phase 7 Comprehensive Diagnostics Suite:
// 1) Stress test (VRAM + Streaming FrameProtection/Hysteresis + parallel TransferEngine + DualAssist)
// 2) Memory & Handle leak check (GetProcessMemoryInfo + GetProcessHandleCount over repeated cycles)
// 3) Stability Soak test (continuous full-stack run, frame time stability & deadlock check)
// 4) Single GPU vs Dual GPU (+ FSR 1) comparative benchmark & JSON/Markdown report generation
class DiagnosticsRunner {
public:
    DiagnosticsRunner(
        HardwareManager& hw,
        GpuMonitor& monitor,
        BasicVramManager& vram,
        TransferEngine& transfer,
        StreamingEngine& streaming,
        DualAssistEngine& assist,
        TestRenderer& renderer);
    ~DiagnosticsRunner();

    DiagnosticsRunner(const DiagnosticsRunner&) = delete;
    DiagnosticsRunner& operator=(const DiagnosticsRunner&) = delete;

    DiagnosticsReport runSync(uint32_t leakCycles = 20, uint32_t soakSeconds = 12, uint32_t benchFrames = 18);
    bool startAsync(uint32_t leakCycles = 15, uint32_t soakSeconds = 8, uint32_t benchFrames = 15);
    DiagnosticsReport getLatestReport() const;
    bool isRunning() const { return running_.load(); }

private:
    StressTestMetrics runStressStage();
    LeakCheckMetrics runLeakCheckStage(uint32_t cycles);
    SoakTestMetrics runSoakStage(uint32_t durationSeconds);
    CapacityModeMetrics runCapacityModeStage();
    void saveReportsToDisk(DiagnosticsReport& report) const;

    static void sampleProcessResources(uint64_t& outPrivateBytes, uint64_t& outWorkingSetBytes, uint32_t& outHandles);
    static std::wstring getReportsDirW();

    HardwareManager& hw_;
    GpuMonitor& monitor_;
    BasicVramManager& vram_;
    TransferEngine& transfer_;
    StreamingEngine& streaming_;
    DualAssistEngine& assist_;
    TestRenderer& renderer_;

    mutable std::mutex mutex_;
    DiagnosticsReport latestReport_{};
    std::atomic<bool> running_{false};
    std::thread workerThread_;
};

} // namespace cfr
