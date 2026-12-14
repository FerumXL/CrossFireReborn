#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "cfr/hardware/HardwareManager.h"
#include "cfr/ipc/NamedPipeServer.h"
#include "cfr/monitor/GpuMonitor.h"
#include "cfr/streaming/StreamingEngine.h"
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
constexpr uint64_t kGiB = 1024ULL * kMiB;

cfr::GpuInfo makeGpu(cfr::GpuId id, const std::string& name, bool isPrimary) {
    cfr::GpuInfo g;
    g.id = id;
    g.name = name;
    g.vendor = cfr::GpuVendor::AMD;
    g.architecture = "GCN 1.0";
    g.dedicatedVramBytes = 2 * kGiB;
    g.role = isPrimary ? cfr::GpuRole::Primary : cfr::GpuRole::Secondary;
    return g;
}

cfr::SystemTelemetrySnapshot makeSnap(uint64_t primaryBudget, uint64_t primaryUsage, bool twoGpus) {
    cfr::SystemTelemetrySnapshot snap;
    cfr::GpuTelemetrySample p;
    p.gpuId = 0;
    p.vramBudgetBytes = primaryBudget;
    p.vramUsageBytes = primaryUsage;
    snap.gpus.push_back(p);
    if (twoGpus) {
        cfr::GpuTelemetrySample s;
        s.gpuId = 1;
        s.vramBudgetBytes = 2048 * kMiB;
        s.vramUsageBytes = 100 * kMiB;
        snap.gpus.push_back(s);
    }
    return snap;
}

cfr::ResourceDescriptor makeTex(const std::string& name, uint64_t bytes, cfr::ResourcePriority prio, uint32_t mips = 10) {
    cfr::ResourceDescriptor d;
    d.name = name;
    d.kind = cfr::ResourceKind::Texture2D;
    d.format = "BC7_UNORM";
    d.sizeBytes = bytes;
    d.mipLevels = mips;
    d.assignedGpu = 0;
    d.priority = prio;
    return d;
}

void testFrameProtection() {
    std::cout << "[Test 1] Frame Protection blocks demotion of active/pinned resources...\n";

    cfr::BasicVramManager vram;
    vram.syncHardwareTopology({makeGpu(0, "R9 270X Primary", true), makeGpu(1, "R9 270X Secondary", false)});
    vram.updateFromTelemetry(makeSnap(2048 * kMiB, 400 * kMiB, true));

    auto critId = vram.registerResource(makeTex("Frame_ShadowMap", 64 * kMiB, cfr::ResourcePriority::CriticalCurrentFrame, 8));
    auto activeId = vram.registerResource(makeTex("Hero_Albedo_4K", 64 * kMiB, cfr::ResourcePriority::HighActive, 10));
    auto normalId = vram.registerResource(makeTex("Pinned_Prop_Tex", 32 * kMiB, cfr::ResourcePriority::Normal, 9));

    cfr::StreamingEngine streaming;
    streaming.beginFrame(10);
    streaming.pinResourceForFrame(normalId);
    vram.recordUsage(activeId, 10);

    // All three MUST be blocked by Frame Protection during frame 10
    CFR_CHECK(!streaming.demoteToMipFallback(vram, critId, 10));
    CFR_CHECK(!streaming.demoteToMipFallback(vram, activeId, 10));
    CFR_CHECK(!streaming.demoteToMipFallback(vram, normalId, 10));

    auto m = streaming.getMetrics();
    CFR_CHECK(m.frameProtectionBlocks == 3);

    // After endFrame(), unpinned Normal resource CAN be demoted safely
    streaming.endFrame();
    CFR_CHECK(streaming.demoteToMipFallback(vram, normalId, 15));
    auto after = vram.findResource(normalId);
    CFR_CHECK(after.has_value() && after->residentFallbackMipLevels > 0 && after->fallbackResidentBytes > 0);

    std::cout << "  PASS\n";
}

