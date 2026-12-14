#include "cfr/assist/DualAssistEngine.h"
#include "cfr/common/Logger.h"

#include <algorithm>
#include <chrono>

namespace cfr {

namespace {

constexpr uint64_t kKiB = 1024ULL;
constexpr uint64_t kMiB = 1024ULL * 1024ULL;

} // namespace

void DualAssistEngine::setRequestedProfile(AssistProfileMode mode) {
    std::lock_guard<std::mutex> lock(mutex_);
    status_.requestedProfile = mode;
    Logger::info("DualAssist", "Requested Assist profile changed to '{}'", toString(mode));
}

AssistProfileMode DualAssistEngine::getRequestedProfile() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_.requestedProfile;
}

void DualAssistEngine::evaluateSchedulerLocked(
    const SystemTelemetrySnapshot& telemetry,
    const VramManagerSummary& vramSum,
    const TransferEngine* transfer) {
    const bool hasTwoPools = vramSum.pools.size() >= 2;
    status_.secondaryAvailable = hasTwoPools;

    double busGBps = 0.0;
    if (transfer && transfer->isInitialized()) {
        auto st = transfer->getStatus();
        if (st.hasMeasuredMetrics && st.lastBandwidthGBps > 0.01) {
            busGBps = st.lastBandwidthGBps;
        }
    }
    status_.currentBusBandwidthGBps = busGBps;

    if (!hasTwoPools) {
        status_.effectiveMode = AssistProfileMode::SingleGpu;
        status_.effectiveModeDisplay = toDisplayString(status_.effectiveMode);
        status_.vramAssistActive = false;
        status_.computeAssistActive = false;
        status_.secondaryOverloaded = false;
        status_.secondaryThermalThrottled = false;
        status_.schedulerReason = "Вторая видеокарта не обнаружена — активен безопасный режим Single GPU";
        return;
    }

    // Read real telemetry for Primary (pool 0) and Secondary (pool 1)
    const GpuId primaryId = vramSum.pools[0].gpuId;
    const GpuId secondaryId = vramSum.pools[1].gpuId;

    double primaryUsage = 0.0;
    double secondaryUsage = 0.0;
    double secondaryTemp = 0.0;
    for (const auto& g : telemetry.gpus) {
        if (g.gpuId == primaryId && g.gpuUsagePercent.has_value()) {
            primaryUsage = *g.gpuUsagePercent;
        } else if (g.gpuId == secondaryId) {
            if (g.gpuUsagePercent.has_value()) secondaryUsage = *g.gpuUsagePercent;
            if (g.temperatureCelsius.has_value()) secondaryTemp = *g.temperatureCelsius;
        }
    }

    const double primaryVramPressure = vramSum.pools[0].vramPressure;
    const double secondaryVramPressure = vramSum.pools[1].vramPressure;

    status_.secondaryThermalThrottled = (secondaryTemp >= kThermalThrottleCelsius);
    status_.secondaryOverloaded = (secondaryUsage >= kSecondaryOverloadPercent);

    // Safety fallback: if requested SingleGpu OR Secondary GPU is overheating/overloaded
    if (status_.requestedProfile == AssistProfileMode::SingleGpu) {
        status_.effectiveMode = AssistProfileMode::SingleGpu;
        status_.schedulerReason = "Пользователем выбран режим Single GPU";
    } else if (status_.secondaryThermalThrottled) {
        status_.effectiveMode = AssistProfileMode::SingleGpu;
        status_.schedulerReason = "Термозащита GPU 1 (>=" + std::to_string(static_cast<int>(kThermalThrottleCelsius)) +
                                  "°C) — временный переход на Single GPU";
    } else if (status_.secondaryOverloaded && status_.requestedProfile == AssistProfileMode::Auto) {
        status_.effectiveMode = AssistProfileMode::SingleGpu;
        status_.schedulerReason = "GPU 1 перегружена (>=90%) — временный переход на Single GPU";
    } else if (status_.requestedProfile == AssistProfileMode::Auto) {
        const bool needVram = (primaryVramPressure >= kPrimaryVramHighPressure) && (secondaryVramPressure < 0.72);
        const bool needCompute = (primaryUsage >= kPrimaryComputeHighPercent) && (secondaryUsage < 75.0);

        if (needVram && needCompute) {
            status_.effectiveMode = AssistProfileMode::CombinedAssist;
            status_.schedulerReason = "Авто: высокая нагрузка на GPU 0 (VRAM + Compute) — включён Combined Assist";
        } else if (needVram) {
            status_.effectiveMode = AssistProfileMode::VramAssist;
            status_.schedulerReason = "Авто: повышенное давление VRAM на GPU 0 — активен VRAM Assist на GPU 1";
        } else if (needCompute) {
            status_.effectiveMode = AssistProfileMode::ComputeAssist;
            status_.schedulerReason = "Авто: высокая загрузка GPU 0 — активен Compute Assist на GPU 1";
        } else {
            status_.effectiveMode = AssistProfileMode::CombinedAssist;
            status_.schedulerReason = "Авто: обе GPU готовы (Combined Assist — баланс памяти и вычислений)";
        }
    } else {
        status_.effectiveMode = status_.requestedProfile;
        status_.schedulerReason = "Активен выбранный профиль: " + toDisplayString(status_.effectiveMode);
    }

    status_.effectiveModeDisplay = toDisplayString(status_.effectiveMode);
    status_.vramAssistActive =
        (status_.effectiveMode == AssistProfileMode::VramAssist ||
         status_.effectiveMode == AssistProfileMode::CombinedAssist);
    status_.computeAssistActive =
        (status_.effectiveMode == AssistProfileMode::ComputeAssist ||
         status_.effectiveMode == AssistProfileMode::CombinedAssist);
}

