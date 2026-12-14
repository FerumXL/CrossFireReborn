#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "cfr/hardware/HardwareManager.h"
#include "cfr/ipc/NamedPipeServer.h"
#include "cfr/monitor/GpuMonitor.h"
#include "cfr/vram/AdaptiveColdTextureCache.h"
#include "cfr/vram/BasicVramManager.h"
#include "cfr/vram/ResidencyManager.h"
#include "cfr/vram/ResourceCatalog.h"
#include "cfr/vram/ResourcePlacementEngine.h"

#define CFR_CHECK(cond)                                                                           \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            std::cerr << "CHECK FAILED at line " << __LINE__ << ": " << #cond << "\n";            \
            std::exit(1);                                                                         \
        }                                                                                         \
    } while (0)

namespace {

constexpr uint64_t kMiB = 1024ULL * 1024ULL;
constexpr uint64_t kGiB = 1024ULL * kMiB;

cfr::GpuInfo makeTestGpu(
    cfr::GpuId id,
    const std::string& name,
    uint64_t dedicatedVramBytes,
    bool isPrimary,
    bool isIntegrated = false) {
    cfr::GpuInfo gpu;
    gpu.id = id;
    gpu.name = name;
    gpu.vendor = cfr::GpuVendor::AMD;
    gpu.architecture = "GCN 1.0";
    gpu.dedicatedVramBytes = dedicatedVramBytes;
    gpu.sharedSystemMemoryBytes = 8 * kGiB;
    gpu.isIntegrated = isIntegrated;
    gpu.role = isPrimary ? cfr::GpuRole::Primary : cfr::GpuRole::Secondary;
    return gpu;
}

cfr::SystemTelemetrySnapshot makeTelemetry(
    cfr::GpuId primaryId,
    uint64_t primaryBudget,
    uint64_t primaryUsage,
    bool hasSecondary,
    cfr::GpuId secondaryId = 1,
    uint64_t secondaryBudget = 0,
    uint64_t secondaryUsage = 0) {
    cfr::SystemTelemetrySnapshot snap;
    cfr::GpuTelemetrySample p;
    p.gpuId = primaryId;
    p.vramBudgetBytes = primaryBudget;
    p.vramUsageBytes = primaryUsage;
    snap.gpus.push_back(p);

    if (hasSecondary) {
        cfr::GpuTelemetrySample s;
        s.gpuId = secondaryId;
        s.vramBudgetBytes = secondaryBudget;
        s.vramUsageBytes = secondaryUsage;
        snap.gpus.push_back(s);
    }
    return snap;
}

cfr::ResourceDescriptor makeTexture(
    const std::string& name,
    uint64_t sizeBytes,
    cfr::GpuId assignedGpu,
    cfr::ResourcePriority priority,
    uint32_t mipLevels = 10) {
    cfr::ResourceDescriptor desc;
    desc.name = name;
    desc.kind = cfr::ResourceKind::Texture2D;
    desc.format = "BC7_UNORM";
    desc.sizeBytes = sizeBytes;
    desc.mipLevels = mipLevels;
    desc.assignedGpu = assignedGpu;
    desc.priority = priority;
    return desc;
}

void testResourceCatalogAndByteAccounting() {
    std::cout << "[Test 1] ResourceCatalog registration, touch, filters & byte accounting...\n";

    cfr::ResourceCatalog catalog;

    auto d1 = makeTexture("ShadowAtlas_4K", 128 * kMiB, 0, cfr::ResourcePriority::CriticalCurrentFrame);
    d1.residency = cfr::ResidencyState::ResidentPrimary;
    auto id1 = catalog.registerResource(d1);

    auto d2 = makeTexture("EnvCold_2K", 64 * kMiB, 0, cfr::ResourcePriority::ColdCacheCandidate);
    d2.residency = cfr::ResidencyState::ResidentPrimary;
    auto id2 = catalog.registerResource(d2);

    auto d3 = makeTexture("SecondaryTerrain_BC7", 96 * kMiB, 1, cfr::ResourcePriority::HighActive);
    d3.residency = cfr::ResidencyState::ResidentSecondary;
    auto id3 = catalog.registerResource(d3);

    auto d4 = makeTexture("SharedLUT", 16 * kMiB, 0, cfr::ResourcePriority::HighActive);
    d4.residency = cfr::ResidencyState::MirroredBothGpus;
    auto id4 = catalog.registerResource(d4);

    CFR_CHECK(catalog.count() == 4);
    CFR_CHECK(catalog.touchResource(id1, 42));
    CFR_CHECK(catalog.touchResource(id1, 43));

    auto found1 = catalog.findResource(id1);
    CFR_CHECK(found1.has_value());
    CFR_CHECK(found1->lastUsedFrame == 43);
    CFR_CHECK(found1->usageCount == 2);

    CFR_CHECK(catalog.filterByGpu(0).size() == 3);
    CFR_CHECK(catalog.filterByGpu(1).size() == 1);
    CFR_CHECK(catalog.filterByResidency(cfr::ResidencyState::ResidentPrimary).size() == 2);
    CFR_CHECK(catalog.filterByPriority(cfr::ResourcePriority::ColdCacheCandidate).size() == 1);

    uint64_t pActive = 0, pCold = 0, sActive = 0, sCold = 0;
    catalog.accumulatePoolBytes(0, std::optional<cfr::GpuId>(1), pActive, pCold, sActive, sCold);

    CFR_CHECK(pActive == (128 + 16) * kMiB);
    CFR_CHECK(pCold == 64 * kMiB);
    CFR_CHECK(sActive == (96 + 16) * kMiB);
    CFR_CHECK(sCold == 0);

    // 1-GPU accounting (no secondary)
    uint64_t pActive1 = 0, pCold1 = 0, sActive1 = 0, sCold1 = 0;
    catalog.accumulatePoolBytes(0, std::nullopt, pActive1, pCold1, sActive1, sCold1);
    CFR_CHECK(pActive1 == (128 + 16) * kMiB);
    CFR_CHECK(pCold1 == 64 * kMiB);
    CFR_CHECK(sActive1 == 0 && sCold1 == 0);

    CFR_CHECK(catalog.unregisterResource(id2));
    CFR_CHECK(catalog.unregisterResource(id3));
    CFR_CHECK(catalog.unregisterResource(id4));
    CFR_CHECK(catalog.count() == 1);

    std::cout << "  PASS\n";
}

void testPlacementEngineHighPressureAndAntiPingPong() {
    std::cout << "[Test 2] ResourcePlacementEngine Local-first, high pressure offload, mip fallback & anti-ping-pong...\n";

    cfr::BasicVramManager manager;
    std::vector<cfr::GpuInfo> gpus = {
        makeTestGpu(0, "AMD Radeon R9 270X (Primary)", 2 * kGiB, true),
        makeTestGpu(1, "AMD Radeon R9 270X (Secondary)", 2 * kGiB, false)
    };
    manager.syncHardwareTopology(gpus);

    // Initial low pressure: 2048 MiB budget on both GPUs, 300 MiB OS usage on GPU 0, 100 MiB on GPU 1
    manager.updateFromTelemetry(makeTelemetry(
        0, 2048 * kMiB, 300 * kMiB,
        true, 1, 2048 * kMiB, 100 * kMiB));

    // Register critical active resource -> must stay ResidentPrimary (Local-first)
    auto criticalId = manager.registerResource(
        makeTexture("GBuffer_Albedo", 256 * kMiB, 0, cfr::ResourcePriority::CriticalCurrentFrame, 1));
    // Register cold candidate -> initially ResidentPrimary while budget is plentiful
    auto coldId = manager.registerResource(
        makeTexture("WorldFoliage_Cold_4K", 256 * kMiB, 0, cfr::ResourcePriority::ColdCacheCandidate, 11));

    auto cDesc = manager.findResource(criticalId);
    auto coldDesc = manager.findResource(coldId);
    CFR_CHECK(cDesc.has_value() && cDesc->residency == cfr::ResidencyState::ResidentPrimary);
    CFR_CHECK(coldDesc.has_value() && coldDesc->residency == cfr::ResidencyState::ResidentPrimary);

    // Advance frames past cooldown and spike Primary GPU OS VRAM usage to trigger high pressure (>78%)
    manager.advanceFrame(20);
    manager.updateFromTelemetry(makeTelemetry(
        0, 2048 * kMiB, 1650 * kMiB,
        true, 1, 2048 * kMiB, 100 * kMiB));

    cDesc = manager.findResource(criticalId);
    coldDesc = manager.findResource(coldId);
    CFR_CHECK(cDesc.has_value() && cDesc->residency == cfr::ResidencyState::ResidentPrimary);
    CFR_CHECK(coldDesc.has_value());
    CFR_CHECK(coldDesc->residency == cfr::ResidencyState::ResidentSecondary);
    CFR_CHECK(coldDesc->migrationCount >= 1);
    CFR_CHECK(coldDesc->residentFallbackMipLevels > 0);
    CFR_CHECK(coldDesc->fallbackResidentBytes > 0);

    // Verify anti-ping-pong: immediately trying to rebalance within cooldown does NOT bounce it
    uint64_t prevMigrations = coldDesc->migrationCount;
    manager.advanceFrame(2); // still within kMigrationCooldownFrames (12)
    manager.rebalance();
    coldDesc = manager.findResource(coldId);
    CFR_CHECK(coldDesc->migrationCount == prevMigrations);

    auto summary = manager.getSummary();
    CFR_CHECK(summary.pools.size() == 2);
    CFR_CHECK(summary.totalMigrations >= 1);
    CFR_CHECK(summary.pools[0].vramPressure > 0.78);

    std::cout << "  PASS\n";
}

void testAdaptiveColdTextureCacheContractionAndLruEviction() {
    std::cout << "[Test 3] AdaptiveColdTextureCache dynamic contraction & LRU/LFU eviction...\n";

    cfr::BasicVramManager manager;
    std::vector<cfr::GpuInfo> gpus = {
        makeTestGpu(0, "AMD Radeon R9 270X (Primary)", 2 * kGiB, true),
        makeTestGpu(1, "AMD Radeon R9 270X (Secondary)", 2 * kGiB, false)
    };
    manager.syncHardwareTopology(gpus);

    // Low pressure baseline
    manager.updateFromTelemetry(makeTelemetry(
        0, 2048 * kMiB, 200 * kMiB,
        true, 1, 2048 * kMiB, 150 * kMiB));
    manager.setColdCacheMaxBytes(1024 * kMiB);

    auto baselineSummary = manager.getSummary();
    uint64_t lowPressureAdaptiveCap = baselineSummary.coldCacheAdaptiveBudgetBytes;
    CFR_CHECK(lowPressureAdaptiveCap > 0);

    // Register 3 cold textures of 200 MiB each (600 MiB total)
    auto coldOld = manager.registerResource(
        makeTexture("Cold_Old_Unused", 200 * kMiB, 0, cfr::ResourcePriority::ColdCacheCandidate));
    manager.advanceFrame(5);
    auto coldMid = manager.registerResource(
        makeTexture("Cold_Mid", 200 * kMiB, 0, cfr::ResourcePriority::ColdCacheCandidate));
    manager.advanceFrame(5);
    auto coldRecent = manager.registerResource(
        makeTexture("Cold_Recent_Hot", 200 * kMiB, 0, cfr::ResourcePriority::ColdCacheCandidate));

    // Touch coldMid first, then coldRecent later & more frequently so LRU/LFU keeps coldRecent over coldOld/coldMid
    const uint64_t baseFrame = manager.currentFrame();
    manager.recordUsage(coldMid, baseFrame + 1);
    manager.recordUsage(coldRecent, baseFrame + 2);
    manager.recordUsage(coldRecent, baseFrame + 3);

    // Contract max cache to 256 MiB -> must evict oldest/least-used cold textures first
    manager.advanceFrame(20);
    manager.setColdCacheMaxBytes(256 * kMiB);

    auto rOld = manager.findResource(coldOld);
    auto rRecent = manager.findResource(coldRecent);
    CFR_CHECK(rOld.has_value() && rOld->residency == cfr::ResidencyState::EvictedToSystemRam);
    CFR_CHECK(rRecent.has_value() && rRecent->residency != cfr::ResidencyState::EvictedToSystemRam);

    // Now raise pressure sharply on both GPUs and verify adaptive ceiling shrinks further
    manager.setColdCacheMaxBytes(1024 * kMiB);
    manager.updateFromTelemetry(makeTelemetry(
        0, 2048 * kMiB, 1850 * kMiB,
        true, 1, 2048 * kMiB, 1800 * kMiB));

    auto highPressureSummary = manager.getSummary();
    CFR_CHECK(highPressureSummary.coldCacheAdaptiveBudgetBytes < lowPressureAdaptiveCap);
    CFR_CHECK(highPressureSummary.totalEvictions >= 1);

    std::cout << "  PASS\n";
}

void testSingleGpuConfiguration() {
    std::cout << "[Test 4] Single-GPU configuration (eviction goes strictly to System RAM)...\n";

    cfr::BasicVramManager manager;
    std::vector<cfr::GpuInfo> gpus = {
        makeTestGpu(0, "AMD Radeon R9 270X (Single)", 2 * kGiB, true)
    };
    manager.syncHardwareTopology(gpus);

    manager.updateFromTelemetry(makeTelemetry(
        0, 2048 * kMiB, 400 * kMiB,
        false));

    auto coldId = manager.registerResource(
        makeTexture("SingleGpu_ColdTex", 256 * kMiB, 0, cfr::ResourcePriority::ColdCacheCandidate));

    // Migrating to Secondary GPU must fail cleanly when there is no Secondary GPU
    CFR_CHECK(!manager.forceMigrate(coldId, cfr::ResidencyState::ResidentSecondary));

    // High pressure on single GPU must evict directly to System RAM
    manager.advanceFrame(20);
    manager.updateFromTelemetry(makeTelemetry(
        0, 2048 * kMiB, 1750 * kMiB,
        false));

    auto desc = manager.findResource(coldId);
    CFR_CHECK(desc.has_value());
    CFR_CHECK(desc->residency == cfr::ResidencyState::EvictedToSystemRam);

    auto summary = manager.getSummary();
    CFR_CHECK(summary.pools.size() == 1);
    CFR_CHECK(summary.evictedResources >= 1);

    std::cout << "  PASS\n";
}

void testNamedPipeVramIpcRoundTrip() {
    std::cout << "[Test 5] NamedPipeServer Phase 2 VRAM IPC commands round-trip...\n";

    cfr::HardwareManager hw;
    cfr::GpuMonitor mon(hw);
    cfr::BasicVramManager vram;

    std::vector<cfr::GpuInfo> gpus = {
        makeTestGpu(0, "AMD Radeon R9 270X (Primary)", 2 * kGiB, true),
        makeTestGpu(1, "AMD Radeon R9 270X (Secondary)", 2 * kGiB, false)
    };
    vram.syncHardwareTopology(gpus);
    vram.updateFromTelemetry(makeTelemetry(
        0, 2048 * kMiB, 512 * kMiB,
        true, 1, 2048 * kMiB, 256 * kMiB));

    cfr::NamedPipeServer server(hw, mon, vram);

    auto seedResp = server.handleRequestJson(R"({"cmd":"vram_seed_workload","highPressure":false})");
    CFR_CHECK(seedResp.find("\"ok\":true") != std::string::npos);
    CFR_CHECK(seedResp.find("\"added\":") != std::string::npos);

    auto summaryResp = server.handleRequestJson(R"({"cmd":"get_vram_summary"})");
    CFR_CHECK(summaryResp.find("\"ok\":true") != std::string::npos);
    CFR_CHECK(summaryResp.find("\"resources\":[") != std::string::npos);
    CFR_CHECK(summaryResp.find("\"uniqueResources\":") != std::string::npos);

    auto cacheResp = server.handleRequestJson(R"({"cmd":"vram_set_cold_cache_max","maxMb":512})");
    CFR_CHECK(cacheResp.find("\"ok\":true") != std::string::npos);

    auto resources = vram.listResources();
    CFR_CHECK(!resources.empty());
    uint64_t firstId = resources.front().id;

    auto migrateReq = std::string(R"({"cmd":"vram_migrate_resource","resourceId":)") + std::to_string(firstId) + R"(,"target":"ResidentSecondary"})";
    auto migrateResp = server.handleRequestJson(migrateReq);
    CFR_CHECK(migrateResp.find("\"ok\":true") != std::string::npos);

    auto evictReq = std::string(R"({"cmd":"vram_evict_resource","resourceId":)") + std::to_string(firstId) + "}";
    auto evictResp = server.handleRequestJson(evictReq);
    CFR_CHECK(evictResp.find("\"ok\":true") != std::string::npos);

    auto rebalResp = server.handleRequestJson(R"({"cmd":"vram_rebalance"})");
    CFR_CHECK(rebalResp.find("\"ok\":true") != std::string::npos);

    auto clearResp = server.handleRequestJson(R"({"cmd":"vram_clear_catalog"})");
    CFR_CHECK(clearResp.find("\"ok\":true") != std::string::npos);
    CFR_CHECK(vram.listResources().empty());

    std::cout << "  PASS\n";
}

} // namespace

int main() {
    std::cout << "=== CrossFire Reborn Phase 2 VRAM Management Unit Tests ===\n";

    testResourceCatalogAndByteAccounting();
    testPlacementEngineHighPressureAndAntiPingPong();
    testAdaptiveColdTextureCacheContractionAndLruEviction();
    testSingleGpuConfiguration();
    testNamedPipeVramIpcRoundTrip();

    std::cout << "=== ALL PHASE 2 VRAM TESTS PASSED ===\n";
    return 0;
}
