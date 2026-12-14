#pragma once

#include <cstdint>
#include <string>

namespace cfr {

enum class AssistProfileMode {
    Auto = 0,
    SingleGpu = 1,
    VramAssist = 2,
    ComputeAssist = 3,
    CombinedAssist = 4
};

inline std::string toString(AssistProfileMode m) {
    switch (m) {
        case AssistProfileMode::Auto: return "Auto";
        case AssistProfileMode::SingleGpu: return "SingleGpu";
        case AssistProfileMode::VramAssist: return "VramAssist";
        case AssistProfileMode::ComputeAssist: return "ComputeAssist";
        case AssistProfileMode::CombinedAssist: return "CombinedAssist";
        default: return "Auto";
    }
}

inline std::string toDisplayString(AssistProfileMode m) {
    switch (m) {
        case AssistProfileMode::Auto: return "Авто (GpuScheduler)";
        case AssistProfileMode::SingleGpu: return "Single GPU";
        case AssistProfileMode::VramAssist: return "VRAM Assist";
        case AssistProfileMode::ComputeAssist: return "Compute Assist";
        case AssistProfileMode::CombinedAssist: return "Combined Assist";
        default: return "Single GPU";
    }
}

inline AssistProfileMode parseAssistProfileMode(const std::string& s) {
    if (s == "SingleGpu" || s == "Single GPU" || s.find("Single") != std::string::npos) {
        return AssistProfileMode::SingleGpu;
    }
    if (s == "VramAssist" || s.find("VRAM Assist") != std::string::npos) {
        return AssistProfileMode::VramAssist;
    }
    if (s == "ComputeAssist" || s.find("Compute Assist") != std::string::npos) {
        return AssistProfileMode::ComputeAssist;
    }
    if (s == "CombinedAssist" || s.find("Combined Assist") != std::string::npos) {
        return AssistProfileMode::CombinedAssist;
    }
    return AssistProfileMode::Auto;
}

enum class ComputeTaskKind {
    BackgroundPostProcess = 0,
    MipGeneration = 1,
    NoiseSynthesis = 2,
    ShaderPrepass = 3
};

struct ComputeTaskRequest {
    uint64_t taskId = 0;
    std::string name;
    ComputeTaskKind kind = ComputeTaskKind::BackgroundPostProcess;
    uint64_t payloadBytes = 2ULL * 1024ULL * 1024ULL; // Input + output data size
    double estimatedPrimaryComputeMs = 4.0;
    double estimatedSecondaryComputeMs = 2.0;
    bool requiredImmediatelyByCurrentFrame = false; // If true, never stall critical path by offloading
};

struct ComputeTaskResult {
    uint64_t taskId = 0;
    bool success = false;
    bool executedOnSecondary = false;
    bool offloadBeneficial = false;
    double durationMs = 0.0;
    double transferOverheadMs = 0.0;
    double timeSavedMs = 0.0;
    std::string reason;
};

struct DualAssistStatus {
    AssistProfileMode requestedProfile = AssistProfileMode::Auto;
    AssistProfileMode effectiveMode = AssistProfileMode::SingleGpu;
    std::string effectiveModeDisplay = "Single GPU";
    std::string schedulerReason = "Ожидание инициализации";

    bool secondaryAvailable = false;
    bool secondaryOverloaded = false;
    bool secondaryThermalThrottled = false;
    bool vramAssistActive = false;
    bool computeAssistActive = false;

    uint64_t vramOffloadedCount = 0;
    uint64_t vramSavedOnPrimaryBytes = 0;
    uint64_t computeTasksDispatched = 0;
    uint64_t computeTasksOffloadedToSecondary = 0;
    uint64_t computeTasksKeptOnPrimary = 0;
    double computeTimeSavedMs = 0.0;
    double currentBusBandwidthGBps = 0.0;
};

} // namespace cfr
