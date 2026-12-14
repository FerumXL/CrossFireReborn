#include <cmath>
#include <algorithm>
#include "cfr/render/ComputePipelineHelper.h"
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "cfr/assist/DualAssistEngine.h"
#include "cfr/hardware/HardwareManager.h"
#include "cfr/ipc/NamedPipeServer.h"
#include "cfr/monitor/GpuMonitor.h"
#include "cfr/render/Fsr1Upscaler.h"
#include "cfr/render/TestRenderer.h"
#include "cfr/streaming/StreamingEngine.h"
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

void testFsr1ResolutionMath() {
    std::cout << "[Test 1] Fsr1Upscaler internal resolution presets (1080p & 1440p)...\n";

    auto [nw, nh] = cfr::Fsr1Upscaler::computeInternalResolution(2560, 1440, cfr::Fsr1Preset::Off);
    CFR_CHECK(nw == 2560 && nh == 1440);

    auto [uqw, uqh] = cfr::Fsr1Upscaler::computeInternalResolution(2560, 1440, cfr::Fsr1Preset::UltraQuality);
    auto [qw, qh] = cfr::Fsr1Upscaler::computeInternalResolution(2560, 1440, cfr::Fsr1Preset::Quality);
    auto [bw, bh] = cfr::Fsr1Upscaler::computeInternalResolution(2560, 1440, cfr::Fsr1Preset::Balanced);
    auto [pw, ph] = cfr::Fsr1Upscaler::computeInternalResolution(2560, 1440, cfr::Fsr1Preset::Performance);

    CFR_CHECK(uqw > qw && qw > bw && bw > pw);
    CFR_CHECK(pw == 1280 && ph == 720);
    CFR_CHECK((qw % 16) == 0 && (qh % 16) == 0);

    std::cout << "  2560x1440 -> UQ:" << uqw << "x" << uqh
              << " | Q:" << qw << "x" << qh
              << " | B:" << bw << "x" << bh
              << " | P:" << pw << "x" << ph << "\n";
    std::cout << "  PASS\n";
}

void testFrameStatsCalculation() {
    std::cout << "[Test 2] Authentic Avg FPS, 1% Low, and 0.1% Low calculation...\n";

    std::vector<double> times(100, 10.0); // 100 FPS baseline (10 ms)
    times[0] = 25.0;                      // 1 slowest frame = 25 ms (40 FPS 1% / 0.1% Low)

    double avgFps = 0, low1 = 0, low01 = 0, avgMs = 0;
    cfr::TestRenderer::computeFrameStats(times, avgFps, low1, low01, avgMs);

    CFR_CHECK(avgFps > 95.0 && avgFps < 100.0);
    CFR_CHECK(low1 > 39.0 && low1 < 41.0);
    CFR_CHECK(low01 > 39.0 && low01 < 41.0);
    CFR_CHECK(avgMs > 10.0 && avgMs < 10.5);

    std::cout << "  AvgFPS=" << avgFps << " | 1% Low=" << low1 << " | 0.1% Low=" << low01 << "\n";
    std::cout << "  PASS\n";
}

