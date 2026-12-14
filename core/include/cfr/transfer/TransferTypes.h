#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "cfr/common/Types.h"
#include "cfr/vram/ResourceTypes.h"

namespace cfr {

enum class TransferRoute {
    Unavailable = 0,
    SystemRamStaging = 1,
    PeerToPeer = 2
};

inline std::string toString(TransferRoute r) {
    switch (r) {
        case TransferRoute::SystemRamStaging: return "System RAM Staging";
        case TransferRoute::PeerToPeer: return "PCIe P2P";
        default: return "Unavailable";
    }
}

enum class TransferDirection {
    GpuToSystemRam = 0,
    SystemRamToGpu = 1,
    PrimaryToSecondary = 2,
    SecondaryToPrimary = 3,
    IntraGpuRoundtrip = 4
};

inline std::string toString(TransferDirection d) {
    switch (d) {
        case TransferDirection::GpuToSystemRam: return "GPU -> System RAM";
        case TransferDirection::SystemRamToGpu: return "System RAM -> GPU";
        case TransferDirection::PrimaryToSecondary: return "GPU 0 -> Staging -> GPU 1";
        case TransferDirection::SecondaryToPrimary: return "GPU 1 -> Staging -> GPU 0";
        case TransferDirection::IntraGpuRoundtrip: return "GPU 0 -> Staging -> GPU 0";
        default: return "Unknown";
    }
}

struct P2PProbeResult {
    bool vulkanAvailable = false;
    bool p2pSupported = false;
    uint32_t deviceGroupCount = 0;
    uint32_t maxPeerDevicesInGroup = 0;
    bool peerCopySrcSupported = false;
    bool peerCopyDstSupported = false;
    std::string statusLabel = "P2P Unavailable (Fallback: System RAM Staging)";
    std::string reason = "Проверка не выполнялась";
    std::string gpuPairDescription;
};

struct TransferRequest {
    uint64_t requestId = 0;
    ResourceId resourceId = kInvalidResourceId;
    TransferDirection direction = TransferDirection::GpuToSystemRam;
    uint64_t sizeBytes = 0;
    uint64_t chunkSizeBytes = 8ULL * 1024ULL * 1024ULL; // 8 MiB default chunk
    ResidencyState targetResidency = ResidencyState::EvictedToSystemRam;
    bool verifyIntegrity = false;
};

struct TransferResult {
    uint64_t requestId = 0;
    bool success = false;
    bool integrityVerified = false;
    uint64_t bytesTransferred = 0;
    double durationMs = 0.0;
    double fenceWaitMs = 0.0;
    double bandwidthGBps = 0.0;
    TransferRoute routeUsed = TransferRoute::SystemRamStaging;
    std::string errorMessage;
};

struct TransferBenchmarkRow {
    uint32_t sizeMb = 0;
    double readbackGBps = 0.0;
    double uploadGBps = 0.0;
    double roundtripGBps = 0.0;
    double avgLatencyMs = 0.0;
    double p95LatencyMs = 0.0;
    std::string routeLabel;
    bool verified = false;
};

struct TransferBenchmarkReport {
    bool running = false;
    bool completed = false;
    int progressPercent = 0;
    bool hasDualGpu = false;
    std::string primaryGpuName;
    std::string secondaryGpuName;
    std::string routeUsed = "System RAM Staging";
    double peakBandwidthGBps = 0.0;
    double avgLatencyMs = 0.0;
    double p95LatencyMs = 0.0;
    std::string userVerdict;
    std::string errorMessage;
    std::vector<TransferBenchmarkRow> rows;
};

struct TransferEngineStatus {
    bool initialized = false;
    bool hasPrimaryDevice = false;
    bool hasSecondaryDevice = false;
    TransferRoute activeRoute = TransferRoute::Unavailable;
    std::string routeDisplay = "Недоступно";
    std::string primaryQueueType = "Н/Д";
    std::string secondaryQueueType = "Н/Д";
    P2PProbeResult p2p;

    uint64_t activeTransfers = 0;
    uint64_t queuedTransfers = 0;
    uint64_t completedTransfers = 0;
    uint64_t failedTransfers = 0;
    uint64_t totalBytesTransferred = 0;

    double lastBandwidthGBps = 0.0;
    double lastSyncLatencyMs = 0.0;
    bool hasMeasuredMetrics = false;

    uint32_t stagingBuffersAllocated = 0;
    uint64_t stagingBytesAllocated = 0;
};

} // namespace cfr
