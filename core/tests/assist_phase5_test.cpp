#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "cfr/assist/DualAssistEngine.h"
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

cfr::SystemTelemetrySnapshot makeTelemetry(
    double gpu0Usage,
    uint64_t gpu0VramUsage,
    bool hasSecond,
    double gpu1Usage = 10.0,
    double gpu1Temp = 52.0,
    uint64_t gpu1VramUsage = 128 * kMiB) {
    cfr::SystemTelemetrySnapshot snap;
    cfr::GpuTelemetrySample p;
    p.gpuId = 0;
    p.gpuUsagePercent = gpu0Usage;
    p.vramBudgetBytes = 2048 * kMiB;
    p.vramUsageBytes = gpu0VramUsage;
    p.temperatureCelsius = 64.0;
    snap.gpus.push_back(p);

    if (hasSecond) {
        cfr::GpuTelemetrySample s;
        s.gpuId = 1;
        s.gpuUsagePercent = gpu1Usage;
        s.vramBudgetBytes = 2048 * kMiB;
        s.vramUsageBytes = gpu1VramUsage;
        s.temperatureCelsius = gpu1Temp;
        snap.gpus.push_back(s);
    }
    return snap;
}

void testSingleGpuFallback() {
    std::cout << "[Test 1] GpuScheduler safe fallback to Single GPU on 1-GPU system...\n";

    cfr::BasicVramManager vram;
    vram.syncHardwareTopology({makeGpu(0, "R9 270X Single", true)});
    auto snap = makeTelemetry(80.0, 1500 * kMiB, false);
    vram.updateFromTelemetry(snap);

    cfr::DualAssistEngine assist;
    assist.setRequestedProfile(cfr::AssistProfileMode::CombinedAssist);
    auto st = assist.evaluateAndTick(snap, vram, nullptr, nullptr);

    CFR_CHECK(!st.secondaryAvailable);
    CFR_CHECK(st.effectiveMode == cfr::AssistProfileMode::SingleGpu);
    CFR_CHECK(!st.vramAssistActive);
    CFR_CHECK(!st.computeAssistActive);

    cfr::ComputeTaskRequest req;
    req.name = "SingleGpu_Task";
    req.payloadBytes = 1 * kMiB;
    req.estimatedPrimaryComputeMs = 8.0;
    req.estimatedSecondaryComputeMs = 2.0;
    auto cres = assist.dispatchComputeTask(req, nullptr);
    CFR_CHECK(cres.success && !cres.executedOnSecondary);

    std::cout << "  PASS\n";
}

void testDualGpuSchedulerAutoAndThermalProtection() {
    std::cout << "[Test 2] GpuScheduler Auto selection (VRAM/Compute/Combined) & thermal guard...\n";

    cfr::BasicVramManager vram;
    vram.syncHardwareTopology({makeGpu(0, "R9 270X Primary", true), makeGpu(1, "R9 270X Secondary", false)});
    cfr::DualAssistEngine assist;
    assist.setRequestedProfile(cfr::AssistProfileMode::Auto);

    // 1) High VRAM pressure only -> VramAssist
    auto snapVram = makeTelemetry(30.0, 1500 * kMiB, true, 12.0, 54.0);
    vram.updateFromTelemetry(snapVram);
    auto stVram = assist.evaluateAndTick(snapVram, vram, nullptr, nullptr);
    CFR_CHECK(stVram.effectiveMode == cfr::AssistProfileMode::VramAssist);
    CFR_CHECK(stVram.vramAssistActive && !stVram.computeAssistActive);

    // 2) High Compute usage only -> ComputeAssist
    auto snapComp = makeTelemetry(82.0, 600 * kMiB, true, 15.0, 56.0);
    vram.updateFromTelemetry(snapComp);
    auto stComp = assist.evaluateAndTick(snapComp, vram, nullptr, nullptr);
    CFR_CHECK(stComp.effectiveMode == cfr::AssistProfileMode::ComputeAssist);
    CFR_CHECK(!stComp.vramAssistActive && stComp.computeAssistActive);

    // 3) Both high -> CombinedAssist
    auto snapComb = makeTelemetry(85.0, 1500 * kMiB, true, 20.0, 58.0);
    vram.updateFromTelemetry(snapComb);
    auto stComb = assist.evaluateAndTick(snapComb, vram, nullptr, nullptr);
    CFR_CHECK(stComb.effectiveMode == cfr::AssistProfileMode::CombinedAssist);
    CFR_CHECK(stComb.vramAssistActive && stComb.computeAssistActive);

    // 4) Secondary thermal throttle (>= 83 C) -> fallback to SingleGpu!
    auto snapHot = makeTelemetry(85.0, 1500 * kMiB, true, 20.0, 86.0);
    vram.updateFromTelemetry(snapHot);
    auto stHot = assist.evaluateAndTick(snapHot, vram, nullptr, nullptr);
    CFR_CHECK(stHot.secondaryThermalThrottled);
    CFR_CHECK(stHot.effectiveMode == cfr::AssistProfileMode::SingleGpu);

    std::cout << "  PASS\n";
}

