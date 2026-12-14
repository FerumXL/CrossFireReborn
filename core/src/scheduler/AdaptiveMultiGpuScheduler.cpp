#include "cfr/scheduler/AdaptiveMultiGpuScheduler.h"
#include "cfr/common/Logger.h"

#include <algorithm>
#include <cstdlib>

namespace cfr {

AdaptiveMultiGpuScheduler::AdaptiveMultiGpuScheduler() {
    const char* env = std::getenv("CFR_EXPERIMENTAL_MULTI_GPU");
    experimentalMultiGpu_ = env && env[0] == '1';
}

void AdaptiveMultiGpuScheduler::setExperimentalMultiGpu(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    experimentalMultiGpu_ = enabled;
}

bool AdaptiveMultiGpuScheduler::experimentalMultiGpu() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return experimentalMultiGpu_;
}

void AdaptiveMultiGpuScheduler::setRequestedStrategy(SchedulerStrategy strategy) {
    std::lock_guard<std::mutex> lock(mutex_);
    requestedStrategy_ = strategy;
    pendingStreak_ = 0;
    Logger::info("AdaptiveScheduler", "Requested strategy set to '{}'", toString(strategy));
}

SchedulerStrategy AdaptiveMultiGpuScheduler::getRequestedStrategy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return requestedStrategy_;
}

void AdaptiveMultiGpuScheduler::setTemporalPolicy(TemporalDependencyPolicy policy) {
    std::lock_guard<std::mutex> lock(mutex_);
    temporalPolicy_ = policy;
}

TemporalDependencyPolicy AdaptiveMultiGpuScheduler::getTemporalPolicy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return temporalPolicy_;
}

bool AdaptiveMultiGpuScheduler::shouldOffloadTask(
    double primaryCostMs,
    const TotalTaskCost& secondaryCost,
    double transferPressure) const {
    if (transferPressure >= 0.85) {
        return false;
    }
    return secondaryCost.totalMs() < primaryCostMs;
}

MultiGpuRoleSelection AdaptiveMultiGpuScheduler::selectOptimalGpuRoles(
    const std::vector<GpuInfo>& gpus,
    std::optional<GpuId> manualPrimary,
    std::optional<GpuId> manualSecondary) {
    MultiGpuRoleSelection sel{};
    if (gpus.empty()) return sel;

    const size_t limit = std::min<size_t>(gpus.size(), kMaxSupportedGpus);
    sel.totalGpuCount = static_cast<uint32_t>(limit);

    std::vector<const GpuInfo*> discreteList;
    std::vector<const GpuInfo*> integratedList;
    auto findById = [&](GpuId id) -> const GpuInfo* {
        for (size_t i = 0; i < limit; ++i) {
            if (gpus[i].id == id) return &gpus[i];
        }
        return nullptr;
    };

    for (size_t i = 0; i < limit; ++i) {
        if (gpus[i].isSoftwareAdapter) continue;
        if (gpus[i].isIntegrated) {
            integratedList.push_back(&gpus[i]);
        } else {
            discreteList.push_back(&gpus[i]);
        }
    }

    // Sort discrete GPUs by dedicated VRAM descending (strongest discrete GPU first)
    std::sort(discreteList.begin(), discreteList.end(), [](const GpuInfo* a, const GpuInfo* b) {
        return a->dedicatedVramBytes > b->dedicatedVramBytes;
    });
    sel.discreteGpuCount = static_cast<uint32_t>(discreteList.size());

    // 1) Primary GPU: manual override if valid, otherwise strongest Discrete GPU (fallback to iGPU)
    const GpuInfo* primary = nullptr;
    if (manualPrimary.has_value()) {
        primary = findById(*manualPrimary);
    }
    if (!primary) {
        if (!discreteList.empty()) primary = discreteList[0];
        else if (!integratedList.empty()) primary = integratedList[0];
        else primary = &gpus[0];
    }
    sel.primaryGpuId = primary->id;

    // 2) Secondary GPU: manual override if valid and != primary, otherwise next Discrete GPU first,
    //    and ONLY fall back to Integrated GPU if there is no second Discrete GPU!
    const GpuInfo* secondary = nullptr;
    if (manualSecondary.has_value() && *manualSecondary != sel.primaryGpuId) {
        secondary = findById(*manualSecondary);
    }
    if (!secondary) {
        for (const auto* d : discreteList) {
            if (d->id != sel.primaryGpuId) {
                secondary = d;
                break;
            }
        }
    }
    if (!secondary) {
        for (const auto* ig : integratedList) {
            if (ig->id != sel.primaryGpuId) {
                secondary = ig;
                break;
            }
        }
    }

    if (secondary) {
        sel.secondaryGpuId = secondary->id;
        sel.secondaryIsIntegrated = secondary->isIntegrated;
    }

    // 3) Track 3rd & 4th Discrete GPUs as extra Capacity / Compute Assist pools
    for (const auto* d : discreteList) {
        if (d->id != sel.primaryGpuId && (!sel.secondaryGpuId.has_value() || d->id != *sel.secondaryGpuId)) {
            sel.extraDiscreteAssistGpuIds.push_back(d->id);
        }
    }
    return sel;
}

