#include "cfr/streaming/StreamingEngine.h"
#include "cfr/common/Logger.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace cfr {

namespace {

constexpr uint64_t kKiB = 1024ULL;
constexpr uint64_t kMiB = 1024ULL * 1024ULL;

} // namespace

void StreamingEngine::setHysteresisConfig(const HysteresisConfig& cfg) {
    std::lock_guard<std::mutex> lock(mutex_);
    hysteresis_ = cfg;
    metrics_.highWatermarkPercent = cfg.highWatermarkPressure * 100.0;
    metrics_.lowWatermarkPercent = cfg.lowWatermarkPressure * 100.0;
}

HysteresisConfig StreamingEngine::getHysteresisConfig() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return hysteresis_;
}

void StreamingEngine::beginFrame(uint64_t frameIndex) {
    std::lock_guard<std::mutex> lock(mutex_);
    activeFrameIndex_ = frameIndex;
    inFrame_ = true;
    pinnedFrameResources_.clear();
}

void StreamingEngine::pinResourceForFrame(ResourceId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    pinnedFrameResources_.insert(id);
}

void StreamingEngine::endFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    inFrame_ = false;
    pinnedFrameResources_.clear();
}

bool StreamingEngine::isFrameProtected(const ResourceDescriptor& desc, uint64_t currentFrame) const {
    if (desc.priority == ResourcePriority::CriticalCurrentFrame) {
        return true;
    }
    if (pinnedFrameResources_.count(desc.id) > 0) {
        return true;
    }
    // HighActive resources used within the current or previous 2 frames are strictly protected
    if (desc.priority == ResourcePriority::HighActive &&
        currentFrame >= desc.lastUsedFrame &&
        (currentFrame - desc.lastUsedFrame) <= 2) {
        return true;
    }
    return false;
}

bool StreamingEngine::demoteToMipFallback(BasicVramManager& vram, ResourceId id, uint64_t currentFrame) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto opt = vram.findResource(id);
    if (!opt.has_value()) return false;
    const auto& desc = *opt;

    if (isFrameProtected(desc, currentFrame)) {
        metrics_.frameProtectionBlocks++;
        return false;
    }

    // Only textures with multiple mip levels are eligible for partial mip fallback
    if ((desc.kind != ResourceKind::Texture2D && desc.kind != ResourceKind::TextureCube) ||
        desc.mipLevels <= 2) {
        return false;
    }

    // Already in mip fallback
    if (desc.residentFallbackMipLevels > 0) {
        return false;
    }

    // Hysteresis per-resource cooldown check
    if (desc.migrationCount > 0 && currentFrame >= desc.lastMigratedFrame &&
        (currentFrame - desc.lastMigratedFrame) < hysteresis_.minCooldownFrames) {
        metrics_.hysteresisSuppressions++;
        return false;
    }

    const uint32_t safeFallbackMips = std::clamp<uint32_t>(desc.mipLevels / 3, 2u, 4u);
    const uint64_t fallbackBytes = std::max<uint64_t>(64ULL * kKiB, desc.sizeBytes / 16ULL);

    if (vram.applyMipFallbackState(id, safeFallbackMips, fallbackBytes, currentFrame)) {
        metrics_.completedMipDemotions++;
        Logger::debug("StreamingEngine", "Mip Fallback demoted '{}' -> keeping {} base mips ({} KB resident)",
            desc.name, safeFallbackMips, fallbackBytes / kKiB);
        return true;
    }
    return false;
}

bool StreamingEngine::promoteFromMipFallback(
    BasicVramManager& vram,
    TransferEngine* transfer,
    ResourceId id,
    uint64_t currentFrame,
    bool ignoreHysteresis) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto opt = vram.findResource(id);
    if (!opt.has_value()) return false;
    const auto& desc = *opt;

    if (desc.residentFallbackMipLevels == 0 && desc.residency != ResidencyState::EvictedToSystemRam) {
        return false;
    }

    if (!ignoreHysteresis) {
        if (evictionZoneActive_ || lowPressureStreak_ < hysteresis_.stableFramesRequired) {
            metrics_.hysteresisSuppressions++;
            return false;
        }
        if (desc.migrationCount > 0 && currentFrame >= desc.lastMigratedFrame &&
            (currentFrame - desc.lastMigratedFrame) < hysteresis_.minCooldownFrames) {
            metrics_.hysteresisSuppressions++;
            return false;
        }
    }

    // Optional real Vulkan upload through TransferEngine for streaming back top mips
    if (transfer && transfer->isInitialized()) {
        TransferRequest req;
        req.resourceId = id;
        req.direction = TransferDirection::SystemRamToGpu;
        req.sizeBytes = std::clamp<uint64_t>(desc.sizeBytes / 4ULL, 256ULL * kKiB, 4ULL * kMiB);
        req.chunkSizeBytes = 2ULL * kMiB;
        req.verifyIntegrity = false;
        auto res = transfer->executeTransferSync(req);
        if (!res.success) {
            return false;
        }
    }

    if (vram.restoreFromMipFallback(id, currentFrame)) {
        metrics_.completedStreamIns++;
        Logger::debug("StreamingEngine", "Streamed top mips back for '{}' (full residency restored)", desc.name);
        return true;
    }
    return false;
}

