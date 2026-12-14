#include "cfr/scheduler/FramePacer.h"

#include <algorithm>

namespace cfr {

void FramePacer::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    gpu0EmaMs_ = 0.0;
    gpu1EffectiveEmaMs_ = 0.0;
    hasGpu0_ = false;
    hasGpu1_ = false;
}

void FramePacer::recordGpu0FrameMs(double renderMs) {
    if (renderMs <= 0.0) return;
    std::lock_guard<std::mutex> lock(mutex_);
    gpu0EmaMs_ = hasGpu0_ ? (kEmaAlpha * renderMs + (1.0 - kEmaAlpha) * gpu0EmaMs_) : renderMs;
    hasGpu0_ = true;
}

void FramePacer::recordGpu1FrameMs(double renderMs, double transferMs, double syncMs) {
    double effective = renderMs + transferMs + syncMs;
    if (effective <= 0.0) return;
    std::lock_guard<std::mutex> lock(mutex_);
    gpu1EffectiveEmaMs_ = hasGpu1_ ? (kEmaAlpha * effective + (1.0 - kEmaAlpha) * gpu1EffectiveEmaMs_) : effective;
    hasGpu1_ = true;
}

AfrRatio FramePacer::computeOptimalRatio() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!hasGpu0_ || !hasGpu1_ || gpu0EmaMs_ <= 0.01) {
        return AfrRatio::Ratio2to1; // Safe balanced default before both GPUs report EMA
    }

    const double ratio = gpu1EffectiveEmaMs_ / gpu0EmaMs_;
    if (ratio <= 1.25) return AfrRatio::Ratio1to1;
    if (ratio <= 2.35) return AfrRatio::Ratio2to1;
    return AfrRatio::Ratio3to1;
}

int FramePacer::selectGpuForFrame(uint64_t frameIndex, SchedulerStrategy activeStrategy) const {
    if (activeStrategy == SchedulerStrategy::ClassicAfr1to1) {
        return static_cast<int>(frameIndex % 2ULL);
    }
    if (activeStrategy == SchedulerStrategy::AdaptiveAfr ||
        activeStrategy == SchedulerStrategy::HybridAfrCompute) {
        AfrRatio r = computeOptimalRatio();
        switch (r) {
            case AfrRatio::Ratio1to1:
                return static_cast<int>(frameIndex % 2ULL);
            case AfrRatio::Ratio2to1:
                return (frameIndex % 3ULL == 2ULL) ? 1 : 0; // 2 frames GPU 0, 1 frame GPU 1
            case AfrRatio::Ratio3to1:
                return (frameIndex % 4ULL == 3ULL) ? 1 : 0; // 3 frames GPU 0, 1 frame GPU 1
            default:
                return 0;
        }
    }
    return 0;
}

double FramePacer::gpu0EmaMs() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return gpu0EmaMs_;
}

double FramePacer::gpu1EffectiveEmaMs() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return gpu1EffectiveEmaMs_;
}

double FramePacer::pacedPresentIntervalMs() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!hasGpu0_) return 0.0;
    if (!hasGpu1_) return gpu0EmaMs_;

    // Smoothed target Present interval to reduce frame-to-frame microstutter between GPU 0 & GPU 1
    double ratio = (gpu0EmaMs_ > 0.01) ? (gpu1EffectiveEmaMs_ / gpu0EmaMs_) : 1.0;
    if (ratio <= 1.25) {
        return std::max(gpu0EmaMs_, gpu1EffectiveEmaMs_) * 0.55;
    }
    if (ratio <= 2.35) {
        return (gpu0EmaMs_ * 2.0 + gpu1EffectiveEmaMs_) / 3.0;
    }
    return (gpu0EmaMs_ * 3.0 + gpu1EffectiveEmaMs_) / 4.0;
}

} // namespace cfr