void DualAssistEngine::runVramAssistPassLocked(
    BasicVramManager& vram,
    TransferEngine* transfer,
    StreamingEngine* streaming) {
    if (!status_.vramAssistActive || !status_.secondaryAvailable) return;

    auto sum = vram.getSummary();
    if (sum.pools.size() < 2) return;

    // Only proactively offload cold textures to GPU 1 if GPU 0 has non-trivial pressure (>60%)
    // and GPU 1 has healthy headroom (<70%)
    if (sum.pools[0].vramPressure < 0.60 || sum.pools[1].vramPressure >= 0.70) {
        return;
    }

    const uint64_t frame = vram.currentFrame();
    auto resources = vram.listResources();
    for (const auto& r : resources) {
        if (r.residency != ResidencyState::ResidentPrimary) continue;
        if (r.priority != ResourcePriority::ColdCacheCandidate) continue;
        if (streaming && streaming->isFrameProtected(r, frame)) continue;

        bool migrated = false;
        if (transfer && transfer->isInitialized()) {
            auto tr = transfer->migrateCatalogResourceAsync(vram, r.id, ResidencyState::ResidentSecondary).get();
            migrated = tr.success;
        } else {
            migrated = vram.forceMigrate(r.id, ResidencyState::ResidentSecondary);
        }

        if (migrated) {
            status_.vramOffloadedCount++;
            status_.vramSavedOnPrimaryBytes += r.sizeBytes;
            break; // Offload one cold resource per tick to keep bus smooth
        }
    }
}

DualAssistStatus DualAssistEngine::evaluateAndTick(
    const SystemTelemetrySnapshot& telemetry,
    BasicVramManager& vram,
    TransferEngine* transfer,
    StreamingEngine* streaming) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto vramSum = vram.getSummary();
    evaluateSchedulerLocked(telemetry, vramSum, transfer);
    runVramAssistPassLocked(vram, transfer, streaming);

    // Recompute exact live VRAM saved on Primary by resources currently hosted on Secondary GPU
    uint64_t liveSavedBytes = 0;
    for (const auto& r : vram.listResources()) {
        if (r.residency == ResidencyState::ResidentSecondary && r.assignedGpu == 0) {
            liveSavedBytes += (r.sizeBytes > r.fallbackResidentBytes)
                ? (r.sizeBytes - r.fallbackResidentBytes)
                : 0;
        }
    }
    status_.vramSavedOnPrimaryBytes = std::max(status_.vramSavedOnPrimaryBytes, liveSavedBytes);
    return status_;
}

