#pragma once

#include <cstdint>
#include <mutex>
#include <optional>
#include <vector>

#include "cfr/hardware/GpuInfo.h"
#include "cfr/monitor/GpuTelemetry.h"
#include "cfr/render/RenderTypes.h"
#include "cfr/scheduler/FramePacer.h"
#include "cfr/scheduler/ModeTrial.h"
#include "cfr/scheduler/SchedulerTypes.h"
#include "cfr/transfer/TransferEngine.h"
#include "cfr/vram/BasicVramManager.h"

namespace cfr {

struct MultiGpuRoleSelection {
    GpuId primaryGpuId = kInvalidGpuId;
    std::optional<GpuId> secondaryGpuId;
    bool secondaryIsIntegrated = false;
    uint32_t totalGpuCount = 0;
    uint32_t discreteGpuCount = 0;
    std::vector<GpuId> extraDiscreteAssistGpuIds; // Additional discrete GPUs (3rd/4th) for Capacity/Compute Assist
};

// Extension Layer above Phases 1-6:
// Adaptive Multi-GPU Scheduler combining 3-factor PressureVector (Compute / VRAM / Transfer),
// TotalTaskCost evaluation, TemporalDependencyPolicy, switching hysteresis, and FramePacer.
class AdaptiveMultiGpuScheduler {
public:
    static constexpr double kTargetFrameBudgetMs = 16.67; // 60 FPS reference frame budget
    static constexpr uint32_t kMinSwitchHoldTicks = 4;    // Hysteresis: require 4 consecutive ticks before switching

    AdaptiveMultiGpuScheduler();
    ~AdaptiveMultiGpuScheduler() = default;

    void setRequestedStrategy(SchedulerStrategy strategy);
    SchedulerStrategy getRequestedStrategy() const;

    // Experimental multi-GPU execution (AFR / Capacity / Hybrid) is OFF by default because the Vulkan layer
    // does not execute those paths honestly yet. While OFF, the *published* decision is always Single GPU
    // (the internal recommendation is kept in the reason text). Mirrors CFR_EXPERIMENTAL_MULTI_GPU=1.
    void setExperimentalMultiGpu(bool enabled);
    bool experimentalMultiGpu() const;

    void setTemporalPolicy(TemporalDependencyPolicy policy);
    TemporalDependencyPolicy getTemporalPolicy() const;

    // Evaluates whether offloading a task to GPU 1 is net-beneficial vs keeping it on GPU 0.
    // TotalCost = Prepare + Transfer + Sync + Execute + Readback.
    bool shouldOffloadTask(
        double primaryCostMs,
        const TotalTaskCost& secondaryCost,
        double transferPressure) const;

    // Evaluates PressureVector and selects the active strategy (with hysteresis in Auto mode).
    SchedulerDecision evaluate(
        const SystemTelemetrySnapshot& telemetry,
        const VramManagerSummary& vramSum,
        const TransferEngineStatus* transferStatus,
        const FrameMetrics* renderMetrics);

    // Direct pressure evaluation helper (also convenient for deterministic unit tests).
    // When secondaryIsIntegrated == true, Auto mode NEVER selects AFR (only Single GPU or Capacity Mode).
    SchedulerDecision evaluateWithPressures(
        const PressureVector& pressures,
        bool secondaryAvailable,
        bool secondaryIsIntegrated = false);

    // Scales cleanly up to kMaxSupportedGpus (4):
    // Prioritizes Discrete GPUs over Integrated GPUs for Primary & Secondary roles,
    // while keeping iGPU visible and recording 3rd/4th discrete GPUs for Capacity/Compute Assist.
    static MultiGpuRoleSelection selectOptimalGpuRoles(
        const std::vector<GpuInfo>& gpus,
        std::optional<GpuId> manualPrimary = std::nullopt,
        std::optional<GpuId> manualSecondary = std::nullopt);

    void updateTopologyInfo(const std::vector<GpuInfo>& gpus);

    FramePacer& framePacer() { return pacer_; }
    const FramePacer& framePacer() const { return pacer_; }

    SchedulerDecision getLastDecision() const;

    // Real-game feedback (from the Vulkan layer heartbeat). In Auto mode with experimental multi-GPU enabled and a
    // second GPU present, the scheduler stops guessing from pressure thresholds and runs a measured trial instead:
    // Single GPU vs the candidate mode, keeping whichever gives real FPS (see ModeTrial.h).
    void observeGameFps(uint64_t nowMs, double avgFps, double low1Fps);
    void requestTrial();
    TrialStatus getTrialStatus() const;
    void setTrialConfig(const TrialConfig& cfg);

private:
    SchedulerStrategy chooseAutoCandidateLocked(
        const PressureVector& p,
        bool secondaryAvailable,
        bool secondaryIsIntegrated,
        std::string& outReason) const;
    SchedulerDecision finalizeDecisionLocked(
        SchedulerStrategy active,
        const PressureVector& p,
        bool secondaryAvailable,
        bool secondaryIsIntegrated,
        const std::string& reason);

    mutable std::mutex mutex_;
    FramePacer pacer_;
    SchedulerStrategy requestedStrategy_ = SchedulerStrategy::Auto;
    bool experimentalMultiGpu_ = false;
    SchedulerStrategy activeStrategy_ = SchedulerStrategy::SingleGpu;
    TemporalDependencyPolicy temporalPolicy_ = TemporalDependencyPolicy::Independent;

    SchedulerStrategy pendingCandidate_ = SchedulerStrategy::SingleGpu;
    uint32_t pendingStreak_ = 0;
    uint64_t switchCount_ = 0;
    bool initialized_ = false;
    bool secondaryIsIntegratedHint_ = false;
    uint32_t totalGpuCount_ = 0;
    uint32_t discreteGpuCount_ = 0;
    uint32_t extraDiscreteAssistCount_ = 0;
    SchedulerDecision lastDecision_{};
    ModeTrialController trial_;
    bool lastSecondaryAvailable_ = false;
    bool haveFpsFeedback_ = false; // the trial only takes over once real game FPS has been observed
};

} // namespace cfr