void testVramAssistOffloadAndComputeCostGuard() {
    std::cout << "[Test 3] VRAM Assist cold offload + Compute Assist transfer-cost guard...\n";

    cfr::BasicVramManager vram;
    vram.syncHardwareTopology({makeGpu(0, "R9 270X Primary", true), makeGpu(1, "R9 270X Secondary", false)});
    auto snap = makeTelemetry(78.0, 1320 * kMiB, true, 15.0, 55.0);
    vram.updateFromTelemetry(snap);

    cfr::ResourceDescriptor coldTex;
    coldTex.name = "Env_Cold_4K";
    coldTex.kind = cfr::ResourceKind::Texture2D;
    coldTex.format = "BC7_UNORM";
    coldTex.sizeBytes = 96 * kMiB;
    coldTex.mipLevels = 10;
    coldTex.assignedGpu = 0;
    coldTex.priority = cfr::ResourcePriority::ColdCacheCandidate;
    auto coldId = vram.registerResource(coldTex);

    cfr::StreamingEngine streaming;
    cfr::DualAssistEngine assist;
    assist.setRequestedProfile(cfr::AssistProfileMode::CombinedAssist);

    auto st = assist.evaluateAndTick(snap, vram, nullptr, &streaming);
    CFR_CHECK(st.vramOffloadedCount >= 1);
    CFR_CHECK(st.vramSavedOnPrimaryBytes > 0);
    auto afterCold = vram.findResource(coldId);
    CFR_CHECK(afterCold.has_value() && afterCold->residency == cfr::ResidencyState::ResidentSecondary);

    // Compute task 1: beneficial offload (small 512 KB payload, heavy 8 ms compute on GPU 0 vs 2 ms on GPU 1)
    cfr::ComputeTaskRequest goodTask;
    goodTask.name = "MipGen_Beneficial";
    goodTask.payloadBytes = 512 * 1024;
    goodTask.estimatedPrimaryComputeMs = 8.0;
    goodTask.estimatedSecondaryComputeMs = 2.0;
    auto rGood = assist.dispatchComputeTask(goodTask, nullptr);
    CFR_CHECK(rGood.success && rGood.executedOnSecondary && rGood.offloadBeneficial && rGood.timeSavedMs > 0.0);

    // Compute task 2: NOT beneficial (huge 64 MB payload over 1 GB/s bus -> transfer > 60 ms >> 4 ms primary compute!)
    cfr::ComputeTaskRequest badTask;
    badTask.name = "TinyCompute_HugePayload";
    badTask.payloadBytes = 64 * kMiB;
    badTask.estimatedPrimaryComputeMs = 4.0;
    badTask.estimatedSecondaryComputeMs = 2.0;
    auto rBad = assist.dispatchComputeTask(badTask, nullptr);
    CFR_CHECK(rBad.success && !rBad.executedOnSecondary && !rBad.offloadBeneficial);

    auto stFinal = assist.getStatus();
    CFR_CHECK(stFinal.computeTasksOffloadedToSecondary == 1);
    CFR_CHECK(stFinal.computeTasksKeptOnPrimary == 1);

    std::cout << "  PASS\n";
}

void testDualAssistIpcRoundTrip() {
    std::cout << "[Test 4] NamedPipeServer Phase 5 Dual Assist IPC...\n";

    cfr::HardwareManager hw;
    cfr::GpuMonitor mon(hw);
    cfr::BasicVramManager vram;
    vram.syncHardwareTopology({makeGpu(0, "R9 270X Primary", true), makeGpu(1, "R9 270X Secondary", false)});
    cfr::StreamingEngine streaming;
    cfr::DualAssistEngine assist;

    cfr::NamedPipeServer server(hw, mon, vram, R"(\\.\pipe\CrossFireAssistTest)", nullptr, nullptr, &streaming, &assist);

    auto setResp = server.handleRequestJson(R"({"cmd":"set_assist_mode","mode":"CombinedAssist"})");
    CFR_CHECK(setResp.find("\"ok\":true") != std::string::npos);
    CFR_CHECK(setResp.find("\"effectiveMode\":\"CombinedAssist\"") != std::string::npos);

    auto compResp = server.handleRequestJson(R"({"cmd":"assist_dispatch_compute","name":"NoiseGen","payloadBytes":524288,"estimatedPrimaryMs":7.5,"estimatedSecondaryMs":2.0})");
    CFR_CHECK(compResp.find("\"ok\":true") != std::string::npos);
    CFR_CHECK(compResp.find("\"executedOnSecondary\":true") != std::string::npos);

    auto telResp = server.handleRequestJson(R"({"cmd":"get_telemetry"})");
    CFR_CHECK(telResp.find("\"assist\":") != std::string::npos);

    std::cout << "  PASS\n";
}

} // namespace

int main() {
    std::cout << "=== CrossFire Reborn Phase 5 Dual Assist Tests ===\n";

    testSingleGpuFallback();
    testDualGpuSchedulerAutoAndThermalProtection();
    testVramAssistOffloadAndComputeCostGuard();
    testDualAssistIpcRoundTrip();

    std::cout << "=== ALL PHASE 5 DUAL ASSIST TESTS PASSED ===\n";
    return 0;
}
