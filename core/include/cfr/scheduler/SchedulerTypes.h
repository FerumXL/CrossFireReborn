#pragma once

#include <cstdint>
#include <string>

namespace cfr {

enum class SchedulerStrategy {
    Auto = 0,
    AdaptiveAfr = 1,
    ClassicAfr1to1 = 2,
    CapacityMode = 3,
    HybridAfrCompute = 4,
    VramAssist = 5,
    ComputeAssist = 6,
    SingleGpu = 7
};

inline std::string toString(SchedulerStrategy s) {
    switch (s) {
        case SchedulerStrategy::Auto: return "Auto";
        case SchedulerStrategy::AdaptiveAfr: return "AdaptiveAfr";
        case SchedulerStrategy::ClassicAfr1to1: return "ClassicAfr1to1";
        case SchedulerStrategy::CapacityMode: return "CapacityMode";
        case SchedulerStrategy::HybridAfrCompute: return "HybridAfrCompute";
        case SchedulerStrategy::VramAssist: return "VramAssist";
        case SchedulerStrategy::ComputeAssist: return "ComputeAssist";
        case SchedulerStrategy::SingleGpu: return "SingleGpu";
        default: return "Auto";
    }
}

inline std::string toDisplayString(SchedulerStrategy s) {
    switch (s) {
        case SchedulerStrategy::Auto: return "Авто (Адаптивный)";
        case SchedulerStrategy::AdaptiveAfr: return "Adaptive AFR";
        case SchedulerStrategy::ClassicAfr1to1: return "Classic AFR (1:1)";
        case SchedulerStrategy::CapacityMode: return "Capacity Mode";
        case SchedulerStrategy::HybridAfrCompute: return "Hybrid (AFR + Compute)";
        case SchedulerStrategy::VramAssist: return "VRAM Assist";
        case SchedulerStrategy::ComputeAssist: return "Compute Assist";
        case SchedulerStrategy::SingleGpu: return "Single GPU";
        default: return "Single GPU";
    }
}

inline SchedulerStrategy parseSchedulerStrategy(const std::string& s) {
    if (s == "AdaptiveAfr" || s.find("Adaptive AFR") != std::string::npos) return SchedulerStrategy::AdaptiveAfr;
    if (s == "ClassicAfr1to1" || s.find("Classic AFR") != std::string::npos) return SchedulerStrategy::ClassicAfr1to1;
    if (s == "CapacityMode" || s.find("Capacity") != std::string::npos) return SchedulerStrategy::CapacityMode;
    if (s == "HybridAfrCompute" || s.find("Hybrid") != std::string::npos) return SchedulerStrategy::HybridAfrCompute;
    if (s == "VramAssist" || s.find("VRAM Assist") != std::string::npos) return SchedulerStrategy::VramAssist;
    if (s == "ComputeAssist" || s.find("Compute Assist") != std::string::npos) return SchedulerStrategy::ComputeAssist;
    if (s == "SingleGpu" || s.find("Single") != std::string::npos) return SchedulerStrategy::SingleGpu;
    return SchedulerStrategy::Auto;
}

enum class TemporalDependencyPolicy {
    Independent = 0,     // No cross-frame history dependency (AFR safe)
    DualHistory = 1,     // Separate temporal history buffers maintained on GPU 0 and GPU 1
    StrictSequential = 2 // Hard cross-frame dependency (AFR forbidden -> fallback to Capacity / Single GPU)
};

inline std::string toString(TemporalDependencyPolicy p) {
    switch (p) {
        case TemporalDependencyPolicy::Independent: return "Independent";
        case TemporalDependencyPolicy::DualHistory: return "DualHistory";
        case TemporalDependencyPolicy::StrictSequential: return "StrictSequential";
        default: return "Independent";
    }
}

struct PressureVector {
    double computePressure = 0.0;  // 0.0 .. 1.0+ (GPU 0 load + frameTime vs target budget)
    double vramPressure = 0.0;     // 0.0 .. 1.0+ (GPU 0 local VRAM pool usage + headroom)
    double transferPressure = 0.0; // 0.0 .. 1.0+ (bus bandwidth, staging queue & sync latency)
};

struct TotalTaskCost {
    double prepareCostMs = 0.0;
    double transferCostMs = 0.0;
    double syncCostMs = 0.0;
    double executeCostMs = 0.0;
    double readbackCostMs = 0.0;

    double totalMs() const {
        return prepareCostMs + transferCostMs + syncCostMs + executeCostMs + readbackCostMs;
    }
};

enum class AfrRatio {
    Disabled = 0,
    Ratio1to1 = 1, // 1 frame GPU 0, 1 frame GPU 1
    Ratio2to1 = 2, // 2 frames GPU 0, 1 frame GPU 1
    Ratio3to1 = 3  // 3 frames GPU 0, 1 frame GPU 1
};

inline std::string toString(AfrRatio r) {
    switch (r) {
        case AfrRatio::Ratio1to1: return "1:1";
        case AfrRatio::Ratio2to1: return "2:1";
        case AfrRatio::Ratio3to1: return "3:1";
        default: return "N/A";
    }
}

struct SchedulerDecision {
    SchedulerStrategy requestedStrategy = SchedulerStrategy::Auto;
    SchedulerStrategy activeStrategy = SchedulerStrategy::SingleGpu;
    std::string activeStrategyDisplay = "Single GPU";
    AfrRatio afrRatio = AfrRatio::Disabled;
    std::string afrRatioLabel = "N/A";
    TemporalDependencyPolicy temporalPolicy = TemporalDependencyPolicy::Independent;

    PressureVector pressures{};
    bool secondaryAvailable = false;
    bool secondaryIsIntegrated = false;
    uint32_t totalGpuCount = 0;
    uint32_t discreteGpuCount = 0;
    uint32_t extraDiscreteAssistCount = 0;
    double gpu0EmaMs = 0.0;
    double gpu1EffectiveEmaMs = 0.0;
    double pacedPresentIntervalMs = 0.0;
    uint64_t switchCount = 0;
    // Measured trial (see ModeTrial.h): real FPS decides, not thresholds.
    std::string trialPhase = "Disabled";
    std::string trialSummary = "Проба режимов выключена (многокарточный режим экспериментальный)";
    double trialBaselineFps = 0.0;
    double trialCandidateFps = 0.0;
    double trialGainPct = 0.0;
    uint64_t trialLastAtMs = 0;
    uint64_t trialCount = 0;
    uint64_t trialRollbacks = 0;
    std::string reason = "Инициализация адаптивного планировщика";
};

} // namespace cfr
