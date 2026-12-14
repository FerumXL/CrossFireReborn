#include "cfr/common/Logger.h"
#include "cfr/hardware/HardwareManager.h"
#include "cfr/ipc/NamedPipeServer.h"
#include "cfr/monitor/GpuMonitor.h"
#include "cfr/vram/BasicVramManager.h"

#include <nlohmann/json.hpp>

#include <cassert>
#include <chrono>
#include <iostream>
#include <thread>

using json = nlohmann::json;

int main() {
    cfr::Logger::instance().initialize("logs/self_test.log", "debug");
    std::cout << "=== CrossFire Reborn Core Self-Tests (Phase 1) ===\n";

    // 1. Architecture classification tests (including target AMD R9 270X GCN 1.0)
    auto r9Arch = cfr::HardwareManager::classifyArchitecture(0x1002, 0x6810, "AMD Radeon R9 270X");
    assert(r9Arch.find("GCN 1.0") != std::string::npos);
    auto r9Mem = cfr::HardwareManager::classifyMemoryType(0x1002, 0x6810, "AMD Radeon R9 270X");
    assert(r9Mem == "GDDR5");
    std::cout << "[PASS] AMD R9 270X GCN 1.0 classification: " << r9Arch << " / " << r9Mem << "\n";

    // 2. Real Hardware Discovery on host machine
    cfr::HardwareManager hw;
    assert(hw.refresh());
    auto gpus = hw.getGpus();
    assert(!gpus.empty());
    assert(hw.getPrimaryGpu().has_value());
    std::cout << "[PASS] HardwareManager detected " << gpus.size() << " GPU(s); Primary="
              << hw.getPrimaryGpu()->name << "\n";
    if (auto sec = hw.getSecondaryGpu()) {
        std::cout << "[PASS] Secondary GPU detected: " << sec->name << "\n";
    } else {
        std::cout << "[INFO] Single GPU system detected (no secondary GPU)\n";
    }

    // 3. Real GPU Monitor telemetry sampling
    cfr::GpuMonitor monitor(hw);
    monitor.sampleOnce();
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    auto snap = monitor.sampleOnce();
    assert(snap.timestampMs > 0);
    assert(snap.gpus.size() == gpus.size());
    assert(snap.systemRamTotalBytes > 0);
    std::cout << "[PASS] GpuMonitor sampled " << snap.gpus.size() << " GPU(s), CPU="
              << (snap.cpuUsagePercent ? std::to_string(*snap.cpuUsagePercent) : "N/A") << "%\n";

    // 4. VRAM Manager foundation (Local-first catalog + adaptive cold cache)
    cfr::BasicVramManager vram;
    vram.syncHardwareTopology(gpus);
    vram.updateFromTelemetry(snap);

    cfr::ResourceDescriptor tex;
    tex.name = "test_albedo_4k.dds";
    tex.kind = cfr::ResourceKind::Texture2D;
    tex.format = "BC7_UNORM";
    tex.sizeBytes = 16ULL * 1024 * 1024;
    tex.assignedGpu = hw.getPrimaryGpu()->id;
    tex.priority = cfr::ResourcePriority::HighActive;

    auto resId = vram.registerResource(tex);
    assert(resId != cfr::kInvalidResourceId);
    assert(vram.recordUsage(resId, 1));
    auto found = vram.findResource(resId);
    assert(found.has_value() && found->usageCount == 1);
    auto vramSum = vram.getSummary();
    assert(vramSum.pools.size() == gpus.size());
    assert(vramSum.coldCacheAdaptiveBudgetBytes <= vramSum.coldCacheTargetMaxBytes);
    assert(vram.unregisterResource(resId));
    std::cout << "[PASS] BasicVramManager catalog & adaptive cold cache budget ("
              << (vramSum.coldCacheAdaptiveBudgetBytes / (1024 * 1024)) << " MB)\n";

    // 5. NamedPipeServer JSON-RPC dispatch tests
    cfr::NamedPipeServer ipc(hw, monitor, vram, R"(\\.\pipe\CrossFireRebornTestPipe)");
    auto pingResp = json::parse(ipc.handleRequestJson(R"({"cmd":"ping"})"));
    assert(pingResp["ok"] == true);
    auto hwResp = json::parse(ipc.handleRequestJson(R"({"cmd":"get_hardware"})"));
    assert(hwResp["ok"] == true && hwResp["gpus"].size() == gpus.size());
    auto telResp = json::parse(ipc.handleRequestJson(R"({"cmd":"get_telemetry"})"));
    assert(telResp["ok"] == true && telResp["telemetry"]["gpus"].size() == gpus.size());
    auto logResp = json::parse(ipc.handleRequestJson(R"({"cmd":"get_logs","afterSeq":0})"));
    assert(logResp["ok"] == true && !logResp["logs"].empty());
    std::cout << "[PASS] NamedPipeServer JSON-RPC handlers verified\n";

    std::cout << "=== ALL SELF-TESTS PASSED ===\n";
    return 0;
}
