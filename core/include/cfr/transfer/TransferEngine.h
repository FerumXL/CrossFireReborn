#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#include "cfr/common/Types.h"
#include "cfr/hardware/GpuInfo.h"
#include "cfr/transfer/P2PProbe.h"
#include "cfr/transfer/StagingBufferPool.h"
#include "cfr/transfer/TransferTypes.h"
#include "cfr/transfer/VulkanContext.h"

namespace cfr {

class BasicVramManager;

// Asynchronous Vulkan-based inter-GPU and GPU<->SystemRAM Transfer Engine.
// Uses StagingBufferPool (HOST_VISIBLE | HOST_COHERENT, HOST_CACHED for readback) and VkFence sync.
// Supports both 2-GPU (GPU 0 <-> Staging <-> GPU 1) and 1-GPU (GPU 0 <-> System RAM) cleanly.
class TransferEngine {
public:
    TransferEngine();
    ~TransferEngine();

    TransferEngine(const TransferEngine&) = delete;
    TransferEngine& operator=(const TransferEngine&) = delete;

    bool initialize(const std::vector<GpuInfo>& hardwareGpus);
    void shutdown();

    bool isInitialized() const { return initialized_.load(); }
    bool hasDualGpuVulkan() const { return vkCtx_.hasPrimary() && vkCtx_.hasSecondary(); }

    TransferEngineStatus getStatus() const;
    P2PProbeResult getP2PResult() const;

    // Submits an asynchronous transfer job executed on the dedicated worker thread with real VkFence sync.
    std::future<TransferResult> submitTransferAsync(const TransferRequest& request);

    // Executes a real transfer synchronously (helper used by benchmark & tests).
    TransferResult executeTransferSync(const TransferRequest& request);

    // Migrates a resource from Phase 2 BasicVramManager through the real TransferEngine:
    // transitions resource -> Migrating -> real Vulkan Staging + VkFence copy -> targetResidency.
    std::future<TransferResult> migrateCatalogResourceAsync(
        BasicVramManager& vramManager,
        ResourceId resourceId,
        ResidencyState targetState);

    // Records measured live bandwidth/latency (e.g. from benchmark) so telemetry reflects real performance.
    void recordMeasuredMetrics(double bandwidthGBps, double syncLatencyMs);

    VulkanContext& vulkanContext() { return vkCtx_; }
    const VulkanContext& vulkanContext() const { return vkCtx_; }
    StagingBufferPool& stagingPool() { return stagingPool_; }

private:
    struct QueuedJob {
        TransferRequest request;
        BasicVramManager* vramManager = nullptr;
        std::promise<TransferResult> promise;
    };

    void workerLoop();
    TransferResult runTransferInternal(const TransferRequest& request);

    VulkanContext vkCtx_;
    StagingBufferPool stagingPool_;
    P2PProbe p2pProbe_;
    P2PProbeResult p2pResult_;

    std::atomic<bool> initialized_{false};
    std::atomic<bool> stopWorker_{false};
    std::thread workerThread_;

    mutable std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::queue<std::unique_ptr<QueuedJob>> jobQueue_;

    mutable std::mutex metricsMutex_;
    uint64_t nextRequestId_ = 1;
    uint64_t activeTransfers_ = 0;
    uint64_t completedTransfers_ = 0;
    uint64_t failedTransfers_ = 0;
    uint64_t totalBytesTransferred_ = 0;
    double lastBandwidthGBps_ = 0.0;
    double lastSyncLatencyMs_ = 0.0;
    bool hasMeasuredMetrics_ = false;
};

} // namespace cfr