void StreamingEngine::updateDynamicHeadroomLocked(const VramManagerSummary& sum) {
    if (sum.pools.empty()) return;
    const auto& primary = sum.pools[0];
    const uint64_t budget = primary.osAvailableBudgetBytes > 0
        ? primary.osAvailableBudgetBytes
        : primary.dedicatedTotalBytes;
    if (budget == 0) return;

    const uint64_t currentTotalUsage = primary.osCurrentUsageBytes + primary.trackedActiveBytes;

    if (hasPrevUsage_) {
        const int64_t delta = static_cast<int64_t>(currentTotalUsage) - static_cast<int64_t>(prevPrimaryUsageBytes_);
        const double deltaRatio = static_cast<double>(delta) / static_cast<double>(budget);

        if (deltaRatio > 0.05) {
            // Sharp allocation spike (>5% of budget in one tick): expand Dynamic Headroom quickly!
            headroom_.spikeDetected = true;
            headroom_.currentHeadroomRatio = std::min(
                headroom_.maxHeadroomRatio,
                headroom_.currentHeadroomRatio + std::max(0.04, deltaRatio * 0.5));
        } else if (std::abs(deltaRatio) < 0.015) {
            // Stable workload: smoothly contract headroom toward minHeadroomRatio (8%)
            headroom_.spikeDetected = false;
            headroom_.currentHeadroomRatio = std::max(
                headroom_.minHeadroomRatio,
                headroom_.currentHeadroomRatio - 0.01);
        } else {
            headroom_.spikeDetected = false;
        }
    }

    prevPrimaryUsageBytes_ = currentTotalUsage;
    hasPrevUsage_ = true;

    headroom_.currentHeadroomBytes = static_cast<uint64_t>(
        static_cast<double>(budget) * headroom_.currentHeadroomRatio);

    metrics_.dynamicHeadroomBytes = headroom_.currentHeadroomBytes;
    metrics_.dynamicHeadroomPercent = headroom_.currentHeadroomRatio * 100.0;
    metrics_.headroomSpikeActive = headroom_.spikeDetected;
}

uint64_t StreamingEngine::computeTransferBudgetPerFrameLocked(const TransferEngine* transfer) const {
    // Target <= 2.5 ms of bus time per frame for background streaming to protect frame pacing
    double gbps = 2.0;
    if (transfer && transfer->isInitialized()) {
        auto st = transfer->getStatus();
        if (st.hasMeasuredMetrics && st.lastBandwidthGBps > 0.05) {
            gbps = st.lastBandwidthGBps;
        }
    }
    const uint64_t bytesPer2_5Ms = static_cast<uint64_t>(gbps * 1e9 * 0.0025);
    return std::clamp<uint64_t>(bytesPer2_5Ms, 4ULL * kMiB, 16ULL * kMiB);
}

