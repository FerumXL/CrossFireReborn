#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "cfr/hardware/HardwareManager.h"
#include "cfr/ipc/NamedPipeServer.h"
#include "cfr/monitor/GpuMonitor.h"
#include "cfr/transfer/P2PProbe.h"
#include "cfr/transfer/StagingBufferPool.h"
#include "cfr/transfer/TransferBenchmark.h"
#include "cfr/transfer/TransferEngine.h"
#include "cfr/vram/BasicVramManager.h"

#define CFR_CHECK(cond)                                                                           \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            std::cerr << "CHECK FAILED at line " << __LINE__ << ": " << #cond << "\n";            \
            std::exit(1);                                                                         \
        }                                                                                         \
    } while (0)

namespace {

constexpr uint64_t kMiB = 1024ULL * 1024ULL;

void testP2PProbeAndTransferInit(cfr::HardwareManager& hw, cfr::TransferEngine& engine) {
    std::cout << "[Test 1] P2PProbe & TransferEngine initialization on real hardware...\n";

    bool ok = engine.initialize(hw.getGpus());
    CFR_CHECK(ok);
    CFR_CHECK(engine.isInitialized());

    auto st = engine.getStatus();
    CFR_CHECK(st.initialized);
    CFR_CHECK(st.hasPrimaryDevice);
    CFR_CHECK(!st.p2p.statusLabel.empty());
    CFR_CHECK(!st.p2p.reason.empty());

    std::cout << "  Route: " << st.routeDisplay << "\n";
    std::cout << "  P2P Status: " << st.p2p.statusLabel << " (" << st.p2p.reason << ")\n";
    std::cout << "  Primary Queue: " << st.primaryQueueType
              << " | Secondary Queue: " << st.secondaryQueueType << "\n";
    std::cout << "  PASS\n";
}

void testStagingBufferPoolReuseAndCleanup(cfr::TransferEngine& engine) {
    std::cout << "[Test 2] StagingBufferPool allocation, reuse & zero leaks...\n";

    cfr::StagingBufferPool pool(engine.vulkanContext());
    CFR_CHECK(pool.allocatedCount() == 0);

    auto* b1 = pool.acquire(0, 4 * kMiB, /*isReadback=*/true);
    CFR_CHECK(b1 != nullptr);
    CFR_CHECK(b1->alloc.mappedPtr != nullptr);
    CFR_CHECK(pool.allocatedCount() == 1);

    pool.release(b1);

    // Re-acquiring <= 4 MiB readback on slot 0 MUST reuse the exact same buffer
    auto* b2 = pool.acquire(0, 2 * kMiB, /*isReadback=*/true);
    CFR_CHECK(b2 == b1);
    CFR_CHECK(pool.allocatedCount() == 1);

    pool.release(b2);
    pool.destroyAll();
    CFR_CHECK(pool.allocatedCount() == 0);
    CFR_CHECK(pool.allocatedBytes() == 0);

    std::cout << "  PASS\n";
}

void testRealAsyncTransferWithByteIntegrity(cfr::TransferEngine& engine) {
    std::cout << "[Test 3] Real async Vulkan Staging + VkFence transfer with byte-for-byte verification...\n";

    cfr::TransferRequest req;
    req.direction = engine.hasDualGpuVulkan()
        ? cfr::TransferDirection::PrimaryToSecondary
        : cfr::TransferDirection::IntraGpuRoundtrip;
    req.sizeBytes = 6 * kMiB;      // Multi-chunk transfer (2 MiB chunks -> 3 chunks)
    req.chunkSizeBytes = 2 * kMiB;
    req.verifyIntegrity = true;

    auto fut = engine.submitTransferAsync(req);
    auto res = fut.get();

    CFR_CHECK(res.success);
    CFR_CHECK(res.integrityVerified);
    CFR_CHECK(res.bytesTransferred == 6 * kMiB);
    CFR_CHECK(res.bandwidthGBps > 0.0);
    CFR_CHECK(res.durationMs > 0.0);
    CFR_CHECK(res.fenceWaitMs >= 0.0);

    std::cout << "  Direction: " << cfr::toString(req.direction)
              << " | Speed: " << res.bandwidthGBps << " GB/s"
              << " | Duration: " << res.durationMs << " ms"
              << " | FenceWait: " << res.fenceWaitMs << " ms"
              << " | Verified: YES\n";
    std::cout << "  PASS\n";
}

void testCatalogMigrationThroughTransferEngine(
    cfr::HardwareManager& hw,
    cfr::TransferEngine& engine) {
    std::cout << "[Test 4] ResourceCatalog migration via TransferEngine (Migrating -> Target after VkFence)...\n";

    cfr::BasicVramManager vram;
    vram.syncHardwareTopology(hw.getGpus());

    cfr::ResourceDescriptor tex;
    tex.name = "Phase3_TestTexture_BC7";
    tex.kind = cfr::ResourceKind::Texture2D;
    tex.format = "BC7_UNORM";
    tex.sizeBytes = 4 * kMiB;
    tex.mipLevels = 8;
    tex.assignedGpu = 0;
    tex.priority = cfr::ResourcePriority::ColdCacheCandidate;

    auto id = vram.registerResource(tex);
    CFR_CHECK(id != cfr::kInvalidResourceId);

    cfr::ResidencyState target = engine.hasDualGpuVulkan()
        ? cfr::ResidencyState::ResidentSecondary
        : cfr::ResidencyState::EvictedToSystemRam;

    auto res = engine.migrateCatalogResourceAsync(vram, id, target).get();
    CFR_CHECK(res.success);
    CFR_CHECK(res.bandwidthGBps > 0.0);

    auto after = vram.findResource(id);
    CFR_CHECK(after.has_value());
    CFR_CHECK(after->residency == target);

    std::cout << "  Migrated '" << after->name << "' -> " << cfr::toString(after->residency)
              << " (" << res.bandwidthGBps << " GB/s)\n";
    std::cout << "  PASS\n";
}

void testTransferBenchmarkAndIpcRoundTrip(
    cfr::HardwareManager& hw,
    cfr::TransferEngine& engine) {
    std::cout << "[Test 5] TransferBenchmark (small blocks) & NamedPipeServer Phase 3 IPC...\n";

    cfr::TransferBenchmark bench(engine);
    auto report = bench.runSync({2, 4}, 2);

    CFR_CHECK(report.completed);
    CFR_CHECK(report.rows.size() == 2);
    CFR_CHECK(report.peakBandwidthGBps > 0.0);
    CFR_CHECK(report.avgLatencyMs > 0.0);
    CFR_CHECK(report.p95LatencyMs >= report.avgLatencyMs * 0.5);
    CFR_CHECK(!report.userVerdict.empty());

    for (const auto& r : report.rows) {
        CFR_CHECK(r.readbackGBps > 0.0);
        CFR_CHECK(r.uploadGBps > 0.0);
        CFR_CHECK(r.roundtripGBps > 0.0);
        CFR_CHECK(r.verified);
        std::cout << "  [" << r.sizeMb << " MB] Readback=" << r.readbackGBps
                  << " GB/s | Upload=" << r.uploadGBps
                  << " GB/s | Pipeline=" << r.roundtripGBps
                  << " GB/s | Avg=" << r.avgLatencyMs
                  << " ms | P95=" << r.p95LatencyMs << " ms\n";
    }

    cfr::GpuMonitor mon(hw);
    cfr::BasicVramManager vram;
    vram.syncHardwareTopology(hw.getGpus());
    cfr::NamedPipeServer server(hw, mon, vram, R"(\\.\pipe\CrossFireTestPipe)", &engine, &bench);

    auto stResp = server.handleRequestJson(R"({"cmd":"get_transfer_status"})");
    CFR_CHECK(stResp.find("\"ok\":true") != std::string::npos);
    CFR_CHECK(stResp.find("\"transferBandwidthGBps\":") != std::string::npos);

    auto telResp = server.handleRequestJson(R"({"cmd":"get_telemetry"})");
    CFR_CHECK(telResp.find("\"transfer\":") != std::string::npos);

    auto benchResp = server.handleRequestJson(R"({"cmd":"get_transfer_benchmark"})");
    CFR_CHECK(benchResp.find("\"ok\":true") != std::string::npos);

    std::cout << "  PASS\n";
}

} // namespace

int main() {
    std::cout << "=== CrossFire Reborn Phase 3 Transfer Engine Tests ===\n";

    cfr::HardwareManager hw;
    CFR_CHECK(hw.refresh());

    cfr::TransferEngine engine;
    testP2PProbeAndTransferInit(hw, engine);
    testStagingBufferPoolReuseAndCleanup(engine);
    testRealAsyncTransferWithByteIntegrity(engine);
    testCatalogMigrationThroughTransferEngine(hw, engine);
    testTransferBenchmarkAndIpcRoundTrip(hw, engine);

    engine.shutdown();
    std::cout << "=== ALL PHASE 3 TRANSFER ENGINE TESTS PASSED ===\n";
    return 0;
}
