#include "cfr/transfer/TransferEngine.h"
#include "cfr/common/Logger.h"
#include "cfr/vram/BasicVramManager.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <vector>

namespace cfr {

namespace {

constexpr uint64_t kMiB = 1024ULL * 1024ULL;
constexpr uint64_t kMaxSimulatedMigrationBytes = 32ULL * kMiB; // Cap real DMA test payload for catalog migration

uint8_t patternByte(uint64_t offset) {
    return static_cast<uint8_t>((offset * 31ULL + 0xA5ULL) & 0xFFULL);
}

void fillPattern(uint8_t* dst, uint64_t baseOffset, uint64_t len) {
    // Fast word-friendly fill for integrity checks
    for (uint64_t i = 0; i < len; ++i) {
        dst[i] = patternByte(baseOffset + i);
    }
}

bool verifyPattern(const uint8_t* src, uint64_t baseOffset, uint64_t len) {
    for (uint64_t i = 0; i < len; ++i) {
        if (src[i] != patternByte(baseOffset + i)) {
            return false;
        }
    }
    return true;
}

} // namespace

TransferEngine::TransferEngine()
    : stagingPool_(vkCtx_) {}

TransferEngine::~TransferEngine() {
    shutdown();
}

bool TransferEngine::initialize(const std::vector<GpuInfo>& hardwareGpus) {
    shutdown();

    if (!vkCtx_.initialize(hardwareGpus)) {
        p2pResult_.vulkanAvailable = false;
        p2pResult_.p2pSupported = false;
        p2pResult_.statusLabel = "P2P Unavailable (Vulkan не инициализирован)";
        p2pResult_.reason = vkCtx_.lastError();
        Logger::warn("TransferEngine", "VulkanContext failed to initialize: {}", vkCtx_.lastError());
        return false;
    }

    p2pResult_ = p2pProbe_.probe(vkCtx_);
    stopWorker_.store(false);
    initialized_.store(true);

    workerThread_ = std::thread(&TransferEngine::workerLoop, this);

    Logger::info("TransferEngine", "Initialized successfully. Route='{}', PrimaryQueue='{}', SecondaryQueue='{}'",
        p2pResult_.p2pSupported ? "PCIe P2P (with Staging fallback)" : "System RAM Staging",
        vkCtx_.hasPrimary() ? vkCtx_.primaryDevice()->queueTypeName : "N/A",
        vkCtx_.hasSecondary() ? vkCtx_.secondaryDevice()->queueTypeName : "N/A");

    // Perform a lightweight 1 MiB calibration transfer so live telemetry has real baseline metrics immediately
    TransferRequest calReq;
    calReq.direction = hasDualGpuVulkan()
        ? TransferDirection::PrimaryToSecondary
        : TransferDirection::GpuToSystemRam;
    calReq.sizeBytes = 1ULL * kMiB;
    calReq.chunkSizeBytes = 1ULL * kMiB;
    calReq.verifyIntegrity = true;
    auto calRes = executeTransferSync(calReq);
    if (calRes.success) {
        Logger::info("TransferEngine", "Initial 1 MB calibration transfer OK: {:.2f} GB/s, fence={:.2f} ms (verified={})",
            calRes.bandwidthGBps, calRes.fenceWaitMs, calRes.integrityVerified);
    }

    return true;
}

void TransferEngine::shutdown() {
    if (workerThread_.joinable()) {
        stopWorker_.store(true);
        queueCv_.notify_all();
        workerThread_.join();
    }

    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        while (!jobQueue_.empty()) {
            auto job = std::move(jobQueue_.front());
            jobQueue_.pop();
            TransferResult cancelled;
            cancelled.requestId = job->request.requestId;
            cancelled.success = false;
            cancelled.errorMessage = "TransferEngine остановлен";
            job->promise.set_value(cancelled);
        }
    }

    stagingPool_.destroyAll();
    vkCtx_.shutdown();
    initialized_.store(false);
}

