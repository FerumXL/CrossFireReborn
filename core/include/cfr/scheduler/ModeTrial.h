#pragma once

#include <cstdint>
#include <string>

#include "cfr/scheduler/SchedulerTypes.h"

namespace cfr {

// Decides between Single GPU and a multi-GPU candidate mode by measuring the real game instead of guessing:
//   Single (baseline window) -> candidate (window) -> compare average FPS and 1% Low -> keep the winner.
// The candidate is adopted only if it gains at least `minGainPct` average FPS AND its 1% Low does not drop by more than
// `max1PctLowLossPct`. After adoption a watchdog rolls back to Single GPU if FPS falls clearly below the baseline.
// A new trial starts when the load changes a lot (scene change) or after `retrialIntervalMs`, never more often than
// `minHoldMs` (hysteresis). All time comes from the caller, so the logic is deterministic and unit testable.
struct TrialConfig {
    uint32_t warmupMs = 1500;           // ignore samples right after a mode switch
    uint32_t windowMs = 5000;           // measurement window per mode
    uint32_t minSamples = 8;
    double minGainPct = 10.0;
    double max1PctLowLossPct = 10.0;
    double rollbackLossPct = 5.0;       // below baseline by this much after adoption -> roll back
    uint32_t rollbackWindowMs = 4000;
    double sceneChangePct = 30.0;       // sustained change of average FPS that triggers a new trial
    uint32_t sceneChangeHoldMs = 3000;
    uint32_t retrialIntervalMs = 120000;
    uint32_t minHoldMs = 30000;         // minimum time between two trials
};

enum class TrialPhase {
    Disabled = 0,
    Idle,
    BaselineWarmup,
    BaselineMeasure,
    CandidateWarmup,
    CandidateMeasure,
    Decided
};

inline std::string toString(TrialPhase p) {
    switch (p) {
        case TrialPhase::Disabled: return "Disabled";
        case TrialPhase::Idle: return "Idle";
        case TrialPhase::BaselineWarmup: return "BaselineWarmup";
        case TrialPhase::BaselineMeasure: return "BaselineMeasure";
        case TrialPhase::CandidateWarmup: return "CandidateWarmup";
        case TrialPhase::CandidateMeasure: return "CandidateMeasure";
        case TrialPhase::Decided: return "Decided";
    }
    return "Idle";
}

struct TrialStatus {
    TrialPhase phase = TrialPhase::Disabled;
    SchedulerStrategy requestedMode = SchedulerStrategy::SingleGpu; // what the layer should run right now
    SchedulerStrategy chosenMode = SchedulerStrategy::SingleGpu;    // result of the last completed trial
    SchedulerStrategy candidateMode = SchedulerStrategy::AdaptiveAfr;
    double baselineAvgFps = 0, baselineLow1Fps = 0;
    double candidateAvgFps = 0, candidateLow1Fps = 0;
    double gainPct = 0;
    uint64_t lastTrialAtMs = 0;   // when the last trial finished (caller's clock), 0 = never
    uint64_t trialCount = 0;
    uint64_t rollbackCount = 0;
    std::string summary = "Проба режимов выключена: многокарточный режим экспериментальный или второй карты нет";
    // human readable: what was chosen and from which measured numbers
};

class ModeTrialController {
public:
    explicit ModeTrialController(const TrialConfig& cfg = TrialConfig{}) : cfg_(cfg) {}

    void setConfig(const TrialConfig& cfg) { cfg_ = cfg; }
    void setCandidate(SchedulerStrategy cand) { st_.candidateMode = cand; }

    // Disabled: always Single GPU, no trials (no second GPU, or experimental multi-GPU is off).
    void setEnabled(bool enabled);
    bool enabled() const { return enabled_; }

    // Forces a fresh trial at the next sample (e.g. another game started).
    void requestRetrial();

    // Feed one FPS observation (rolling average and 1% Low reported by the layer). nowMs is any monotonic clock.
    // avgFps <= 0 means "no game / no frames": the current window is restarted.
    void onFpsSample(uint64_t nowMs, double avgFps, double low1Fps);

    TrialStatus status() const { return st_; }
    SchedulerStrategy requestedMode() const { return st_.requestedMode; }

private:
    struct Window {
        double sumAvg = 0, sumLow1 = 0;
        uint32_t n = 0;
        void reset() { *this = Window{}; }
        void add(double a, double l) { sumAvg += a; sumLow1 += l; ++n; }
        double avg() const { return n ? sumAvg / n : 0; }
        double low1() const { return n ? sumLow1 / n : 0; }
    };

    void startTrial(uint64_t nowMs);
    void enter(TrialPhase p, uint64_t nowMs, SchedulerStrategy mode);
    void decide(uint64_t nowMs);

    TrialConfig cfg_;
    TrialStatus st_;
    bool enabled_ = false;
    bool retrialRequested_ = false;
    uint64_t phaseStartMs_ = 0;
    Window win_;
    Window watch_;                 // rolling observations after adoption
    uint64_t watchStartMs_ = 0;
    uint64_t sceneChangeSinceMs_ = 0;
    double referenceAvgFps_ = 0;   // FPS level the decision was made at
};

} // namespace cfr
