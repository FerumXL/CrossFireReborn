#pragma once

#include <atomic>
#include <string>
#include <thread>

#include "cfr/assist/DualAssistEngine.h"
#include "cfr/diagnostics/DualGpuMeasure.h"
#include "cfr/diagnostics/DiagnosticsRunner.h"
#include "cfr/hardware/HardwareManager.h"
#include "cfr/monitor/GameFpsMonitor.h"
#include "cfr/monitor/GpuMonitor.h"
#include "cfr/render/TestRenderer.h"
#include "cfr/scheduler/AdaptiveMultiGpuScheduler.h"
#include "cfr/streaming/StreamingEngine.h"
#include "cfr/transfer/TransferBenchmark.h"
#include "cfr/transfer/TransferEngine.h"
#include "cfr/vram/BasicVramManager.h"

namespace cfr {

// Windows Named Pipe JSON-RPC server connecting CrossFireCore (C++20) and CrossFireControlCenter (WPF C#).
// Protocol: newline-delimited UTF-8 JSON requests and responses over \\.\pipe\CrossFireRebornCore
class NamedPipeServer {
public:
    NamedPipeServer(
        HardwareManager& hardwareManager,
        GpuMonitor& gpuMonitor,
        BasicVramManager& vramManager,
        std::string pipeName = R"(\\.\pipe\CrossFireRebornCore)",
        TransferEngine* transferEngine = nullptr,
        TransferBenchmark* transferBenchmark = nullptr,
        StreamingEngine* streamingEngine = nullptr,
        DualAssistEngine* dualAssistEngine = nullptr,
        TestRenderer* testRenderer = nullptr,
        DiagnosticsRunner* diagnosticsRunner = nullptr,
        AdaptiveMultiGpuScheduler* scheduler = nullptr,
        GameFpsMonitor* gameFpsMonitor = nullptr);
    ~NamedPipeServer();

    bool start();
    void stop();
    bool isRunning() const { return running_.load(); }

    // Exposed for direct unit testing without pipe overhead.
    std::string handleRequestJson(const std::string& requestJson);

private:
    void serverLoop();
    void handleClientPipe(void* pipeHandle);

    HardwareManager& hardwareManager_;
    GpuMonitor& gpuMonitor_;
    BasicVramManager& vramManager_;
    TransferEngine* transferEngine_ = nullptr;
    TransferBenchmark* transferBenchmark_ = nullptr;
    StreamingEngine* streamingEngine_ = nullptr;
    DualAssistEngine* dualAssistEngine_ = nullptr;
    TestRenderer* testRenderer_ = nullptr;
    DualGpuMeasure dualMeasure_;
    DiagnosticsRunner* diagnosticsRunner_ = nullptr;
    AdaptiveMultiGpuScheduler* scheduler_ = nullptr;
    GameFpsMonitor* gameFpsMonitor_ = nullptr;
    std::string pipeName_;

    std::atomic<bool> running_{false};
    std::atomic<bool> shutdownRequested_{false};
    std::thread serverThread_;
    uint64_t startTimeMs_ = 0;
};

} // namespace cfr