TransferEngineStatus TransferEngine::getStatus() const {
    TransferEngineStatus st;
    st.initialized = initialized_.load();
    st.hasPrimaryDevice = vkCtx_.hasPrimary();
    st.hasSecondaryDevice = vkCtx_.hasSecondary();
    st.p2p = p2pResult_;

    if (!st.initialized) {
        st.activeRoute = TransferRoute::Unavailable;
        st.routeDisplay = "Недоступно";
    } else if (p2pResult_.p2pSupported) {
        st.activeRoute = TransferRoute::PeerToPeer;
        st.routeDisplay = "PCIe P2P (Vulkan Device Group)";
    } else {
        st.activeRoute = TransferRoute::SystemRamStaging;
        st.routeDisplay = st.hasSecondaryDevice
            ? "Async Staging Pipeline (ОЗУ)"
            : "Single-GPU Staging (GPU ↔ ОЗУ)";
    }

    st.primaryQueueType = vkCtx_.hasPrimary() ? vkCtx_.primaryDevice()->queueTypeName : "Н/Д";
    st.secondaryQueueType = vkCtx_.hasSecondary() ? vkCtx_.secondaryDevice()->queueTypeName : "Н/Д";

    {
        std::lock_guard<std::mutex> qlock(queueMutex_);
        st.queuedTransfers = jobQueue_.size();
    }
    {
        std::lock_guard<std::mutex> mlock(metricsMutex_);
        st.activeTransfers = activeTransfers_;
        st.completedTransfers = completedTransfers_;
        st.failedTransfers = failedTransfers_;
        st.totalBytesTransferred = totalBytesTransferred_;
        st.lastBandwidthGBps = lastBandwidthGBps_;
        st.lastSyncLatencyMs = lastSyncLatencyMs_;
        st.hasMeasuredMetrics = hasMeasuredMetrics_;
    }

    st.stagingBuffersAllocated = stagingPool_.allocatedCount();
    st.stagingBytesAllocated = stagingPool_.allocatedBytes();
    return st;
}

P2PProbeResult TransferEngine::getP2PResult() const {
    return p2pResult_;
}

std::future<TransferResult> TransferEngine::submitTransferAsync(const TransferRequest& request) {
    auto job = std::make_unique<QueuedJob>();
    job->request = request;
    {
        std::lock_guard<std::mutex> lock(metricsMutex_);
        if (job->request.requestId == 0) {
            job->request.requestId = nextRequestId_++;
        }
    }
    auto fut = job->promise.get_future();

    if (!initialized_.load()) {
        TransferResult fail;
        fail.requestId = job->request.requestId;
        fail.success = false;
        fail.errorMessage = "TransferEngine не инициализирован";
        job->promise.set_value(fail);
        return fut;
    }

    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        jobQueue_.push(std::move(job));
    }
    queueCv_.notify_one();
    return fut;
}

TransferResult TransferEngine::executeTransferSync(const TransferRequest& request) {
    auto fut = submitTransferAsync(request);
    return fut.get();
}

std::future<TransferResult> TransferEngine::migrateCatalogResourceAsync(
    BasicVramManager& vramManager,
    ResourceId resourceId,
    ResidencyState targetState) {
    auto resOpt = vramManager.findResource(resourceId);
    if (!resOpt.has_value()) {
        std::promise<TransferResult> p;
        TransferResult fail;
        fail.success = false;
        fail.errorMessage = "Ресурс не найден в ResourceCatalog";
        p.set_value(fail);
        return p.get_future();
    }

    const auto& desc = *resOpt;
    TransferRequest req;
    req.resourceId = resourceId;
    req.targetResidency = targetState;
    req.sizeBytes = std::clamp<uint64_t>(desc.sizeBytes, 256ULL * 1024ULL, kMaxSimulatedMigrationBytes);
    req.chunkSizeBytes = 8ULL * kMiB;
    req.verifyIntegrity = false;

    if (targetState == ResidencyState::ResidentSecondary) {
        req.direction = hasDualGpuVulkan()
            ? TransferDirection::PrimaryToSecondary
            : TransferDirection::GpuToSystemRam;
    } else if (targetState == ResidencyState::ResidentPrimary) {
        req.direction = (desc.residency == ResidencyState::ResidentSecondary && hasDualGpuVulkan())
            ? TransferDirection::SecondaryToPrimary
            : TransferDirection::SystemRamToGpu;
    } else {
        req.direction = TransferDirection::GpuToSystemRam;
    }

    // Mark resource as Migrating BEFORE transfer starts (visible to UI & ResidencyManager)
    vramManager.setResourceMigrating(resourceId);

    auto job = std::make_unique<QueuedJob>();
    job->request = req;
    job->vramManager = &vramManager;
    {
        std::lock_guard<std::mutex> lock(metricsMutex_);
        job->request.requestId = nextRequestId_++;
    }
    auto fut = job->promise.get_future();

    if (!initialized_.load()) {
        // Fallback: complete residency transition even if Vulkan is unavailable
        vramManager.forceMigrate(resourceId, targetState);
        TransferResult fallbackRes;
        fallbackRes.requestId = job->request.requestId;
        fallbackRes.success = true;
        fallbackRes.routeUsed = TransferRoute::Unavailable;
        fallbackRes.errorMessage = "Vulkan недоступен — выполнено логическое обновление состояния";
        job->promise.set_value(fallbackRes);
        return fut;
    }

    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        jobQueue_.push(std::move(job));
    }
    queueCv_.notify_one();
    return fut;
}