StreamingMetrics StreamingEngine::tick(
    BasicVramManager& vram,
    TransferEngine* transfer,
    uint64_t currentFrame) {
    std::lock_guard<std::mutex> lock(mutex_);
    metrics_.lastTickFrame = currentFrame;

    auto sum = vram.getSummary();
    updateDynamicHeadroomLocked(sum);
    vram.setDynamicHeadroomRatio(headroom_.currentHeadroomRatio);

    metrics_.transferBudgetBytesPerFrame = computeTransferBudgetPerFrameLocked(transfer);

    double primaryPressure = sum.pools.empty() ? 0.0 : sum.pools[0].vramPressure;

    // Evaluate Hysteresis State Machine (Split High / Low Watermarks)
    if (primaryPressure >= hysteresis_.highWatermarkPressure) {
        evictionZoneActive_ = true;
        lowPressureStreak_ = 0;
        metrics_.hysteresisState = "Высокое давление (Mip Fallback / Выгрузка)";
    } else if (primaryPressure <= hysteresis_.lowWatermarkPressure) {
        lowPressureStreak_++;
        if (lowPressureStreak_ >= hysteresis_.stableFramesRequired) {
            evictionZoneActive_ = false;
            metrics_.hysteresisState = "Норма (разрешён достриминг)";
        } else {
            metrics_.hysteresisState = "Стабилизация (гистерезис)";
        }
    } else {
        // Middle hysteresis deadband: neither evict nor promote!
        lowPressureStreak_ = 0;
        metrics_.hysteresisState = "Зона гистерезиса (удержание)";
    }

    auto resources = vram.listResources();
    uint64_t budgetRemaining = metrics_.transferBudgetBytesPerFrame;

    if (evictionZoneActive_) {
        // High pressure: demote oldest unprotected multi-mip textures to Mip Fallback
        std::sort(resources.begin(), resources.end(), [](const ResourceDescriptor& a, const ResourceDescriptor& b) {
            if (a.priority != b.priority) return static_cast<int>(a.priority) > static_cast<int>(b.priority);
            if (a.lastUsedFrame != b.lastUsedFrame) return a.lastUsedFrame < b.lastUsedFrame;
            return a.usageCount < b.usageCount;
        });

        for (const auto& r : resources) {
            if (r.residency != ResidencyState::ResidentPrimary) continue;
            if (isFrameProtected(r, currentFrame)) {
                metrics_.frameProtectionBlocks++;
                continue;
            }
            if ((r.kind == ResourceKind::Texture2D || r.kind == ResourceKind::TextureCube) &&
                r.mipLevels > 2 && r.residentFallbackMipLevels == 0) {
                if (r.migrationCount > 0 && currentFrame >= r.lastMigratedFrame &&
                    (currentFrame - r.lastMigratedFrame) < hysteresis_.minCooldownFrames) {
                    metrics_.hysteresisSuppressions++;
                    continue;
                }
                const uint32_t safeMips = std::clamp<uint32_t>(r.mipLevels / 3, 2u, 4u);
                const uint64_t fallbackBytes = std::max<uint64_t>(64ULL * kKiB, r.sizeBytes / 16ULL);
                if (vram.applyMipFallbackState(r.id, safeMips, fallbackBytes, currentFrame)) {
                    metrics_.completedMipDemotions++;
                    break; // One smooth demotion per tick to avoid frame spikes
                }
            }
        }
    } else if (!evictionZoneActive_ && lowPressureStreak_ >= hysteresis_.stableFramesRequired) {
        // Calm sustained pressure: stream back most-recently-used Mip Fallback textures within per-frame budget
        std::sort(resources.begin(), resources.end(), [](const ResourceDescriptor& a, const ResourceDescriptor& b) {
            if (a.usageCount != b.usageCount) return a.usageCount > b.usageCount;
            return a.lastUsedFrame > b.lastUsedFrame;
        });

        for (const auto& r : resources) {
            if (r.residentFallbackMipLevels == 0) continue;
            if (r.migrationCount > 0 && currentFrame >= r.lastMigratedFrame &&
                (currentFrame - r.lastMigratedFrame) < hysteresis_.minCooldownFrames) {
                metrics_.hysteresisSuppressions++;
                continue;
            }
            uint64_t streamCost = std::min<uint64_t>(r.sizeBytes / 4ULL, 4ULL * kMiB);
            if (streamCost > budgetRemaining) break;

            if (vram.restoreFromMipFallback(r.id, currentFrame)) {
                metrics_.completedStreamIns++;
                budgetRemaining = (budgetRemaining > streamCost) ? (budgetRemaining - streamCost) : 0;
            }
        }
    }

    // Re-count currently active Mip Fallback resources
    uint32_t fallbackCount = 0;
    for (const auto& r : vram.listResources()) {
        if (r.residentFallbackMipLevels > 0) fallbackCount++;
    }
    metrics_.activeMipFallbackResources = fallbackCount;
    metrics_.activeStreams = (transfer && transfer->isInitialized())
        ? static_cast<uint32_t>(transfer->getStatus().activeTransfers)
        : 0;

    return metrics_;
}

StreamingMetrics StreamingEngine::getMetrics() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return metrics_;
}

} // namespace cfr
