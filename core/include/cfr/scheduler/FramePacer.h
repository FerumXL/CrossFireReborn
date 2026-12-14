#pragma once

#include <cstdint>
#include <mutex>

#include "cfr/scheduler/SchedulerTypes.h"

namespace cfr {

// EMA-based Frame Pacer for Adaptive AFR:
// Tracks smoothed GPU 0 frame time and GPU 1 effective time (render + transfer + sync),
// selects dynamic AFR cadence (1:1, 2:1, 3:1) and computes paced Present interval to reduce microstutter.
class FramePacer {
public:
    static constexpr double kEmaAlpha = 0.20;

    void reset();
    void recordGpu0FrameMs(double renderMs);
    void recordGpu1FrameMs(double renderMs, double transferMs, double syncMs);

    AfrRatio computeOptimalRatio() const;

    // Returns 0 (GPU 0) or 1 (GPU 1) for the given frameIndex under the active strategy & ratio.
    int selectGpuForFrame(uint64_t frameIndex, SchedulerStrategy activeStrategy) const;

    double gpu0EmaMs() const;
    double gpu1EffectiveEmaMs() const;
    double pacedPresentIntervalMs() const;

private:
    mutable std::mutex mutex_;
    double gpu0EmaMs_ = 0.0;
    double gpu1EffectiveEmaMs_ = 0.0;
    bool hasGpu0_ = false;
    bool hasGpu1_ = false;
};

} // namespace cfr