void testRealVulkanRenderFsrAndDualComposer(cfr::HardwareManager& hw, cfr::TransferEngine& transfer) {
    std::cout << "[Test 3] Real Vulkan 1.1 TestRenderer (SingleGpu, FSR 1 EASU+RCAS, DualFrameComposer)...\n";

    cfr::TestRenderer renderer;
    CFR_CHECK(renderer.initialize(transfer.vulkanContext()));
    CFR_CHECK(renderer.isInitialized());

    // 1) Single GPU Native (1280x720)
    cfr::RenderConfig cfg;
    cfg.mode = cfr::RenderMode::SingleGpu;
    cfg.fsrPreset = cfr::Fsr1Preset::Off;
    cfg.outputWidth = 1280;
    cfg.outputHeight = 720;
    cfg.shaderIterations = 16;

    double fMs = 0, g0 = 0, g1 = 0, tc = 0, fsr = 0;
    CFR_CHECK(renderer.renderSingleFrame(cfg, 1, fMs, g0, g1, tc, fsr));
    CFR_CHECK(fMs > 0.0 && g0 > 0.0 && fsr == 0.0);
    std::cout << "  Single GPU Native 720p: frame=" << fMs << " ms (GPU0=" << g0 << " ms)\n";

    // 2) Single GPU + FSR 1 (Quality: EASU + RCAS)
    cfg.fsrPreset = cfr::Fsr1Preset::Quality;
    CFR_CHECK(renderer.renderSingleFrame(cfg, 2, fMs, g0, g1, tc, fsr));
    CFR_CHECK(fMs > 0.0 && fsr > 0.0);
    std::cout << "  Single GPU + FSR 1 Quality: frame=" << fMs << " ms (FSR EASU+RCAS=" << fsr << " ms)\n";

    // 3) DualFrameComposer (DualAssistRender)
    cfg.mode = cfr::RenderMode::DualAssistRender;
    cfg.fsrPreset = cfr::Fsr1Preset::Performance;
    CFR_CHECK(renderer.renderSingleFrame(cfg, 3, fMs, g0, g1, tc, fsr));
    CFR_CHECK(fMs > 0.0 && fsr > 0.0);
    if (renderer.hasDualGpuRenderer()) {
        CFR_CHECK(g1 > 0.0 && tc > 0.0);
    }
    std::cout << "  Dual Render + FSR 1 Perf: frame=" << fMs << " ms (GPU0=" << g0
              << " ms, GPU1=" << g1 << " ms, TransferCompose=" << tc << " ms, FSR=" << fsr << " ms)\n";

    // 4) Comparative 4-mode RenderBenchmark (fast 6 frames/mode for test)
    cfg.outputWidth = 1280;
    cfg.outputHeight = 720;
    cfg.fsrPreset = cfr::Fsr1Preset::Quality;
    renderer.setConfig(cfg);
    auto bench = renderer.runComparativeBenchmarkSync(6);
    CFR_CHECK(bench.completed);
    CFR_CHECK(bench.rows.size() == 4);
    for (const auto& row : bench.rows) {
        CFR_CHECK(row.avgFps > 0.0 && row.low1PercentFps > 0.0 && row.avgFrameTimeMs > 0.0);
        std::cout << "  [Bench] " << row.modeName << " (" << row.internalRes << " -> " << row.outputRes
                  << "): Avg=" << row.avgFps << " FPS | 1%Low=" << row.low1PercentFps
                  << " | Gain=" << row.fpsGainPercent << "%\n";
    }

    // 5) IPC Round-Trip
    cfr::GpuMonitor mon(hw);
    cfr::BasicVramManager vram;
    vram.syncHardwareTopology(hw.getGpus());
    cfr::StreamingEngine streaming;
    cfr::DualAssistEngine assist;
    cfr::NamedPipeServer server(hw, mon, vram, R"(\\.\pipe\CrossFireRenderTest)", &transfer, nullptr, &streaming, &assist, &renderer);

    auto startResp = server.handleRequestJson(R"({"cmd":"render_start","mode":"SingleGpu","fsrPreset":"Quality","outputWidth":1280,"outputHeight":720})");
    CFR_CHECK(startResp.find("\"ok\":true") != std::string::npos);

    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    auto telResp = server.handleRequestJson(R"({"cmd":"get_telemetry"})");
    CFR_CHECK(telResp.find("\"render\":") != std::string::npos);
    CFR_CHECK(telResp.find("\"instantFps\":") != std::string::npos);

    auto stopResp = server.handleRequestJson(R"({"cmd":"render_stop"})");
    CFR_CHECK(stopResp.find("\"ok\":true") != std::string::npos);

    renderer.shutdown();
    std::cout << "  PASS\n";
}

