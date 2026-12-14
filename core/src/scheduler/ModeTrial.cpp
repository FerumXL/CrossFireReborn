#include "cfr/scheduler/ModeTrial.h"

#include <cmath>
#include <cstdio>

namespace cfr {

namespace {
std::string fmt1(double v) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.1f", v);
    return b;
}
} // namespace

void ModeTrialController::setEnabled(bool enabled) {
    if (enabled == enabled_) return;
    enabled_ = enabled;
    win_.reset();
    watch_.reset();
    if (!enabled) {
        st_.phase = TrialPhase::Disabled;
        st_.requestedMode = SchedulerStrategy::SingleGpu;
        st_.chosenMode = SchedulerStrategy::SingleGpu;
        st_.summary = "Проба режимов выключена: Single GPU";
    } else {
        st_.phase = TrialPhase::Idle;
        st_.requestedMode = SchedulerStrategy::SingleGpu;
        st_.summary = "Ожидание игры для пробы режимов";
    }
}

void ModeTrialController::requestRetrial() {
    retrialRequested_ = true;
}

void ModeTrialController::enter(TrialPhase p, uint64_t nowMs, SchedulerStrategy mode) {
    st_.phase = p;
    st_.requestedMode = mode;
    phaseStartMs_ = nowMs;
    win_.reset();
}

void ModeTrialController::startTrial(uint64_t nowMs) {
    retrialRequested_ = false;
    st_.baselineAvgFps = st_.baselineLow1Fps = 0;
    st_.candidateAvgFps = st_.candidateLow1Fps = 0;
    st_.gainPct = 0;
    enter(TrialPhase::BaselineWarmup, nowMs, SchedulerStrategy::SingleGpu);
    st_.summary = "Проба: замер базового режима Single GPU";
}

void ModeTrialController::decide(uint64_t nowMs) {
    st_.trialCount++;
    st_.lastTrialAtMs = nowMs;
    st_.gainPct = st_.baselineAvgFps > 0 ? (st_.candidateAvgFps - st_.baselineAvgFps) / st_.baselineAvgFps * 100.0 : 0.0;
    const double lowLossPct = st_.baselineLow1Fps > 0
        ? (st_.baselineLow1Fps - st_.candidateLow1Fps) / st_.baselineLow1Fps * 100.0 : 0.0;
    const std::string cand = toDisplayString(st_.candidateMode);
    const std::string nums = "Single " + fmt1(st_.baselineAvgFps) + " FPS (1% " + fmt1(st_.baselineLow1Fps) + ") против " +
                             cand + " " + fmt1(st_.candidateAvgFps) + " FPS (1% " + fmt1(st_.candidateLow1Fps) + ")";

    if (st_.gainPct >= cfg_.minGainPct && lowLossPct <= cfg_.max1PctLowLossPct) {
        st_.chosenMode = st_.candidateMode;
        st_.summary = "Выбран " + cand + ": прирост " + fmt1(st_.gainPct) + "% (" + nums + ")";
    } else {
        st_.chosenMode = SchedulerStrategy::SingleGpu;
        std::string why = st_.gainPct < cfg_.minGainPct
            ? "прирост " + fmt1(st_.gainPct) + "% меньше порога " + fmt1(cfg_.minGainPct) + "%"
            : "1% Low просел на " + fmt1(lowLossPct) + "%";
        st_.summary = "Остался Single GPU: " + why + " (" + nums + ")";
    }
    st_.phase = TrialPhase::Decided;
    st_.requestedMode = st_.chosenMode;
    phaseStartMs_ = nowMs;
    referenceAvgFps_ = (st_.chosenMode == SchedulerStrategy::SingleGpu) ? st_.baselineAvgFps : st_.candidateAvgFps;
    watch_.reset();
    watchStartMs_ = nowMs;
    sceneChangeSinceMs_ = 0;
    win_.reset();
}

