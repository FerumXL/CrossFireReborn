#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace cfr {

enum class RenderMode {
    SingleGpu = 0,
    DualAssistRender = 1,
    ClassicAfr1to1 = 2,
    AdaptiveAfr = 3,
    CapacityMode = 4
};

inline std::string toString(RenderMode m) {
    switch (m) {
        case RenderMode::DualAssistRender: return "DualAssistRender";
        case RenderMode::ClassicAfr1to1: return "ClassicAfr1to1";
        case RenderMode::AdaptiveAfr: return "AdaptiveAfr";
        case RenderMode::CapacityMode: return "CapacityMode";
        default: return "SingleGpu";
    }
}

inline RenderMode parseRenderMode(const std::string& s) {
    if (s == "ClassicAfr1to1" || s.find("Classic AFR") != std::string::npos) return RenderMode::ClassicAfr1to1;
    if (s == "AdaptiveAfr" || s.find("Adaptive AFR") != std::string::npos) return RenderMode::AdaptiveAfr;
    if (s == "CapacityMode" || s.find("Capacity") != std::string::npos) return RenderMode::CapacityMode;
    if (s == "DualAssistRender" || s.find("Dual") != std::string::npos) return RenderMode::DualAssistRender;
    return RenderMode::SingleGpu;
}

enum class Fsr1Preset {
    Off = 0,          // 100% Native
    UltraQuality = 1, // 77% (1 / 1.3)
    Quality = 2,      // 67% (1 / 1.5)
    Balanced = 3,     // 59% (1 / 1.7)
    Performance = 4   // 50% (1 / 2.0)
};

inline std::string toString(Fsr1Preset p) {
    switch (p) {
        case Fsr1Preset::UltraQuality: return "Ultra Quality";
        case Fsr1Preset::Quality: return "Quality";
        case Fsr1Preset::Balanced: return "Balanced";
        case Fsr1Preset::Performance: return "Performance";
        default: return "Off";
    }
}

inline Fsr1Preset parseFsr1Preset(const std::string& s) {
    if (s == "Ultra Quality" || s == "UltraQuality") return Fsr1Preset::UltraQuality;
    if (s == "Quality") return Fsr1Preset::Quality;
    if (s == "Balanced") return Fsr1Preset::Balanced;
    if (s == "Performance") return Fsr1Preset::Performance;
    return Fsr1Preset::Off;
}

inline double fsr1ScaleFactor(Fsr1Preset p) {
    switch (p) {
        case Fsr1Preset::UltraQuality: return 1.0 / 1.3; // ~76.9%
        case Fsr1Preset::Quality: return 1.0 / 1.5;      // ~66.7%
        case Fsr1Preset::Balanced: return 1.0 / 1.7;     // ~58.8%
        case Fsr1Preset::Performance: return 0.5;        // 50.0%
        default: return 1.0;
    }
}

struct RenderConfig {
    RenderMode mode = RenderMode::SingleGpu;
    Fsr1Preset fsrPreset = Fsr1Preset::Off;
    float rcasSharpness = 0.75f; // 0.0 (soft) .. 1.0 (sharp)
    uint32_t outputWidth = 1920;
    uint32_t outputHeight = 1080;
    uint32_t shaderIterations = 220; // Realistic heavy GPU ALU workload (~80-140 FPS at 1080p)
};

struct FrameMetrics {
    bool running = false;
    bool dualGpuActive = false;
    bool fsrEnabled = false;
    bool previewOpen = false;
    bool splitCompare = true;
    std::string activeRenderMode = "Ожидание";
    std::string fsrPresetName = "Off";

    uint32_t internalWidth = 0;
    uint32_t internalHeight = 0;
    uint32_t outputWidth = 1920;
    uint32_t outputHeight = 1080;

    double instantFps = 0.0;
    double avgFps = 0.0;
    double low1PercentFps = 0.0;
    double low01PercentFps = 0.0;
    double frameTimeMs = 0.0;

    double gpu0RenderMs = 0.0;
    double gpu1RenderMs = 0.0;
    double transferAndComposeMs = 0.0;
    double fsrMs = 0.0;

    uint64_t framesRendered = 0;
};

struct RenderBenchmarkRow {
    std::string modeName;
    std::string internalRes;
    std::string outputRes;
    double avgFps = 0.0;
    double low1PercentFps = 0.0;
    double low01PercentFps = 0.0;
    double avgFrameTimeMs = 0.0;
    double transferCostMs = 0.0;
    double fpsGainPercent = 0.0;
};

struct RenderBenchmarkReport {
    bool running = false;
    bool completed = false;
    int progressPercent = 0;
    bool hasDualGpu = false;
    std::string outputRes = "1920x1080";
    std::string summaryVerdict;
    std::string errorMessage;
    std::vector<RenderBenchmarkRow> rows;
};

} // namespace cfr