void TransferEngine::recordMeasuredMetrics(double bandwidthGBps, double syncLatencyMs) {
    std::lock_guard<std::mutex> lock(metricsMutex_);
    if (bandwidthGBps > 0.0) {
        lastBandwidthGBps_ = bandwidthGBps;
    }
    if (syncLatencyMs > 0.0) {
        lastSyncLatencyMs_ = syncLatencyMs;
    }
    hasMeasuredMetrics_ = true;
}

void TransferEngine::workerLoop() {
    while (!stopWorker_.load()) {
        std::unique_ptr<QueuedJob> job;
        {
            std::unique_lock<std::mutex> lock(queueMutex_);
            queueCv_.wait(lock, [&]() {
                return stopWorker_.load() || !jobQueue_.empty();
            });
            if (stopWorker_.load() && jobQueue_.empty()) break;
            if (!jobQueue_.empty()) {
                job = std::move(jobQueue_.front());
                jobQueue_.pop();
            }
        }

        if (!job) continue;

        {
            std::lock_guard<std::mutex> lock(metricsMutex_);
            activeTransfers_++;
        }

        TransferResult result = runTransferInternal(job->request);

        // If tied to a Phase 2 ResourceCatalog migration, finalize ResidencyState ONLY after VkFence completed!
        if (job->vramManager && job->request.resourceId != kInvalidResourceId) {
            if (result.success) {
                job->vramManager->forceMigrate(job->request.resourceId, job->request.targetResidency);
            } else {
                // Safe fallback to System RAM on failure
                job->vramManager->forceEvict(job->request.resourceId);
            }
        }

        {
            std::lock_guard<std::mutex> lock(metricsMutex_);
            if (activeTransfers_ > 0) activeTransfers_--;
            if (result.success) {
                completedTransfers_++;
                totalBytesTransferred_ += result.bytesTransferred;
                if (result.bandwidthGBps > 0.0) lastBandwidthGBps_ = result.bandwidthGBps;
                if (result.fenceWaitMs > 0.0) lastSyncLatencyMs_ = result.fenceWaitMs;
                hasMeasuredMetrics_ = true;
            } else {
                failedTransfers_++;
            }
        }

        job->promise.set_value(result);
    }
}

