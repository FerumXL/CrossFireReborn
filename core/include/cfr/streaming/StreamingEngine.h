#pragma once

#include <cstdint>
#include <mutex>
#include <unordered_set>

#include "cfr/streaming/StreamingTypes.h"
#include "cfr/transfer/TransferEngine.h"
#include "cfr/vram/BasicVramManager.h"

namespace cfr {

// Phase 4: Adaptive Streaming & Frame Protection Engine.
// Integrates:
// 1) Adaptive Streaming (priority + LRU/LFU + TransferEngine bandwidth budget)
// 2) Frame Protection (strict lock on current & recent active frame resources)
// 3) Hysteresis (split high/low pressure watermarks + cooldown to prevent ping-pong)
// 4) Dynamic VRAM Headroom (expands on allocation spikes, contracts when stable)
// 5) Mip Fallback (demotes high mips while preserving safe base mip levels, streams back when calm)
class StreamingEngine {
public:
    StreamingEngine() = default;
    ~StreamingEngine() = default;

    void setHysteresisConfig(const HysteresisConfig& cfg);
    HysteresisConfig getHysteresisConfig() const;

    // Frame Protection lifecycle hooks
    void beginFrame(uint64_t frameIndex);
    void pinResourceForFrame(ResourceId id);
    void endFrame();

    // Checks if a resource is protected from eviction/demotion during active frame rendering.
    bool isFrameProtected(const ResourceDescriptor& desc, uint64_t currentFrame) const;

    // Attempts to demote heavy top mips of a texture while keeping safe base mips resident.
    // Returns false if blocked by Frame Protection or ineligible.
    bool demoteToMipFallback(BasicVramManager& vram, ResourceId id, uint64_t currentFrame);

    // Attempts to stream top mips back in (respects Hysteresis cooldown unless forced).
    bool promoteFromMipFallback(
        BasicVramManager& vram,
        TransferEngine* transfer,
        ResourceId id,
        uint64_t currentFrame,
        bool ignoreHysteresis = false);

    // Runs one adaptive streaming & dynamic headroom pass.
    StreamingMetrics tick(
        BasicVramManager& vram,
        TransferEngine* transfer,
        uint64_t currentFrame);

    StreamingMetrics getMetrics() const;

private:
    void updateDynamicHeadroomLocked(const VramManagerSummary& sum);
    uint64_t computeTransferBudgetPerFrameLocked(const TransferEngine* transfer) const;

    mutable std::mutex mutex_;
    HysteresisConfig hysteresis_{};
    DynamicHeadroomState headroom_{};
    StreamingMetrics metrics_{};

    // Frame protection state
    uint64_t activeFrameIndex_ = 0;
    bool inFrame_ = false;
    std::unordered_set<ResourceId> pinnedFrameResources_;

    // Hysteresis & headroom tracking
    uint64_t prevPrimaryUsageBytes_ = 0;
    bool hasPrevUsage_ = false;
    bool evictionZoneActive_ = false;
    uint32_t lowPressureStreak_ = 0;
};

} // namespace cfr
