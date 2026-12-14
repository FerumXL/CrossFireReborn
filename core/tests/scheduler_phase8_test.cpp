#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>

#include "cfr/hardware/HardwareManager.h"
#include "cfr/ipc/NamedPipeServer.h"
#include "cfr/monitor/GameFpsMonitor.h"
#include "cfr/monitor/GpuMonitor.h"
#include "cfr/render/TestRenderer.h"
#include "cfr/scheduler/AdaptiveMultiGpuScheduler.h"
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

void testThreeFactorPressureAndHysteresis() {
    std::cout << "[Test 1] AdaptiveMultiGpuScheduler 3-factor PressureVector & switching hysteresis...\n";

    cfr::AdaptiveMultiGpuScheduler sched;
    sched.setExperimentalMultiGpu(true);
    sched.setRequestedStrategy(cfr::SchedulerStrategy::Auto);

    // 1) Initial high compute + low transfer -> Adaptive AFR
    auto d1 = sched.evaluateWithPressures({0.82, 0.30, 0.35}, true);
    CFR_CHECK(d1.activeStrategy == cfr::SchedulerStrategy::AdaptiveAfr);
    CFR_CHECK(d1.activeStrategyDisplay.find("Adaptive AFR") != std::string::npos);

    // 2) Spike VRAM pressure to 0.85 -> hysteresis MUST hold AdaptiveAfr for 3 ticks before switching on tick 4!
    auto h1 = sched.evaluateWithPressures({0.50, 0.85, 0.35}, true);
    auto h2 = sched.evaluateWithPressures({0.50, 0.85, 0.35}, true);
    auto h3 = sched.evaluateWithPressures({0.50, 0.85, 0.35}, true);
    CFR_CHECK(h1.activeStrategy == cfr::SchedulerStrategy::AdaptiveAfr);
    CFR_CHECK(h2.activeStrategy == cfr::SchedulerStrategy::AdaptiveAfr);
    CFR_CHECK(h3.activeStrategy == cfr::SchedulerStrategy::AdaptiveAfr);

    auto sw = sched.evaluateWithPressures({0.50, 0.85, 0.35}, true);
    CFR_CHECK(sw.activeStrategy == cfr::SchedulerStrategy::CapacityMode);
    CFR_CHECK(sw.switchCount == 1);

    // 3) High transfer pressure (0.92) + low VRAM -> must fall back to Single GPU after hysteresis
    for (int i = 0; i < 4; ++i) {
        sw = sched.evaluateWithPressures({0.80, 0.20, 0.92}, true);
    }
    CFR_CHECK(sw.activeStrategy == cfr::SchedulerStrategy::SingleGpu);

    std::cout << "  PASS\n";
}

void testTotalTaskCostAndTemporalPolicy() {
    std::cout << "[Test 2] TotalTaskCost offload guard & TemporalDependencyPolicy::StrictSequential...\n";

    cfr::AdaptiveMultiGpuScheduler sched;
    sched.setExperimentalMultiGpu(true);

    cfr::TotalTaskCost cheapOffload{0.2, 1.0, 0.3, 2.0, 0.5}; // total = 4.0 ms < 7.0 ms
    CFR_CHECK(sched.shouldOffloadTask(7.0, cheapOffload, 0.40));
    CFR_CHECK(!sched.shouldOffloadTask(7.0, cheapOffload, 0.90)); // high transferPressure blocks offload!

    cfr::TotalTaskCost expensiveOffload{0.5, 4.0, 1.0, 2.5, 1.0}; // total = 9.0 ms >= 7.0 ms
    CFR_CHECK(!sched.shouldOffloadTask(7.0, expensiveOffload, 0.30));

    // TemporalDependencyPolicy::StrictSequential MUST forbid AFR even when requested manually!
    sched.setTemporalPolicy(cfr::TemporalDependencyPolicy::StrictSequential);
    sched.setRequestedStrategy(cfr::SchedulerStrategy::AdaptiveAfr);
    auto dec = sched.evaluateWithPressures({0.90, 0.25, 0.20}, true);
    CFR_CHECK(dec.activeStrategy == cfr::SchedulerStrategy::CapacityMode);

    std::cout << "  PASS\n";
}