TransferResult TransferEngine::runTransferInternal(const TransferRequest& request) {
    TransferResult res;
    res.requestId = request.requestId;
    res.routeUsed = TransferRoute::SystemRamStaging;

    if (!initialized_.load() || !vkCtx_.hasPrimary()) {
        res.success = false;
        res.errorMessage = "Primary Vulkan GPU недоступен";
        return res;
    }

    const uint64_t totalBytes = std::max<uint64_t>(request.sizeBytes, 4096ULL);
    const uint64_t chunkBytes = std::clamp<uint64_t>(
        request.chunkSizeBytes > 0 ? request.chunkSizeBytes : (8ULL * kMiB),
        256ULL * 1024ULL,
        std::min<uint64_t>(totalBytes, 16ULL * kMiB));

    int srcSlot = 0;
    int dstSlot = 0;
    bool twoGpus = false;
    bool isUploadOnly = (request.direction == TransferDirection::SystemRamToGpu);
    bool isReadbackOnly = (request.direction == TransferDirection::GpuToSystemRam);

    if (request.direction == TransferDirection::PrimaryToSecondary && vkCtx_.hasSecondary()) {
        srcSlot = 0;
        dstSlot = 1;
        twoGpus = true;
    } else if (request.direction == TransferDirection::SecondaryToPrimary && vkCtx_.hasSecondary()) {
        srcSlot = 1;
        dstSlot = 0;
        twoGpus = true;
    } else if (request.direction == TransferDirection::IntraGpuRoundtrip) {
        srcSlot = 0;
        dstSlot = 0;
        twoGpus = true; // GPU 0 -> Staging -> GPU 0 full roundtrip
    }

    // Fast path: if Vulkan Linked Device Group (CrossFire / LDA) P2P is active for cross-GPU copy,
    // execute direct VRAM-to-VRAM vkCmdCopyBuffer with zero CPU staging; fall back to Staging on any error.
    if (twoGpus && srcSlot != dstSlot && vkCtx_.hasPeerDeviceGroup()) {
        double p2pDurationMs = 0.0;
        double p2pFenceMs = 0.0;
        bool p2pVerified = false;
        std::string p2pErr;
        if (vkCtx_.executePeerGroupCopySync(
                static_cast<uint32_t>(srcSlot),
                static_cast<uint32_t>(dstSlot),
                totalBytes,
                request.verifyIntegrity,
                p2pDurationMs,
                p2pFenceMs,
                p2pVerified,
                p2pErr)) {
            res.success = true;
            res.integrityVerified = p2pVerified;
            res.bytesTransferred = totalBytes;
            res.durationMs = std::max(p2pDurationMs, 0.001);
            res.fenceWaitMs = p2pFenceMs;
            res.bandwidthGBps = (static_cast<double>(totalBytes) / 1e9) / (res.durationMs / 1000.0);
            res.routeUsed = TransferRoute::PeerToPeer;
            return res;
        }
        Logger::warn("TransferEngine", "Linked Device Group P2P copy failed ({}), falling back to System RAM Staging", p2pErr);
    }

    auto* srcGpu = vkCtx_.deviceBySlot(srcSlot);
    auto* dstGpu = vkCtx_.deviceBySlot(dstSlot);
    if (!srcGpu || !dstGpu) {
        res.success = false;
        res.errorMessage = "Целевой Vulkan адаптер недоступен";
        return res;
    }

    const VkBufferUsageFlags devUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    VulkanBufferAllocation srcDevBuf{};
    VulkanBufferAllocation dstDevBuf{};

    auto cleanupDeviceBuffers = [&]() {
        if (srcDevBuf.buffer != VK_NULL_HANDLE) vkCtx_.freeBuffer(*srcGpu, srcDevBuf);
        if (dstDevBuf.buffer != VK_NULL_HANDLE) vkCtx_.freeBuffer(*dstGpu, dstDevBuf);
    };

    // Allocate DEVICE_LOCAL buffers on participating GPUs
    if (!isUploadOnly) {
        if (!vkCtx_.allocateBuffer(*srcGpu, totalBytes, devUsage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false, srcDevBuf)) {
            res.errorMessage = "Не удалось выделить DEVICE_LOCAL буфер на исходной GPU";
            cleanupDeviceBuffers();
            return res;
        }
    }
    if (twoGpus || isUploadOnly) {
        if (!vkCtx_.allocateBuffer(*dstGpu, totalBytes, devUsage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false, dstDevBuf)) {
            res.errorMessage = "Не удалось выделить DEVICE_LOCAL буфер на целевой GPU";
            cleanupDeviceBuffers();
            return res;
        }
    }

    // Acquire reusable staging buffers from StagingBufferPool
    PooledStagingBuffer* srcStaging = !isUploadOnly ? stagingPool_.acquire(srcSlot, chunkBytes, /*isReadback=*/true) : nullptr;
    PooledStagingBuffer* dstStaging = (twoGpus || isUploadOnly) ? stagingPool_.acquire(dstSlot, chunkBytes, /*isReadback=*/false) : nullptr;

    auto releaseStaging = [&]() {
        if (srcStaging) stagingPool_.release(srcStaging);
        if (dstStaging) stagingPool_.release(dstStaging);
    };

    if ((!isUploadOnly && !srcStaging) || ((twoGpus || isUploadOnly) && !dstStaging)) {
        res.errorMessage = "Не удалось получить staging-буфер из StagingBufferPool";
        releaseStaging();
        cleanupDeviceBuffers();
        return res;
    }

    std::string err;

    // Optional integrity setup: upload known byte pattern into source GPU DEVICE_LOCAL first
    if (request.verifyIntegrity && !isUploadOnly) {
        auto* initStaging = stagingPool_.acquire(srcSlot, chunkBytes, /*isReadback=*/false);
        if (!initStaging) {
            res.errorMessage = "Не удалось выделить staging-буфер для инициализации паттерна";
            releaseStaging();
            cleanupDeviceBuffers();
            return res;
        }
        double dummyFence = 0.0;
        for (uint64_t off = 0; off < totalBytes; off += chunkBytes) {
            uint64_t len = std::min(chunkBytes, totalBytes - off);
            fillPattern(static_cast<uint8_t*>(initStaging->alloc.mappedPtr), off, len);
            if (!vkCtx_.copyBufferSyncFence(*srcGpu, initStaging->alloc.buffer, 0, srcDevBuf.buffer, off, len, dummyFence, err)) {
                stagingPool_.release(initStaging);
                res.errorMessage = err;
                releaseStaging();
                cleanupDeviceBuffers();
                return res;
            }
        }
        stagingPool_.release(initStaging);
    }

    // Main timed chunked transfer loop with real VkFence synchronization
    double totalFenceWaitMs = 0.0;
    auto tStart = std::chrono::steady_clock::now();

    std::vector<uint8_t> sysRamSink;
    if (isReadbackOnly && request.verifyIntegrity) {
        sysRamSink.resize(static_cast<size_t>(totalBytes));
    }

    for (uint64_t off = 0; off < totalBytes; off += chunkBytes) {
        uint64_t len = std::min(chunkBytes, totalBytes - off);
        double fenceMs = 0.0;

        if (isUploadOnly) {
            if (request.verifyIntegrity) {
                fillPattern(static_cast<uint8_t*>(dstStaging->alloc.mappedPtr), off, len);
            }
            if (!vkCtx_.copyBufferSyncFence(*dstGpu, dstStaging->alloc.buffer, 0, dstDevBuf.buffer, off, len, fenceMs, err)) {
                res.errorMessage = err;
                releaseStaging();
                cleanupDeviceBuffers();
                return res;
            }
            totalFenceWaitMs += fenceMs;
        } else if (isReadbackOnly) {
            if (!vkCtx_.copyBufferSyncFence(*srcGpu, srcDevBuf.buffer, off, srcStaging->alloc.buffer, 0, len, fenceMs, err)) {
                res.errorMessage = err;
                releaseStaging();
                cleanupDeviceBuffers();
                return res;
            }
            totalFenceWaitMs += fenceMs;
            if (request.verifyIntegrity) {
                std::memcpy(sysRamSink.data() + off, srcStaging->alloc.mappedPtr, static_cast<size_t>(len));
            }
        } else {
            // Cross-Adapter / Roundtrip Staging Pipeline:
            // 1) Source GPU DEVICE_LOCAL -> Source Staging (System RAM) + VkFence
            if (!vkCtx_.copyBufferSyncFence(*srcGpu, srcDevBuf.buffer, off, srcStaging->alloc.buffer, 0, len, fenceMs, err)) {
                res.errorMessage = err;
                releaseStaging();
                cleanupDeviceBuffers();
                return res;
            }
            totalFenceWaitMs += fenceMs;

            // 2) Host-side staging handoff (System RAM)
            std::memcpy(dstStaging->alloc.mappedPtr, srcStaging->alloc.mappedPtr, static_cast<size_t>(len));

            // 3) Target Staging (System RAM) -> Target GPU DEVICE_LOCAL + VkFence
            double fenceMs2 = 0.0;
            if (!vkCtx_.copyBufferSyncFence(*dstGpu, dstStaging->alloc.buffer, 0, dstDevBuf.buffer, off, len, fenceMs2, err)) {
                res.errorMessage = err;
                releaseStaging();
                cleanupDeviceBuffers();
                return res;
            }
            totalFenceWaitMs += fenceMs2;
        }
    }

    auto tEnd = std::chrono::steady_clock::now();
    const double totalDurationMs = std::chrono::duration<double, std::milli>(tEnd - tStart).count();

    // Optional integrity verification: read back destination DEVICE_LOCAL and check every byte!
    bool verifiedOk = false;
    if (request.verifyIntegrity) {
        if (isReadbackOnly) {
            verifiedOk = verifyPattern(sysRamSink.data(), 0, totalBytes);
        } else {
            auto* verifyStaging = stagingPool_.acquire(dstSlot, chunkBytes, /*isReadback=*/true);
            if (verifyStaging) {
                verifiedOk = true;
                double dummyFence = 0.0;
                for (uint64_t off = 0; off < totalBytes; off += chunkBytes) {
                    uint64_t len = std::min(chunkBytes, totalBytes - off);
                    if (!vkCtx_.copyBufferSyncFence(*dstGpu, dstDevBuf.buffer, off, verifyStaging->alloc.buffer, 0, len, dummyFence, err)) {
                        verifiedOk = false;
                        break;
                    }
                    if (!verifyPattern(static_cast<const uint8_t*>(verifyStaging->alloc.mappedPtr), off, len)) {
                        verifiedOk = false;
                        break;
                    }
                }
                stagingPool_.release(verifyStaging);
            }
        }
    }

    releaseStaging();
    cleanupDeviceBuffers();

    res.success = true;
    res.integrityVerified = verifiedOk;
    res.bytesTransferred = totalBytes;
    res.durationMs = std::max(totalDurationMs, 0.001);
    res.fenceWaitMs = totalFenceWaitMs;
    // GB/s = bytes / (1e9) / (durationMs / 1000)
    res.bandwidthGBps = (static_cast<double>(totalBytes) / 1e9) / (res.durationMs / 1000.0);
    return res;
}

} // namespace cfr
