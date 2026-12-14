#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

#include "cfr/assist/DualAssistEngine.h"
#include "cfr/diagnostics/DiagnosticsRunner.h"
#include "cfr/hardware/HardwareManager.h"
#include "cfr/ipc/NamedPipeServer.h"
#include "cfr/monitor/GpuMonitor.h"
#include "cfr/render/TestRenderer.h"
#include "cfr/streaming/StreamingEngine.h"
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

int main(int argc, char** argv) {
    bool extendedSoak = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--soak") {
            extendedSoak = true;
        }
    }

    const uint32_t leakCycles = extendedSoak ? 40u : 20u;
    const uint32_t soakSecs = extendedSoak ? 45u : 12u;
    const uint32_t benchFrames = extendedSoak ? 25u : 15u;

    std::cout << "=== CrossFire Reborn Phase 7 Full Testing & Diagnostics Suite ===\n";
    std::cout << "  Mode: " << (extendedSoak ? "Extended --soak" : "Standard CI")
              << " (leakCycles=" << leakCycles << ", soakSecs=" << soakSecs << "s)\n";

    cfr::HardwareManager hw;
    CFR_CHECK(hw.refresh());

    cfr::BasicVramManager vram;
    vram.syncHardwareTopology(hw.getGpus());

    cfr::TransferEngine transfer;
    CFR_CHECK(transfer.initialize(hw.getGpus()));
    cfr::TransferBenchmark transferBench(transfer);

    cfr::StreamingEngine streaming;
    cfr::DualAssistEngine assist;
    cfr::TestRenderer renderer;
    CFR_CHECK(renderer.initialize(transfer.vulkanContext()));

    cfr::GpuMonitor monitor(hw);
    auto snap = monitor.sampleOnce();
    vram.updateFromTelemetry(snap);

    cfr::DiagnosticsRunner diag(hw, monitor, vram, transfer, streaming, assist, renderer);
    auto report = diag.runSync(leakCycles, soakSecs, benchFrames);

    std::cout << "[Stage 1] Stress: " << report.stress.summary << "\n";
    std::cout << "[Stage 2] Leaks:  " << report.leaks.summary << "\n";
    std::cout << "[Stage 3] Soak:   " << report.soak.summary << "\n";
    std::cout << "[Stage 4] Bench:  " << report.comparison.summaryVerdict << "\n";
    std::cout << "[Reports] JSON:   " << report.reportJsonPath << "\n";
    std::cout << "[Reports] MD:     " << report.reportMarkdownPath << "\n";

    CFR_CHECK(report.completed);
    CFR_CHECK(report.stress.passed);
    CFR_CHECK(report.leaks.passed);
    CFR_CHECK(report.soak.passed);
    CFR_CHECK(report.comparison.completed);
    CFR_CHECK(report.comparison.rows.size() == 4);
    CFR_CHECK(!report.reportJsonPath.empty());
    CFR_CHECK(!report.reportMarkdownPath.empty());

    // Verify NamedPipeServer diagnostics IPC round-trip
    cfr::NamedPipeServer server(hw, monitor, vram, R"(\\.\pipe\CrossFirePhase7Test)",
        &transfer, &transferBench, &streaming, &assist, &renderer, &diag);
    auto getResp = server.handleRequestJson(R"({"cmd":"diagnostics_get_report"})");
    CFR_CHECK(getResp.find("\"ok\":true") != std::string::npos);
    CFR_CHECK(getResp.find("\"report\":") != std::string::npos);

    renderer.shutdown();
    transfer.shutdown();

    std::cout << "=== ALL PHASE 7 TESTING & DIAGNOSTICS CHECKS PASSED ===\n";
    return 0;
}