void testFramePacerEmaAndDynamicAfrRatios() {
    std::cout << "[Test 3] FramePacer EMA & dynamic AFR cadence (1:1, 2:1, 3:1)...\n";

    cfr::FramePacer pacer;
    // Equal GPUs -> 1:1
    for (int i = 0; i < 10; ++i) {
        pacer.recordGpu0FrameMs(10.0);
        pacer.recordGpu1FrameMs(9.5, 1.5, 0.5); // 11.5 ms -> ratio 1.15 <= 1.25 -> 1:1
    }
    CFR_CHECK(pacer.computeOptimalRatio() == cfr::AfrRatio::Ratio1to1);

    // Moderately slower GPU 1 -> 2:1
    pacer.reset();
    for (int i = 0; i < 10; ++i) {
        pacer.recordGpu0FrameMs(10.0);
        pacer.recordGpu1FrameMs(12.0, 5.0, 1.0); // 18.0 ms -> ratio 1.80 -> 2:1
    }
    CFR_CHECK(pacer.computeOptimalRatio() == cfr::AfrRatio::Ratio2to1);
    CFR_CHECK(pacer.selectGpuForFrame(0, cfr::SchedulerStrategy::AdaptiveAfr) == 0);
    CFR_CHECK(pacer.selectGpuForFrame(1, cfr::SchedulerStrategy::AdaptiveAfr) == 0);
    CFR_CHECK(pacer.selectGpuForFrame(2, cfr::SchedulerStrategy::AdaptiveAfr) == 1);

    // Much slower GPU 1 -> 3:1
    pacer.reset();
    for (int i = 0; i < 10; ++i) {
        pacer.recordGpu0FrameMs(5.0);
        pacer.recordGpu1FrameMs(10.0, 8.0, 2.0); // 20.0 ms -> ratio 4.0 -> 3:1
    }
    CFR_CHECK(pacer.computeOptimalRatio() == cfr::AfrRatio::Ratio3to1);
    CFR_CHECK(pacer.pacedPresentIntervalMs() > 0.0);

    std::cout << "  PASS\n";
}

void testStrategyBenchmarkAndIpc() {
    std::cout << "[Test 4] Real TestRenderer Strategy Benchmark (Single / Classic AFR / Adaptive AFR / Capacity) & IPC...\n";

    cfr::HardwareManager hw;
    CFR_CHECK(hw.refresh());

    cfr::BasicVramManager vram;
    vram.syncHardwareTopology(hw.getGpus());

    cfr::TransferEngine transfer;
    CFR_CHECK(transfer.initialize(hw.getGpus()));

    cfr::TestRenderer renderer;
    CFR_CHECK(renderer.initialize(transfer.vulkanContext()));
    cfr::RenderConfig cfg;
    cfg.outputWidth = 1280;
    cfg.outputHeight = 720;
    cfg.fsrPreset = cfr::Fsr1Preset::Quality;
    cfg.shaderIterations = 32;
    renderer.setConfig(cfg);

    auto report = renderer.runStrategyBenchmarkSync(8);
    CFR_CHECK(report.completed);
    CFR_CHECK(report.rows.size() == 4);
    for (const auto& r : report.rows) {
        CFR_CHECK(r.avgFps > 0.0 && r.avgFrameTimeMs > 0.0);
        std::cout << "  [Strategy] " << r.modeName << " -> Avg=" << r.avgFps
                  << " FPS | 1%Low=" << r.low1PercentFps
                  << " | Transfer=" << r.transferCostMs << " ms\n";
    }

    cfr::GpuMonitor mon(hw);
    cfr::AdaptiveMultiGpuScheduler sched;
    sched.setExperimentalMultiGpu(true);
    cfr::NamedPipeServer server(hw, mon, vram, R"(\\.\pipe\CrossFireSchedTest)",
        &transfer, nullptr, nullptr, nullptr, &renderer, nullptr, &sched);

    auto setResp = server.handleRequestJson(R"({"cmd":"scheduler_set_strategy","strategy":"CapacityMode"})");
    CFR_CHECK(setResp.find("\"ok\":true") != std::string::npos);
    CFR_CHECK(setResp.find("\"activeStrategy\":") != std::string::npos);

    auto telResp = server.handleRequestJson(R"({"cmd":"get_telemetry"})");
    CFR_CHECK(telResp.find("\"scheduler\":") != std::string::npos);
    CFR_CHECK(telResp.find("\"computePressure\":") != std::string::npos);

    renderer.shutdown();
    transfer.shutdown();
    std::cout << "  PASS\n";
}