void ModeTrialController::onFpsSample(uint64_t nowMs, double avgFps, double low1Fps) {
    if (!enabled_) return;

    if (avgFps <= 0.5) {                    // no game / no frames: restart whatever window is running
        win_.reset();
        watch_.reset();
        if (st_.phase != TrialPhase::Idle && st_.phase != TrialPhase::Decided) {
            // an unfinished trial is meaningless without frames: begin again when the game is back
            st_.phase = TrialPhase::Idle;
            st_.requestedMode = SchedulerStrategy::SingleGpu;
            st_.summary = "Ожидание кадров игры для пробы режимов";
        }
        return;
    }

    switch (st_.phase) {
        case TrialPhase::Disabled:
            return;
        case TrialPhase::Idle:
            startTrial(nowMs);
            return;
        case TrialPhase::BaselineWarmup:
            if (nowMs - phaseStartMs_ >= cfg_.warmupMs) enter(TrialPhase::BaselineMeasure, nowMs, SchedulerStrategy::SingleGpu);
            return;
        case TrialPhase::BaselineMeasure:
            win_.add(avgFps, low1Fps);
            if (nowMs - phaseStartMs_ >= cfg_.windowMs && win_.n >= cfg_.minSamples) {
                st_.baselineAvgFps = win_.avg();
                st_.baselineLow1Fps = win_.low1();
                enter(TrialPhase::CandidateWarmup, nowMs, st_.candidateMode);
                st_.summary = "Проба: замер режима " + toDisplayString(st_.candidateMode);
            }
            return;
        case TrialPhase::CandidateWarmup:
            if (nowMs - phaseStartMs_ >= cfg_.warmupMs) enter(TrialPhase::CandidateMeasure, nowMs, st_.candidateMode);
            return;
        case TrialPhase::CandidateMeasure:
            win_.add(avgFps, low1Fps);
            if (nowMs - phaseStartMs_ >= cfg_.windowMs && win_.n >= cfg_.minSamples) {
                st_.candidateAvgFps = win_.avg();
                st_.candidateLow1Fps = win_.low1();
                decide(nowMs);
            }
            return;
        case TrialPhase::Decided: {
            watch_.add(avgFps, low1Fps);
            const uint64_t watched = nowMs - watchStartMs_;

            // 1) Roll back an adopted mode that does not hold up in practice.
            if (st_.chosenMode != SchedulerStrategy::SingleGpu && watched >= cfg_.rollbackWindowMs && watch_.n >= cfg_.minSamples) {
                if (watch_.avg() < st_.baselineAvgFps * (1.0 - cfg_.rollbackLossPct / 100.0)) {
                    st_.rollbackCount++;
                    st_.summary = "Откат в Single GPU: " + toDisplayString(st_.chosenMode) + " дал " + fmt1(watch_.avg()) +
                                  " FPS при базовых " + fmt1(st_.baselineAvgFps);
                    st_.chosenMode = SchedulerStrategy::SingleGpu;
                    st_.requestedMode = SchedulerStrategy::SingleGpu;
                    referenceAvgFps_ = st_.baselineAvgFps;
                    st_.lastTrialAtMs = nowMs;
                    watch_.reset();
                    watchStartMs_ = nowMs;
                    return;
                }
                // healthy: keep looking at a fresh window
                if (watched >= 2 * cfg_.rollbackWindowMs) { watch_.reset(); watchStartMs_ = nowMs; }
            }

            // 2) New trial after a clear change of load, an explicit request, or the periodic interval (with hold time).
            const bool holdOver = (nowMs - phaseStartMs_) >= cfg_.minHoldMs;
            bool sceneChanged = false;
            if (referenceAvgFps_ > 0 && std::fabs(avgFps - referenceAvgFps_) / referenceAvgFps_ * 100.0 >= cfg_.sceneChangePct) {
                if (sceneChangeSinceMs_ == 0) sceneChangeSinceMs_ = nowMs;
                sceneChanged = (nowMs - sceneChangeSinceMs_) >= cfg_.sceneChangeHoldMs;
            } else {
                sceneChangeSinceMs_ = 0;
            }
            const bool periodic = (nowMs - phaseStartMs_) >= cfg_.retrialIntervalMs;
            if (holdOver && (sceneChanged || retrialRequested_ || periodic)) startTrial(nowMs);
            return;
        }
    }
}

} // namespace cfr
