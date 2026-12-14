#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "cfr/common/Types.h"

namespace cfr {

using ResourceId = uint64_t;
constexpr ResourceId kInvalidResourceId = 0;

enum class ResourceKind {
    Texture2D = 0,
    TextureCube = 1,
    RenderTarget = 2,
    VertexBuffer = 3,
    IndexBuffer = 4,
    UniformBuffer = 5,
    StorageBuffer = 6
};

enum class ResourcePriority {
    CriticalCurrentFrame = 0,
    HighActive = 1,
    Normal = 2,
    ColdCacheCandidate = 3
};

enum class ResidencyState {
    Unallocated = 0,
    ResidentPrimary = 1,
    ResidentSecondary = 2,
    MirroredBothGpus = 3,
    Migrating = 4,
    EvictedToSystemRam = 5
};

struct ResourceDescriptor {
    ResourceId id = kInvalidResourceId;
    std::string name;
    ResourceKind kind = ResourceKind::Texture2D;
    std::string format; // e.g., "BC7_UNORM", "RGBA8_UNORM"
    uint64_t sizeBytes = 0;
    uint32_t mipLevels = 1;
    uint32_t residentFallbackMipLevels = 0; // Safe minimum mip levels kept on source GPU during offload/migration
    uint64_t fallbackResidentBytes = 0;     // Size of resident fallback mips kept on primary GPU

    // Local-first assignment: which GPU executes work using this resource
    GpuId assignedGpu = kInvalidGpuId;
    bool sharedByBothGpus = false;

    ResidencyState residency = ResidencyState::Unallocated;
    ResourcePriority priority = ResourcePriority::Normal;

    uint64_t lastUsedFrame = 0;
    uint64_t lastMigratedFrame = 0;
    uint64_t usageCount = 0;
    uint64_t migrationCount = 0;
};

struct GpuMemoryPoolState {
    GpuId gpuId = kInvalidGpuId;
    std::string gpuName;
    GpuRole role = GpuRole::Unassigned;
    bool isIntegrated = false;

    uint64_t dedicatedTotalBytes = 0;
    uint64_t osAvailableBudgetBytes = 0;
    uint64_t osCurrentUsageBytes = 0;

    uint64_t trackedActiveBytes = 0;
    uint64_t trackedColdCacheBytes = 0;
    uint64_t reservedHeadroomBytes = 0;

    double vramPressure = 0.0; // 0.0 .. 1.0+
};

struct VramManagerSummary {
    std::vector<GpuMemoryPoolState> pools;
    uint64_t coldCacheTargetMaxBytes = 1024ULL * 1024ULL * 1024ULL; // Adaptive ceiling: 0 .. 1 GiB across both GPUs
    uint64_t coldCacheCurrentBytes = 0;
    uint64_t coldCacheAdaptiveBudgetBytes = 0;

    size_t totalRegisteredResources = 0;
    size_t uniqueResources = 0;
    size_t duplicatedResources = 0;
    size_t localResidentResources = 0;
    size_t evictedResources = 0;
    uint64_t totalMigrations = 0;
    uint64_t totalEvictions = 0;
    uint64_t currentFrame = 0;

    std::string placementPolicy = "Local-First (Phase 2 Active)";
};

inline const char* toString(ResourceKind k) {
    switch (k) {
        case ResourceKind::Texture2D: return "Texture2D";
        case ResourceKind::TextureCube: return "TextureCube";
        case ResourceKind::RenderTarget: return "RenderTarget";
        case ResourceKind::VertexBuffer: return "VertexBuffer";
        case ResourceKind::IndexBuffer: return "IndexBuffer";
        case ResourceKind::UniformBuffer: return "UniformBuffer";
        case ResourceKind::StorageBuffer: return "StorageBuffer";
        default: return "Unknown";
    }
}

inline const char* toString(ResourcePriority p) {
    switch (p) {
        case ResourcePriority::CriticalCurrentFrame: return "Critical";
        case ResourcePriority::HighActive: return "HighActive";
        case ResourcePriority::Normal: return "Normal";
        case ResourcePriority::ColdCacheCandidate: return "ColdCache";
        default: return "Normal";
    }
}

inline const char* toString(ResidencyState s) {
    switch (s) {
        case ResidencyState::ResidentPrimary: return "Resident (GPU 0)";
        case ResidencyState::ResidentSecondary: return "Resident (GPU 1)";
        case ResidencyState::MirroredBothGpus: return "Mirrored (GPU 0 + GPU 1)";
        case ResidencyState::Migrating: return "Migrating";
        case ResidencyState::EvictedToSystemRam: return "Evicted (System RAM)";
        default: return "Unallocated";
    }
}

} // namespace cfr