void testIntegratedGpuGuardAndMultiGpu4Scaling() {
    std::cout << "[Test 5] iGPU AFR guard (Discrete + Integrated) & 3-4 GPU topology scaling...\n";

    // 1) Discrete + Integrated: Auto mode must NEVER select AFR even under high compute + low transfer!
    cfr::AdaptiveMultiGpuScheduler sched;
    sched.setExperimentalMultiGpu(true);
    sched.setRequestedStrategy(cfr::SchedulerStrategy::Auto);
    cfr::PressureVector highComputeLowTransfer{0.92, 0.35, 0.15};
    auto d1 = sched.evaluateWithPressures(highComputeLowTransfer, /*secondaryAvailable=*/true, /*secondaryIsIntegrated=*/true);
    CFR_CHECK(d1.activeStrategy == cfr::SchedulerStrategy::SingleGpu);
    CFR_CHECK(d1.secondaryIsIntegrated == true);

    // Under high VRAM pressure (>= 72%), Auto with iGPU switches to CapacityMode (never AFR!)
    cfr::PressureVector highVram{0.85, 0.82, 0.25};
    cfr::SchedulerDecision dVram{};
    for (int i = 0; i < 5; ++i) {
        dVram = sched.evaluateWithPressures(highVram, true, true);
    }
    CFR_CHECK(dVram.activeStrategy == cfr::SchedulerStrategy::CapacityMode);

    // 2) 3 GPUs: 2 Discrete (R9 270X + R9 270X) + 1 Integrated (Intel HD 630)
    auto makeCard = [](cfr::GpuId id, const std::string& name, uint64_t vramGb, bool integrated) {
        cfr::GpuInfo g{};
        g.id = id;
        g.name = name;
        g.dedicatedVramBytes = vramGb * 1024ULL * 1024ULL * 1024ULL;
        g.isIntegrated = integrated;
        return g;
    };

    std::vector<cfr::GpuInfo> threeGpus = {
        makeCard(0, "Intel HD Graphics 630", 0, true),
        makeCard(1, "AMD Radeon R9 270X #1", 2, false),
        makeCard(2, "AMD Radeon R9 270X #2", 2, false)
    };
    auto sel3 = cfr::AdaptiveMultiGpuScheduler::selectOptimalGpuRoles(threeGpus);
    CFR_CHECK(sel3.totalGpuCount == 3);
    CFR_CHECK(sel3.discreteGpuCount == 2);
    CFR_CHECK(sel3.primaryGpuId == 1);
    CFR_CHECK(sel3.secondaryGpuId.has_value() && *sel3.secondaryGpuId == 2);
    CFR_CHECK(!sel3.secondaryIsIntegrated); // iGPU excluded from render pair!

    // 3) 4 GPUs: 4 Discrete GPUs -> Primary + Secondary + 2 extra discrete Capacity/Compute Assist pools
    std::vector<cfr::GpuInfo> fourGpus = {
        makeCard(0, "Discrete GPU 0 (8GB)", 8, false),
        makeCard(1, "Discrete GPU 1 (6GB)", 6, false),
        makeCard(2, "Discrete GPU 2 (4GB)", 4, false),
        makeCard(3, "Discrete GPU 3 (4GB)", 4, false)
    };
    auto sel4 = cfr::AdaptiveMultiGpuScheduler::selectOptimalGpuRoles(fourGpus);
    CFR_CHECK(sel4.totalGpuCount == 4);
    CFR_CHECK(sel4.discreteGpuCount == 4);
    CFR_CHECK(sel4.primaryGpuId == 0);
    CFR_CHECK(sel4.secondaryGpuId.has_value() && *sel4.secondaryGpuId == 1);
    CFR_CHECK(sel4.extraDiscreteAssistGpuIds.size() == 2);

    // 4) GameFpsMonitor QPC Present interval calculation (authentic FPS, 1% Low, 0.1% Low)
    cfr::GameFpsMonitor gfMon;
    constexpr int64_t kFreq = 10000000LL; // 10 MHz QPC
    int64_t t = 10000000LL;
    gfMon.recordPresentTimestampTicks(t, kFreq);
    for (int i = 0; i < 60; ++i) {
        // 58 frames at 10.0 ms (100 FPS) + 2 spike frames at 25.0 ms (40 FPS)
        double dtMs = (i == 20 || i == 45) ? 25.0 : 10.0;
        t += static_cast<int64_t>(dtMs * 10000.0);
        gfMon.recordPresentTimestampTicks(t, kFreq);
    }
    auto gfm = gfMon.getMetrics();
    CFR_CHECK(gfm.framesCaptured == 60);
    CFR_CHECK(gfm.avgFps > 90.0 && gfm.avgFps < 100.0);
    CFR_CHECK(gfm.low1PercentFps > 39.0 && gfm.low1PercentFps < 41.0);
    std::cout << "  [iGPU Guard + 3/4-GPU + ETW QPC] AvgFPS=" << gfm.avgFps
              << " | 1%Low=" << gfm.low1PercentFps << "\n";
    std::cout << "  PASS\n";
}