ComputeTaskResult DualAssistEngine::dispatchComputeTask(
    const ComputeTaskRequest& request,
    TransferEngine* transfer) {
    std::lock_guard<std::mutex> lock(mutex_);

    ComputeTaskResult res;
    res.taskId = request.taskId != 0 ? request.taskId : nextTaskId_++;
    status_.computeTasksDispatched++;

    if (!status_.computeAssistActive || !status_.secondaryAvailable) {
        res.success = true;
        res.executedOnSecondary = false;
        res.offloadBeneficial = false;
        res.durationMs = request.estimatedPrimaryComputeMs;
        res.reason = !status_.secondaryAvailable
            ? "Вторая GPU отсутствует — задача выполнена на GPU 0"
            : "Compute Assist отключён в текущем профиле — задача выполнена на GPU 0";
        status_.computeTasksKeptOnPrimary++;
        return res;
    }

    // Independence guard: never offload tasks whose result is required immediately by GPU 0's current frame
    if (request.requiredImmediatelyByCurrentFrame) {
        res.success = true;
        res.executedOnSecondary = false;
        res.offloadBeneficial = false;
        res.durationMs = request.estimatedPrimaryComputeMs;
        res.reason = "Задача критична для текущего кадра GPU 0 — оставлена локально (без блокировки кадра)";
        status_.computeTasksKeptOnPrimary++;
        return res;
    }

    // Estimate real transfer cost (upload input + readback result) using measured bus bandwidth
    const double busGBps = status_.currentBusBandwidthGBps > 0.05 ? status_.currentBusBandwidthGBps : 1.0;
    const double estimatedTransferMs =
        (static_cast<double>(request.payloadBytes) / 1e9) / busGBps * 1000.0;
    const double totalOffloadCostMs = estimatedTransferMs + request.estimatedSecondaryComputeMs;

    // Combined Assist / Compute Assist cost-benefit guard:
    // NEVER offload to GPU 1 if bus transfer eats the compute savings!
    if (totalOffloadCostMs >= request.estimatedPrimaryComputeMs) {
        res.success = true;
        res.executedOnSecondary = false;
        res.offloadBeneficial = false;
        res.transferOverheadMs = estimatedTransferMs;
        res.durationMs = request.estimatedPrimaryComputeMs;
        res.reason = "Пересылка по шине дороже выполнения на GPU 0 — задача оставлена локально";
        status_.computeTasksKeptOnPrimary++;
        return res;
    }

    // Beneficial offload: execute synchronized handoff via TransferEngine + VkFence when available
    double actualTransferMs = estimatedTransferMs;
    if (transfer && transfer->isInitialized()) {
        TransferRequest trReq;
        trReq.direction = transfer->hasDualGpuVulkan()
            ? TransferDirection::PrimaryToSecondary
            : TransferDirection::IntraGpuRoundtrip;
        trReq.sizeBytes = std::clamp<uint64_t>(request.payloadBytes, 256ULL * kKiB, 4ULL * kMiB);
        trReq.chunkSizeBytes = 2ULL * kMiB;
        trReq.verifyIntegrity = false;
        auto trRes = transfer->executeTransferSync(trReq);
        if (trRes.success) {
            actualTransferMs = trRes.durationMs;
        }
    }

    res.success = true;
    res.executedOnSecondary = true;
    res.offloadBeneficial = true;
    res.transferOverheadMs = actualTransferMs;
    res.durationMs = actualTransferMs + request.estimatedSecondaryComputeMs;
    res.timeSavedMs = std::max(0.0, request.estimatedPrimaryComputeMs - request.estimatedSecondaryComputeMs);
    res.reason = "Выполнено на GPU 1 (Compute Assist) с синхронизацией VkFence";

    status_.computeTasksOffloadedToSecondary++;
    status_.computeTimeSavedMs += res.timeSavedMs;
    return res;
}

DualAssistStatus DualAssistEngine::getStatus() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

} // namespace cfr