void testHysteresisAndMipFallbackRoundTrip() {
    std::cout << "[Test 2] Hysteresis deadband (anti-ping-pong) & Mip Fallback promote/demote...\n";

    cfr::BasicVramManager vram;
    vram.syncHardwareTopology({makeGpu(0, "R9 270X Primary", true), makeGpu(1, "R9 270X Secondary", false)});
    vram.updateFromTelemetry(makeSnap(2048 * kMiB, 300 * kMiB, true));

    auto texId = vram.registerResource(makeTex("Terrain_Detail_4K", 128 * kMiB, cfr::ResourcePriority::Normal, 11));

    cfr::StreamingEngine streaming;
    // Push VRAM pressure into preventive Streaming zone (75% > 74% high watermark, below 78% hard eviction)
    // -> StreamingEngine::tick triggers soft Mip Fallback demotion
    vram.updateFromTelemetry(makeSnap(2048 * kMiB, 1410 * kMiB, true));
    auto mHigh = streaming.tick(vram, nullptr, 20);
    CFR_CHECK(mHigh.completedMipDemotions >= 1);
    CFR_CHECK(mHigh.activeMipFallbackResources >= 1);

    auto demoted = vram.findResource(texId);
    CFR_CHECK(demoted.has_value() && demoted->residentFallbackMipLevels > 0);

    // Drop pressure into middle Hysteresis deadband (66% -> between 58% and 74%)
    // Must NOT promote back yet!
    vram.updateFromTelemetry(makeSnap(2048 * kMiB, 1350 * kMiB, true));
    streaming.tick(vram, nullptr, 40);
    CFR_CHECK(!streaming.promoteFromMipFallback(vram, nullptr, texId, 40, false));
    CFR_CHECK(streaming.getMetrics().hysteresisSuppressions >= 1);

    // Drop pressure sustainably below 58% (800 / 2048 = 39%) for 3 consecutive frames + past cooldown
    vram.updateFromTelemetry(makeSnap(2048 * kMiB, 800 * kMiB, true));
    streaming.tick(vram, nullptr, 41);
    streaming.tick(vram, nullptr, 42);
    auto mCalm = streaming.tick(vram, nullptr, 43);

    auto restored = vram.findResource(texId);
    CFR_CHECK(restored.has_value() && restored->residentFallbackMipLevels == 0);
    CFR_CHECK(restored->residency == cfr::ResidencyState::ResidentPrimary);
    CFR_CHECK(mCalm.completedStreamIns >= 1);
    CFR_CHECK(mCalm.activeMipFallbackResources == 0);

    std::cout << "  PASS\n";
}

void testDynamicHeadroomExpansionAndContraction() {
    std::cout << "[Test 3] Dynamic VRAM Headroom expands on spikes & contracts when stable...\n";

    cfr::BasicVramManager vram;
    vram.syncHardwareTopology({makeGpu(0, "R9 270X Single", true)});
    vram.updateFromTelemetry(makeSnap(2048 * kMiB, 400 * kMiB, false));

    cfr::StreamingEngine streaming;
    auto mBase = streaming.tick(vram, nullptr, 1);
    double basePct = mBase.dynamicHeadroomPercent;

    // Sharp allocation spike (+400 MiB -> ~19.5% of budget in one tick!)
    vram.updateFromTelemetry(makeSnap(2048 * kMiB, 800 * kMiB, false));
    auto mSpike = streaming.tick(vram, nullptr, 2);
    CFR_CHECK(mSpike.headroomSpikeActive);
    CFR_CHECK(mSpike.dynamicHeadroomPercent > basePct);

    // Now keep usage stable for several ticks -> headroom must smoothly contract back down
    double afterSpikePct = mSpike.dynamicHeadroomPercent;
    cfr::StreamingMetrics mStable = mSpike;
    for (uint64_t f = 3; f <= 10; ++f) {
        mStable = streaming.tick(vram, nullptr, f);
    }
    CFR_CHECK(!mStable.headroomSpikeActive);
    CFR_CHECK(mStable.dynamicHeadroomPercent < afterSpikePct);

    std::cout << "  Base=" << basePct << "% -> Spike=" << afterSpikePct
              << "% -> Stable=" << mStable.dynamicHeadroomPercent << "%\n";
    std::cout << "  PASS\n";
}

void testStreamingIpcIntegration() {
    std::cout << "[Test 4] NamedPipeServer Phase 4 Streaming IPC...\n";

    cfr::HardwareManager hw;
    cfr::GpuMonitor mon(hw);
    cfr::BasicVramManager vram;
    vram.syncHardwareTopology({makeGpu(0, "R9 270X Primary", true)});
    cfr::StreamingEngine streaming;
    streaming.tick(vram, nullptr, 1);

    cfr::NamedPipeServer server(hw, mon, vram, R"(\\.\pipe\CrossFireStreamTest)", nullptr, nullptr, &streaming);

    auto resp = server.handleRequestJson(R"({"cmd":"get_streaming_metrics"})");
    CFR_CHECK(resp.find("\"ok\":true") != std::string::npos);
    CFR_CHECK(resp.find("\"dynamicHeadroomPercent\":") != std::string::npos);
    CFR_CHECK(resp.find("\"frameProtectionBlocks\":") != std::string::npos);
    CFR_CHECK(resp.find("\"activeMipFallbackResources\":") != std::string::npos);

    auto tel = server.handleRequestJson(R"({"cmd":"get_telemetry"})");
    CFR_CHECK(tel.find("\"streaming\":") != std::string::npos);

    std::cout << "  PASS\n";
}

} // namespace

int main() {
    std::cout << "=== CrossFire Reborn Phase 4 Adaptive Streaming Tests ===\n";

    testFrameProtection();
    testHysteresisAndMipFallbackRoundTrip();
    testDynamicHeadroomExpansionAndContraction();
    testStreamingIpcIntegration();

    std::cout << "=== ALL PHASE 4 STREAMING TESTS PASSED ===\n";
    return 0;
}