void testUniversalGameClassificationAndMultiProviderEtw() {
    std::cout << "[Test 6] Universal game process filtering, API classification & DXGI/D3D9/DWM ETW switching...\n";

    // 1) Blacklisted browsers/system apps must NEVER be classified as games even if fullscreen with d3d11.dll
    CFR_CHECK(!cfr::GameFpsMonitor::isLikelyGameProcess("chrome.exe", "C:\\Program Files\\Google\\Chrome\\chrome.exe", {"d3d11.dll", "dxgi.dll"}, true, 25.0));
    CFR_CHECK(!cfr::GameFpsMonitor::isLikelyGameProcess("explorer.exe", "C:\\Windows\\explorer.exe", {"d3d11.dll"}, true, 15.0));
    CFR_CHECK(!cfr::GameFpsMonitor::isLikelyGameProcess("CrossFireControlCenter.exe", "G:\\CrossFireControlCenter.exe", {"d3d9.dll"}, true, 10.0));

    // 2) Real games (DX12 / Vulkan / DX9 / OpenGL) MUST be detected
    CFR_CHECK(cfr::GameFpsMonitor::isLikelyGameProcess("Cyberpunk2077.exe", "D:\\SteamLibrary\\steamapps\\common\\Cyberpunk 2077\\bin\\x64\\Cyberpunk2077.exe", {"d3d12.dll", "dxgi.dll"}, false, 0.0));
    CFR_CHECK(cfr::GameFpsMonitor::isLikelyGameProcess("DOOMEternalx64vk.exe", "C:\\Games\\Doom\\DOOMEternalx64vk.exe", {"vulkan-1.dll"}, true, 40.0));
    CFR_CHECK(cfr::GameFpsMonitor::isLikelyGameProcess("hl2.exe", "C:\\Games\\HL2\\hl2.exe", {"d3d9.dll"}, true, 20.0));
    CFR_CHECK(!cfr::GameFpsMonitor::isLikelyGameProcess("notepad.exe", "C:\\Windows\\notepad.exe", {"kernel32.dll"}, false, 0.0));

    // 3) Graphics API classification priority
    CFR_CHECK(cfr::GameFpsMonitor::classifyGraphicsApi({"dxgi.dll", "d3d12.dll"}) == "DX12");
    CFR_CHECK(cfr::GameFpsMonitor::classifyGraphicsApi({"vulkan-1.dll", "dxgi.dll"}) == "Vulkan");
    CFR_CHECK(cfr::GameFpsMonitor::classifyGraphicsApi({"d3d11.dll", "dxgi.dll"}) == "DX11");
    CFR_CHECK(cfr::GameFpsMonitor::classifyGraphicsApi({"d3d9.dll"}) == "DX9");
    CFR_CHECK(cfr::GameFpsMonitor::classifyGraphicsApi({"opengl32.dll"}) == "OpenGL");

    // 4) ETW provider priority & switching: DXGI suppresses DWM fallback; D3D9 & DWM fallback work cleanly when active
    cfr::GameFpsMonitor mon;
    constexpr int64_t kFreq = 10000000LL;
    int64_t t = 10000000LL;
    for (int i = 0; i < 12; ++i) {
        mon.recordPresentTimestampTicks(t, kFreq, cfr::EtwFpsProvider::Dxgi);
        // Interleaved DWM event 2ms later MUST be ignored while DXGI is active (no FPS inflation!)
        mon.recordPresentTimestampTicks(t + 20000LL, kFreq, cfr::EtwFpsProvider::DwmFallback);
        t += 166667LL; // 60 FPS
    }
    auto mDxgi = mon.getMetrics();
    CFR_CHECK(mDxgi.activeProvider == "DXGI");
    CFR_CHECK(mDxgi.avgFps > 58.0 && mDxgi.avgFps < 62.0);

    // Switch to D3D9 cleanly
    t += 500000LL;
    for (int i = 0; i < 10; ++i) {
        mon.recordPresentTimestampTicks(t, kFreq, cfr::EtwFpsProvider::D3d9);
        t += 100000LL; // 100 FPS
    }
    auto mD3d9 = mon.getMetrics();
    CFR_CHECK(mD3d9.activeProvider == "D3D9");
    CFR_CHECK(mD3d9.instantFps > 95.0 && mD3d9.instantFps < 105.0);

    // After >1.5s without direct DXGI/D3D9 events, DWM fallback seamlessly activates (OpenGL/borderless)
    t += 20000000LL; // +2.0s
    for (int i = 0; i < 10; ++i) {
        mon.recordPresentTimestampTicks(t, kFreq, cfr::EtwFpsProvider::DwmFallback);
        t += 166667LL; // 60 FPS
    }
    auto mDwm = mon.getMetrics();
    CFR_CHECK(mDwm.activeProvider == "DWM");
    CFR_CHECK(mDwm.instantFps > 58.0 && mDwm.instantFps < 62.0);

    std::cout << "  PASS\n";
}