void AdaptiveMultiGpuScheduler::updateTopologyInfo(const std::vector<GpuInfo>& gpus) {
    auto sel = selectOptimalGpuRoles(gpus);
    std::lock_guard<std::mutex> lock(mutex_);
    secondaryIsIntegratedHint_ = sel.secondaryIsIntegrated;
    totalGpuCount_ = sel.totalGpuCount;
    discreteGpuCount_ = sel.discreteGpuCount;
    extraDiscreteAssistCount_ = static_cast<uint32_t>(sel.extraDiscreteAssistGpuIds.size());
}

SchedulerStrategy AdaptiveMultiGpuScheduler::chooseAutoCandidateLocked(
    const PressureVector& p,
    bool secondaryAvailable,
    bool secondaryIsIntegrated,
    std::string& outReason) const {
    if (!secondaryAvailable) {
        outReason = "Вторая видеокарта недоступна — режим Single GPU";
        return SchedulerStrategy::SingleGpu;
    }

    // Smart iGPU guard: when Secondary GPU is Integrated (Shared RAM, e.g. Intel HD 630),
    // Auto mode NEVER enables AFR — only Capacity Mode under high VRAM pressure or Single GPU for max FPS!
    if (secondaryIsIntegrated) {
        if (p.vramPressure >= 0.72) {
            outReason = "Авто (iGPU): высокое давление VRAM — Capacity Mode (разгрузка в Shared-пул, без AFR)";
            return SchedulerStrategy::CapacityMode;
        }
        outReason = "Авто (iGPU): встройка исключена из AFR для максимального FPS — Single GPU";
        return SchedulerStrategy::SingleGpu;
    }

    const bool afrAllowed = (temporalPolicy_ != TemporalDependencyPolicy::StrictSequential);

    // 1) High VRAM pressure takes priority -> Capacity Mode (VRAM + Compute Assist)
    if (p.vramPressure >= 0.72) {
        outReason = "Авто: высокое давление VRAM — выбран Capacity Mode (разделение пулов + Mip Fallback)";
        return SchedulerStrategy::CapacityMode;
    }

    // 2) Excessive transfer pressure -> keep hot frame path on GPU 0 (Capacity or Single GPU)
    if (p.transferPressure >= 0.85) {
        if (p.vramPressure >= 0.55) {
            outReason = "Авто: высокая стоимость шины PCIe — выбран Capacity Mode (без AFR)";
            return SchedulerStrategy::CapacityMode;
        }
        outReason = "Авто: обмен по шине слишком дорог для горячего пути — Single GPU";
        return SchedulerStrategy::SingleGpu;
    }

    // 3) High compute pressure + acceptable transfer pressure -> Adaptive AFR (if temporal policy allows!)
    if (p.computePressure >= 0.65 && p.transferPressure < 0.70) {
        if (!afrAllowed) {
            outReason = "Авто: StrictSequential запрещает AFR — выбран Capacity Mode";
            return SchedulerStrategy::CapacityMode;
        }
        if (p.vramPressure >= 0.50) {
            outReason = "Авто: высокая compute-нагрузка + средняя VRAM — Hybrid (AFR + Compute)";
            return SchedulerStrategy::HybridAfrCompute;
        }
        outReason = "Авто: высокая вычислительная нагрузка + приемлемая шина — Adaptive AFR";
        return SchedulerStrategy::AdaptiveAfr;
    }

    // 4) Moderate compute + acceptable transfer -> Hybrid
    if (p.computePressure >= 0.45 && p.transferPressure < 0.65 && afrAllowed) {
        outReason = "Авто: асимметричная нагрузка — Hybrid (AFR + Compute Assist)";
        return SchedulerStrategy::HybridAfrCompute;
    }

    // 5) Light scene -> Single GPU (don't waste bus bandwidth on trivial frames)
    outReason = "Авто: лёгкая нагрузка — локальный Single GPU (без лишних пересылок)";
    return SchedulerStrategy::SingleGpu;
}