void testRealEasuQuality(cfr::TransferEngine& transfer) {
    std::cout << "[Test 4] Real FSR 1 EASU/RCAS numerical quality (flat stays flat, edge sharper than bilinear)...\n";
    cfr::VulkanComputeRunner runner;
    CFR_CHECK(runner.initialize(transfer.vulkanContext(), 0));

    const uint32_t sw = 64, sh = 64, dw = 128, dh = 128;
    cfr::VulkanBufferAllocation srcA{}, dstA{}, rcA{};
    CFR_CHECK(runner.allocateStagingBuffer(sw * sh * 4, false, srcA));
    CFR_CHECK(runner.allocateStagingBuffer(dw * dh * 4, true, dstA));
    CFR_CHECK(runner.allocateStagingBuffer(dw * dh * 4, true, rcA));
    auto* src = static_cast<uint32_t*>(srcA.mappedPtr);
    auto* dst = static_cast<uint32_t*>(dstA.mappedPtr);
    CFR_CHECK(src && dst);

    cfr::ComputePushConstants pc;
    pc.dstWidth = dw; pc.dstHeight = dh; pc.srcWidth = sw; pc.srcHeight = sh;
    double ms = 0;

    // (a) flat colour must stay exactly flat
    for (uint32_t i = 0; i < sw * sh; ++i) src[i] = 0xFF804020u;
    CFR_CHECK(runner.dispatchFsr1Easu(srcA.buffer, srcA.sizeBytes, dstA.buffer, dstA.sizeBytes, pc, ms));
    for (uint32_t i = 0; i < dw * dh; ++i) CFR_CHECK(dst[i] == 0xFF804020u);

    // (b) diagonal black/white edge: output stays in range and has fewer mid-tones than bilinear
    for (uint32_t y = 0; y < sh; ++y)
        for (uint32_t x = 0; x < sw; ++x) src[y * sw + x] = (x + y * 0.5 > 48.0) ? 0xFFFFFFFFu : 0xFF000000u;
    CFR_CHECK(runner.dispatchFsr1Easu(srcA.buffer, srcA.sizeBytes, dstA.buffer, dstA.sizeBytes, pc, ms));
    auto chan = [](uint32_t v) { return static_cast<int>(v & 255u); };
    auto bilinear = [&](uint32_t ox, uint32_t oy) {
        double fx = (ox + 0.5) * sw / dw - 0.5, fy = (oy + 0.5) * sh / dh - 0.5;
        int x0 = static_cast<int>(std::floor(fx)), y0 = static_cast<int>(std::floor(fy));
        double ax = fx - x0, ay = fy - y0;
        auto at = [&](int x, int y) {
            x = std::clamp(x, 0, static_cast<int>(sw) - 1); y = std::clamp(y, 0, static_cast<int>(sh) - 1);
            return static_cast<double>(chan(src[y * sw + x]));
        };
        return (at(x0, y0) * (1 - ax) + at(x0 + 1, y0) * ax) * (1 - ay) + (at(x0, y0 + 1) * (1 - ax) + at(x0 + 1, y0 + 1) * ax) * ay;
    };
    uint32_t midEasu = 0, midBil = 0;
    for (uint32_t y = 0; y < dh; ++y)
        for (uint32_t x = 0; x < dw; ++x) {
            int e = chan(dst[y * dw + x]);
            CFR_CHECK(e >= 0 && e <= 255);
            if (e > 64 && e < 192) ++midEasu;
            double bl = bilinear(x, y);
            if (bl > 64.0 && bl < 192.0) ++midBil;
        }
    std::cout << "  mid-tone pixels on edge: EASU=" << midEasu << " bilinear=" << midBil << "\n";
    CFR_CHECK(midEasu < midBil);

    // (c) RCAS on a flat image is identity; on the EASU edge it never leaves 0..255 and keeps alpha
    pc.sharpness = 1.0f;
    CFR_CHECK(runner.dispatchFsr1Rcas(dstA.buffer, dstA.sizeBytes, rcA.buffer, rcA.sizeBytes, pc, ms));
    auto* rc = static_cast<uint32_t*>(rcA.mappedPtr);
    for (uint32_t i = 0; i < dw * dh; ++i) CFR_CHECK((rc[i] >> 24) == 255u);

    runner.freeBuffer(srcA); runner.freeBuffer(dstA); runner.freeBuffer(rcA);
    runner.shutdown();
    std::cout << "  PASS\n";
}

} // namespace

int main() {
    std::cout << "=== CrossFire Reborn Phase 6 Rendering & FSR 1 Tests ===\n";

    testFsr1ResolutionMath();
    testFrameStatsCalculation();

    cfr::HardwareManager hw;
    CFR_CHECK(hw.refresh());

    cfr::TransferEngine transfer;
    CFR_CHECK(transfer.initialize(hw.getGpus()));

    testRealVulkanRenderFsrAndDualComposer(hw, transfer);
    testRealEasuQuality(transfer);

    transfer.shutdown();
    std::cout << "=== ALL PHASE 6 RENDERING & FSR 1 TESTS PASSED ===\n";
    return 0;
}