void testHonestDefaultPublishesSingleGpu() {
    std::cout << "[Test 0] Default (non-experimental) scheduler never advertises AFR/Capacity as active...\n";
    cfr::AdaptiveMultiGpuScheduler sched;
    sched.setExperimentalMultiGpu(false);
    sched.setRequestedStrategy(cfr::SchedulerStrategy::Auto);
    auto d = sched.evaluateWithPressures({0.82, 0.30, 0.35}, true);
    CFR_CHECK(d.activeStrategy == cfr::SchedulerStrategy::SingleGpu);
    CFR_CHECK(d.afrRatio == cfr::AfrRatio::Disabled);
    sched.setRequestedStrategy(cfr::SchedulerStrategy::ClassicAfr1to1);
    auto m = sched.evaluateWithPressures({0.5, 0.3, 0.3}, true);
    CFR_CHECK(m.activeStrategy == cfr::SchedulerStrategy::SingleGpu);
    std::cout << "  PASS\n";
}


// ---- Measured mode trial (real FPS decides, not thresholds) ----
struct FpsModel {
    double baseAvg = 100, baseLow = 80;      // Single GPU numbers
    double afrAvg = 100, afrLow = 80;        // candidate numbers
    double sceneFactor = 1.0;                // scales both (load change)
    double lowNoise = 0.0;
};