SchedulerDecision AdaptiveMultiGpuScheduler::finalizeDecisionLocked(
    SchedulerStrategy active,
    const PressureVector& p,
    bool secondaryAvailable,
    bool secondaryIsIntegrated,
    const std::string& reasonIn) {
    // Honest publication: without experimental multi-GPU the layer renders on GPU 0 only,
    // so never advertise AFR / Capacity / Hybrid as "active".
    std::string reason = reasonIn;
    if (!experimentalMultiGpu_ && active != SchedulerStrategy::SingleGpu) {
        reason = "Single GPU: многокарточный режим экспериментальный и выключен (планировщик выбрал бы: " +
                 toDisplayString(active) + ")";
        active = SchedulerStrategy::SingleGpu;
    }
    SchedulerDecision dec;
    dec.requestedStrategy = requestedStrategy_;
    dec.activeStrategy = active;
    dec.temporalPolicy = temporalPolicy_;
    dec.pressures = p;
    dec.secondaryAvailable = secondaryAvailable;
    dec.secondaryIsIntegrated = secondaryIsIntegrated;
    dec.totalGpuCount = totalGpuCount_;
    dec.discreteGpuCount = discreteGpuCount_;
    dec.extraDiscreteAssistCount = extraDiscreteAssistCount_;
    dec.gpu0EmaMs = pacer_.gpu0EmaMs();
    dec.gpu1EffectiveEmaMs = pacer_.gpu1EffectiveEmaMs();
    dec.pacedPresentIntervalMs = pacer_.pacedPresentIntervalMs();
    dec.switchCount = switchCount_;
    {
        const TrialStatus ts = trial_.status();
        dec.trialPhase = toString(ts.phase);
        dec.trialSummary = ts.summary;
        dec.trialBaselineFps = ts.baselineAvgFps;
        dec.trialCandidateFps = ts.candidateAvgFps;
        dec.trialGainPct = ts.gainPct;
        dec.trialLastAtMs = ts.lastTrialAtMs;
        dec.trialCount = ts.trialCount;
        dec.trialRollbacks = ts.rollbackCount;
    }
    dec.reason = reason;

    if (active == SchedulerStrategy::ClassicAfr1to1) {
        dec.afrRatio = AfrRatio::Ratio1to1;
    } else if (active == SchedulerStrategy::AdaptiveAfr || active == SchedulerStrategy::HybridAfrCompute) {
        dec.afrRatio = pacer_.computeOptimalRatio();
    } else {
        dec.afrRatio = AfrRatio::Disabled;
    }
    dec.afrRatioLabel = toString(dec.afrRatio);

    std::string baseName = toDisplayString(active);
    if (dec.afrRatio != AfrRatio::Disabled && active != SchedulerStrategy::ClassicAfr1to1) {
        baseName += " (" + dec.afrRatioLabel + ")";
    }

    if (requestedStrategy_ == SchedulerStrategy::Auto) {
        dec.activeStrategyDisplay = "Авто → " + baseName;
    } else {
        dec.activeStrategyDisplay = baseName;
    }

    lastDecision_ = dec;
    return dec;
}

