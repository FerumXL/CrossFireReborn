#pragma once

#include <cstdint>
#include <string>

namespace cfr {

struct HysteresisConfig {
    double highWatermarkPressure = 0.74;  // Preventive Mip Fallback above 74% (before hard 78% eviction)
    double lowWatermarkPressure = 0.58;   // Only stream back in below 58%
    uint64_t minCooldownFrames = 16;      // Per-resource anti-ping-pong cooldown
    uint32_t stableFramesRequired = 3;    // Consecutive low-pressure frames before promoting back
};

struct DynamicHeadroomState {
    double minHeadroomRatio = 0.08;       // 8% when stable
    double baseHeadroomRatio = 0.10;      // 10% baseline
    double maxHeadroomRatio = 0.22;       // 22% during sharp allocation spikes
    double currentHeadroomRatio = 0.10;
    uint64_t currentHeadroomBytes = 0;
    bool spikeDetected = false;
};

struct StreamingMetrics {
    uint32_t activeStreams = 0;
    uint64_t completedStreamIns = 0;
    uint64_t completedMipDemotions = 0;
    uint64_t frameProtectionBlocks = 0;
    uint64_t hysteresisSuppressions = 0;
    uint32_t activeMipFallbackResources = 0;

    uint64_t dynamicHeadroomBytes = 0;
    double dynamicHeadroomPercent = 10.0;
    bool headroomSpikeActive = false;

    double highWatermarkPercent = 78.0;
    double lowWatermarkPercent = 62.0;
    std::string hysteresisState = "Норма (ожидание)";
    uint64_t transferBudgetBytesPerFrame = 4ULL * 1024ULL * 1024ULL;
    uint64_t lastTickFrame = 0;
};

} // namespace cfr