// Runs the controller for durationMs of simulated time, feeding it the FPS of whatever mode it currently requests.
uint64_t simulate(cfr::ModeTrialController& c, const FpsModel& m, uint64_t t0, uint64_t durationMs, uint64_t stepMs = 250) {
    uint64_t t = t0;
    for (; t < t0 + durationMs; t += stepMs) {
        const bool cand = c.requestedMode() != cfr::SchedulerStrategy::SingleGpu;
        const double avg = (cand ? m.afrAvg : m.baseAvg) * m.sceneFactor;
        const double low = (cand ? m.afrLow : m.baseLow) * m.sceneFactor;
        c.onFpsSample(t, avg, low);
    }
    return t;
}

void testMeasuredModeTrial() {
    std::cout << "[Test 8] Measured mode trial: pick by real FPS, 10% gain rule, 1% Low guard, rollback, re-trial...\n";
    using cfr::SchedulerStrategy;
    using cfr::TrialPhase;

    // 0) Disabled: never leaves Single GPU.
    {
        cfr::ModeTrialController c;
        simulate(c, FpsModel{}, 0, 60000);
        CFR_CHECK(c.status().phase == TrialPhase::Disabled && c.requestedMode() == SchedulerStrategy::SingleGpu);
        CFR_CHECK(c.status().trialCount == 0);
    }

    // 1) Candidate really faster (+60%): adopted.
    {
        cfr::ModeTrialController c;
        c.setEnabled(true);
        FpsModel m; m.afrAvg = 160; m.afrLow = 120;
        simulate(c, m, 1000, 30000);
        auto st = c.status();
        CFR_CHECK(st.phase == TrialPhase::Decided && st.chosenMode == SchedulerStrategy::AdaptiveAfr);
        CFR_CHECK(st.gainPct > 55.0 && st.gainPct < 65.0 && st.trialCount == 1);
        CFR_CHECK(st.baselineAvgFps > 99.0 && st.candidateAvgFps > 159.0);
        CFR_CHECK(st.lastTrialAtMs > 0 && !st.summary.empty());
        std::cout << "  +60%: " << st.summary << "\n";
    }

    // 2) Only +5%: below the 10% rule -> stays on Single GPU (honest: no gain, no AFR).
    {
        cfr::ModeTrialController c;
        c.setEnabled(true);
        FpsModel m; m.afrAvg = 105; m.afrLow = 84;
        simulate(c, m, 1000, 30000);
        CFR_CHECK(c.status().chosenMode == SchedulerStrategy::SingleGpu && c.requestedMode() == SchedulerStrategy::SingleGpu);
        CFR_CHECK(c.status().gainPct > 4.0 && c.status().gainPct < 6.0);
    }

    // 3) Faster on average but 1% Low collapses (microstutter): rejected.
    {
        cfr::ModeTrialController c;
        c.setEnabled(true);
        FpsModel m; m.afrAvg = 140; m.afrLow = 50;
        simulate(c, m, 1000, 30000);
        CFR_CHECK(c.status().chosenMode == SchedulerStrategy::SingleGpu);
        CFR_CHECK(c.status().summary.find("1% Low") != std::string::npos);
    }

    // 4) Candidate slower than Single (this PC: iGPU as second card): never adopted.
    {
        cfr::ModeTrialController c;
        c.setEnabled(true);
        FpsModel m; m.afrAvg = 60; m.afrLow = 40;
        simulate(c, m, 1000, 30000);
        CFR_CHECK(c.status().chosenMode == SchedulerStrategy::SingleGpu && c.status().gainPct < 0.0);
    }

    // 5) Adopted candidate later collapses: rolled back to Single GPU.
    {
        cfr::ModeTrialController c;
        c.setEnabled(true);
        FpsModel m; m.afrAvg = 160; m.afrLow = 120;
        uint64_t t = simulate(c, m, 1000, 30000);
        CFR_CHECK(c.status().chosenMode == SchedulerStrategy::AdaptiveAfr);
        m.afrAvg = 70; m.afrLow = 40;                    // the candidate degrades (e.g. thermal / bus problem)
        simulate(c, m, t, 12000);
        CFR_CHECK(c.status().chosenMode == SchedulerStrategy::SingleGpu && c.status().rollbackCount >= 1);
        std::cout << "  rollback: " << c.status().summary << "\n";
    }

    // 6) Scene change (load drops by 45%) triggers a new trial, but not before the hold time (hysteresis).
    {
        cfr::ModeTrialController c;
        c.setEnabled(true);
        FpsModel m; m.afrAvg = 160; m.afrLow = 120;
        uint64_t t = simulate(c, m, 1000, 20000);
        const uint64_t trials = c.status().trialCount;
        CFR_CHECK(trials == 1);
        m.sceneFactor = 0.55;
        t = simulate(c, m, t, 4000);                       // inside the 30 s hold: no new trial yet
        CFR_CHECK(c.status().trialCount == trials);
        t = simulate(c, m, t, 40000);
        CFR_CHECK(c.status().trialCount >= 2);
    }

    // 7) No frames (game closed) restarts the window instead of deciding on garbage.
    {
        cfr::ModeTrialController c;
        c.setEnabled(true);
        FpsModel m; m.afrAvg = 160; m.afrLow = 120;
        uint64_t t = simulate(c, m, 1000, 4000);
        for (int i = 0; i < 8; ++i) { c.onFpsSample(t, 0.0, 0.0); t += 250; }
        CFR_CHECK(c.status().phase == TrialPhase::Idle && c.requestedMode() == SchedulerStrategy::SingleGpu);
        CFR_CHECK(c.status().trialCount == 0);
    }

    // 8) Scheduler integration: not experimental -> never trials; experimental + second GPU -> trial drives the decision.
    {
        cfr::AdaptiveMultiGpuScheduler sched;                 // honest default
        cfr::PressureVector pv{0.9, 0.2, 0.1};
        for (int i = 0; i < 40; ++i) { sched.observeGameFps(1000 + i * 250, 100, 80); sched.evaluateWithPressures(pv, true, false); }
        CFR_CHECK(sched.getLastDecision().activeStrategy == cfr::SchedulerStrategy::SingleGpu);
        CFR_CHECK(sched.getTrialStatus().trialCount == 0);

        cfr::AdaptiveMultiGpuScheduler lab;
        lab.setExperimentalMultiGpu(true);
        lab.evaluateWithPressures(pv, true, false);           // learns that a second GPU exists
        uint64_t t = 1000;
        bool sawCandidate = false;
        for (int i = 0; i < 160; ++i, t += 250) {
            auto dec = lab.getLastDecision();
            const bool cand = dec.activeStrategy != cfr::SchedulerStrategy::SingleGpu;
            sawCandidate = sawCandidate || cand;
            lab.observeGameFps(t, cand ? 170.0 : 100.0, cand ? 130.0 : 80.0);
            lab.evaluateWithPressures(pv, true, false);
        }
        auto dec = lab.getLastDecision();
        CFR_CHECK(sawCandidate);                              // the candidate was actually tried
        CFR_CHECK(dec.activeStrategy == cfr::SchedulerStrategy::AdaptiveAfr);
        CFR_CHECK(dec.trialGainPct > 60.0 && dec.trialCount == 1 && dec.trialBaselineFps > 99.0);
        std::cout << "  scheduler: " << dec.trialSummary << "\n";
    }
    std::cout << "  PASS\n";
}

} // namespace

int main() {
    std::cout << "=== CrossFire Reborn Adaptive Multi-GPU Scheduler Tests ===\n";

    testHonestDefaultPublishesSingleGpu();

    testThreeFactorPressureAndHysteresis();
    testTotalTaskCostAndTemporalPolicy();
    testFramePacerEmaAndDynamicAfrRatios();
    testStrategyBenchmarkAndIpc();
    testIntegratedGpuGuardAndMultiGpu4Scaling();
    testUniversalGameClassificationAndMultiProviderEtw();
    testMeasuredModeTrial();

    std::cout << "=== ALL ADAPTIVE SCHEDULER TESTS PASSED ===\n";
    return 0;
}
