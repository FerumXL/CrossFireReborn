#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "cfr/hardware/HardwareManager.h"
#include "cfr/monitor/AdlSensorProvider.h"
#include "cfr/monitor/GpuTelemetry.h"
#include "cfr/monitor/NvmlSensorProvider.h"

namespace cfr {

class GpuMonitor {
public:
    explicit GpuMonitor(HardwareManager& hardwareManager);
    ~GpuMonitor();

    bool start(uint32_t intervalMs = 1000);
    void stop();
    bool isRunning() const { return running_.load(); }

    void setPollingIntervalMs(uint32_t intervalMs);
    uint32_t getPollingIntervalMs() const { return intervalMs_.load(); }

    // Synchronous one-shot sample (usable in CLI probe / tests).
    SystemTelemetrySnapshot sampleOnce();

    // Thread-safe access to latest sampled telemetry.
    SystemTelemetrySnapshot getLatestSnapshot() const;

private:
    void pollingLoop();
    void initPdh();
    void cleanupPdh();
    double sampleCpuUsage();
    void sampleGpuPdhMetrics(
        std::vector<std::pair<AdapterLuid, double>>& outUsage,
        std::vector<std::pair<AdapterLuid, uint64_t>>& outDedicatedVramUsed,
        std::vector<std::pair<AdapterLuid, uint64_t>>& outSharedVramUsed);

    HardwareManager& hardwareManager_;
    AdlSensorProvider adlProvider_;
    NvmlSensorProvider nvmlProvider_;

    std::atomic<bool> running_{false};
    std::atomic<uint32_t> intervalMs_{1000};
    std::thread worker_;

    mutable std::mutex snapshotMutex_;
    SystemTelemetrySnapshot latestSnapshot_;

    // PDH handles (void* to keep Windows headers out of public header)
    void* pdhQuery_ = nullptr;
    void* pdhGpuEngineCounter_ = nullptr;
    void* pdhGpuDedMemCounter_ = nullptr;
    void* pdhGpuSharedMemCounter_ = nullptr;
    bool pdhInitialized_ = false;

    // CPU usage delta tracking via GetSystemTimes
    uint64_t prevIdleTime_ = 0;
    uint64_t prevKernelTime_ = 0;
    uint64_t prevUserTime_ = 0;
    bool hasPrevCpuSample_ = false;
};

} // namespace cfr