SchedulerDecision AdaptiveMultiGpuScheduler::evaluateWithPressures(
    const PressureVector& pressures,
    bool secondaryAvailable,
    bool secondaryIsIntegrated) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (requestedStrategy_ != SchedulerStrategy::Auto) {
        SchedulerStrategy target = secondaryAvailable ? requestedStrategy_ : SchedulerStrategy::SingleGpu;
        std::string reason;
        if (!secondaryAvailable) {
            reason = "Вторая видеокарта отсутствует — безопасный откат в Single GPU";
        } else if (temporalPolicy_ == TemporalDependencyPolicy::StrictSequential &&
                   (target == SchedulerStrategy::AdaptiveAfr ||
                    target == SchedulerStrategy::ClassicAfr1to1 ||
                    target == SchedulerStrategy::HybridAfrCompute)) {
            target = SchedulerStrategy::CapacityMode;
            reason = "StrictSequential запрещает AFR — автоматический откат в Capacity Mode";
        } else {
            reason = "Ручной режим пользователя: " + toDisplayString(target);
        }

        if (initialized_ && target != activeStrategy_) {
            switchCount_++;
        }
        activeStrategy_ = target;
        initialized_ = true;
        return finalizeDecisionLocked(activeStrategy_, pressures, secondaryAvailable, secondaryIsIntegrated, reason);
    }

    // Measured trial: with experimental multi-GPU on and a second GPU present, real FPS decides (no guessed thresholds).
    lastSecondaryAvailable_ = secondaryAvailable;
    trial_.setEnabled(experimentalMultiGpu_ && secondaryAvailable && haveFpsFeedback_);
    if (trial_.enabled()) {
        const TrialStatus ts = trial_.status();
        SchedulerStrategy target = ts.requestedMode;
        if (temporalPolicy_ == TemporalDependencyPolicy::StrictSequential &&
            (target == SchedulerStrategy::AdaptiveAfr || target == SchedulerStrategy::ClassicAfr1to1 ||
             target == SchedulerStrategy::HybridAfrCompute)) {
            target = SchedulerStrategy::SingleGpu;
        }
        if (initialized_ && target != activeStrategy_) switchCount_++;
        activeStrategy_ = target;
        initialized_ = true;
        return finalizeDecisionLocked(activeStrategy_, pressures, secondaryAvailable, secondaryIsIntegrated, ts.summary);
    }

    // Auto mode with switching hysteresis (prevents per-frame mode flapping!)
    std::string candidateReason;
    SchedulerStrategy candidate = chooseAutoCandidateLocked(pressures, secondaryAvailable, secondaryIsIntegrated, candidateReason);

    if (!initialized_) {
        activeStrategy_ = candidate;
        pendingCandidate_ = candidate;
        pendingStreak_ = 0;
        initialized_ = true;
        return finalizeDecisionLocked(activeStrategy_, pressures, secondaryAvailable, secondaryIsIntegrated, candidateReason);
    }

    if (candidate == activeStrategy_) {
        pendingCandidate_ = candidate;
        pendingStreak_ = 0;
        return finalizeDecisionLocked(activeStrategy_, pressures, secondaryAvailable, secondaryIsIntegrated, candidateReason);
    }

    // Candidate differs from active -> accumulate hysteresis streak
    if (candidate == pendingCandidate_) {
        pendingStreak_++;
    } else {
        pendingCandidate_ = candidate;
        pendingStreak_ = 1;
    }

    if (pendingStreak_ >= kMinSwitchHoldTicks) {
        activeStrategy_ = candidate;
        pendingStreak_ = 0;
        switchCount_++;
        Logger::info("AdaptiveScheduler", "Auto switched strategy -> '{}' ({})", toString(activeStrategy_), candidateReason);
        return finalizeDecisionLocked(activeStrategy_, pressures, secondaryAvailable, secondaryIsIntegrated, candidateReason);
    }

    // Hold current strategy during hysteresis window
    std::string holdReason = lastDecision_.reason + " [гистерезис " +
                             std::to_string(pendingStreak_) + "/" +
                             std::to_string(kMinSwitchHoldTicks) + "]";
    return finalizeDecisionLocked(activeStrategy_, pressures, secondaryAvailable, secondaryIsIntegrated, holdReason);
}

