#pragma once

#include <cstdint>
#include <mutex>

#include "cfr/assist/AssistTypes.h"
#include "cfr/monitor/GpuTelemetry.h"
#include "cfr/streaming/StreamingEngine.h"
#include "cfr/transfer/TransferEngine.h"
#include "cfr/vram/BasicVramManager.h"

namespace cfr {

// Phase 5: Dual Assist Subsystem (GpuScheduler + VRAM Assist + Compute Assist + Combined Assist).
// Coordinates GPU 0 (Primary) and GPU 1 (Secondary) across VRAM pools, TransferEngine, and StreamingEngine
// while never offloading work when bus transfer cost outweighs compute/memory savings.
class DualAssistEngine {
public:
    static constexpr double kThermalThrottleCelsius = 83.0;
    static constexpr double kSecondaryOverloadPercent = 90.0;
    static constexpr double kPrimaryComputeHighPercent = 65.0;
    static constexpr double kPrimaryVramHighPressure = 0.68;

    DualAssistEngine() = default;
    ~DualAssistEngine() = default;

    void setRequestedProfile(AssistProfileMode mode);
    AssistProfileMode getRequestedProfile() const;

    // Evaluates GpuScheduler decision (Auto / SingleGpu / VramAssist / ComputeAssist / CombinedAssist)
    // and executes one VRAM Assist pass if active.
    DualAssistStatus evaluateAndTick(
        const SystemTelemetrySnapshot& telemetry,
        BasicVramManager& vram,
        TransferEngine* transfer,
        StreamingEngine* streaming);

    // Compute Assist dispatcher: checks whether offloading a compute task to GPU 1 is net-beneficial
    // after factoring in real bus transfer overhead, and executes/synchronizes it via VkFence.
    ComputeTaskResult dispatchComputeTask(
        const ComputeTaskRequest& request,
        TransferEngine* transfer);

    DualAssistStatus getStatus() const;

private:
    void evaluateSchedulerLocked(
        const SystemTelemetrySnapshot& telemetry,
        const VramManagerSummary& vramSum,
        const TransferEngine* transfer);

    void runVramAssistPassLocked(
        BasicVramManager& vram,
        TransferEngine* transfer,
        StreamingEngine* streaming);

    mutable std::mutex mutex_;
    DualAssistStatus status_{};
    uint64_t nextTaskId_ = 1;
};

} // namespace cfr