void AdaptiveMultiGpuScheduler::observeGameFps(uint64_t nowMs, double avgFps, double low1Fps) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (avgFps > 0.5) haveFpsFeedback_ = true;
    trial_.setEnabled(experimentalMultiGpu_ && lastSecondaryAvailable_ && haveFpsFeedback_);
    trial_.onFpsSample(nowMs, avgFps, low1Fps);
}

void AdaptiveMultiGpuScheduler::requestTrial() {
    std::lock_guard<std::mutex> lock(mutex_);
    trial_.requestRetrial();
}

TrialStatus AdaptiveMultiGpuScheduler::getTrialStatus() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return trial_.status();
}

void AdaptiveMultiGpuScheduler::setTrialConfig(const TrialConfig& cfg) {
    std::lock_guard<std::mutex> lock(mutex_);
    trial_.setConfig(cfg);
}

SchedulerDecision AdaptiveMultiGpuScheduler::evaluate(
    const SystemTelemetrySnapshot& telemetry,
    const VramManagerSummary& vramSum,
    const TransferEngineStatus* transferStatus,
    const FrameMetrics* renderMetrics) {
    const bool hasSecond = vramSum.pools.size() >= 2;
    PressureVector p{};

    // 1) Compute Pressure: max(GPU 0 utilization, frameTime / 16.67ms)
    double gpu0Usage = 0.0;
    if (!vramSum.pools.empty()) {
        GpuId pid = vramSum.pools[0].gpuId;
        for (const auto& g : telemetry.gpus) {
            if (g.gpuId == pid && g.gpuUsagePercent.has_value()) {
                gpu0Usage = *g.gpuUsagePercent / 100.0;
                break;
            }
        }
    }
    double frameTimeRatio = 0.0;
    if (renderMetrics && renderMetrics->running && renderMetrics->frameTimeMs > 0.0) {
        frameTimeRatio = renderMetrics->frameTimeMs / kTargetFrameBudgetMs;
        pacer_.recordGpu0FrameMs(renderMetrics->gpu0RenderMs > 0.0 ? renderMetrics->gpu0RenderMs : renderMetrics->frameTimeMs);
        if (renderMetrics->gpu1RenderMs > 0.0) {
            pacer_.recordGpu1FrameMs(renderMetrics->gpu1RenderMs, renderMetrics->transferAndComposeMs, 0.0);
        }
    }
    p.computePressure = std::clamp(std::max(gpu0Usage, frameTimeRatio), 0.0, 1.5);

    // 2) VRAM Pressure: directly from GPU 0 independent pool
    p.vramPressure = vramSum.pools.empty() ? 0.0 : std::clamp(vramSum.pools[0].vramPressure, 0.0, 1.5);

    // 3) Transfer Pressure: from real TransferEngine bandwidth, sync latency & queue depth
    if (transferStatus && transferStatus->initialized) {
        double bwGBps = transferStatus->hasMeasuredMetrics ? transferStatus->lastBandwidthGBps : 1.0;
        // <= 0.3 GB/s -> very high pressure (~0.88); 3.0 GB/s (PCIe x4) -> ~0.35; >= 6.0 GB/s -> ~0.15
        double bwFactor = std::clamp(1.0 - (bwGBps / 4.5), 0.12, 0.92);
        double latFactor = std::clamp(transferStatus->lastSyncLatencyMs / 20.0, 0.0, 1.0);
        double qFactor = std::clamp(static_cast<double>(transferStatus->queuedTransfers) * 0.15, 0.0, 0.5);
        p.transferPressure = std::clamp(bwFactor * 0.70 + latFactor * 0.25 + qFactor, 0.0, 1.2);
    } else {
        p.transferPressure = 1.0;
    }

    bool secIsIntegrated = secondaryIsIntegratedHint_;
    if (hasSecond && !secIsIntegrated) {
        constexpr uint64_t k512MiB = 512ULL * 1024ULL * 1024ULL;
        if (vramSum.pools[1].dedicatedTotalBytes < k512MiB) {
            secIsIntegrated = true;
        }
    }

    return evaluateWithPressures(p, hasSecond, secIsIntegrated);
}

SchedulerDecision AdaptiveMultiGpuScheduler::getLastDecision() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return lastDecision_;
}

} // namespace cfr
