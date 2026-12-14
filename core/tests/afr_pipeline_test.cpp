// AFR pipeline correctness on the test scene: ordering, no lost/duplicated frames, pixel equality with Single GPU,
// watchdog fallback to Single GPU. Real Vulkan on the machine's GPUs (the second GPU may be an iGPU: this checks
// correctness, NOT scaling).
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>

#include "cfr/diagnostics/DualGpuMeasure.h"
#include "cfr/hardware/HardwareManager.h"
#include "cfr/render/AfrPipeline.h"
#include "cfr/render/ComputePipelineHelper.h"
#include "cfr/render/SplitRender.h"
#include "cfr/transfer/TransferEngine.h"

#define CFR_CHECK(cond)                                                                           \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            std::cerr << "CHECK FAILED at line " << __LINE__ << ": " << #cond << "\n";            \
            std::exit(1);                                                                         \
        }                                                                                         \
    } while (0)

namespace {

struct Diff { int maxChannel = 0; double meanChannel = 0; uint64_t differingPixels = 0; };

Diff compare(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
    Diff d;
    CFR_CHECK(a.size() == b.size());
    uint64_t sum = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i] == b[i]) continue;
        d.differingPixels++;
        for (int sh = 0; sh < 32; sh += 8) {
            int x = static_cast<int>((a[i] >> sh) & 0xFF), y = static_cast<int>((b[i] >> sh) & 0xFF);
            d.maxChannel = std::max(d.maxChannel, std::abs(x - y));
            sum += static_cast<uint64_t>(std::abs(x - y));
        }
    }
    d.meanChannel = a.empty() ? 0.0 : static_cast<double>(sum) / (static_cast<double>(a.size()) * 4.0);
    return d;
}

// Renders `count` frames through the pipeline with a bounded number of frames in flight; returns pixels in delivery order.
std::vector<std::vector<uint32_t>> runFrames(cfr::AfrPipeline& p, uint32_t count, std::vector<uint32_t>& order) {
    std::vector<std::vector<uint32_t>> frames;
    uint32_t next = 0;
    while (frames.size() < count) {
        while (next < count && p.submit(next)) ++next;
        uint32_t idx = 0;
        std::vector<uint32_t> px;
        CFR_CHECK(p.collectNext(idx, &px));
        order.push_back(idx);
        frames.push_back(std::move(px));
    }
    return frames;
}

} // namespace

int main() {
    std::cout << "=== CrossFire Reborn AFR pipeline tests (test scene, real Vulkan) ===\n";
    cfr::HardwareManager hw;
    CFR_CHECK(hw.refresh());
    cfr::TransferEngine transfer;
    CFR_CHECK(transfer.initialize(hw.getGpus()));
    const auto& ctx = transfer.vulkanContext();

    cfr::VulkanComputeRunner gpu0, gpu1;
    CFR_CHECK(gpu0.initialize(ctx, 0));
    const bool haveGpu1 = ctx.hasSecondary() && gpu1.initialize(ctx, 1);
    std::cout << "  GPU 0: " << gpu0.deviceName() << " | GPU 1: " << (haveGpu1 ? gpu1.deviceName() : std::string("<none>")) << "\n";

    cfr::AfrPipelineOptions opt;
    opt.width = 640;
    opt.height = 360;
    opt.shaderIterations = 16;
    opt.slots = 3;
    opt.watchdogMs = 400;
    const uint32_t N = 24;

    // Reference: everything on GPU 0 (Single GPU).
    std::vector<uint32_t> refOrder;
    std::vector<std::vector<uint32_t>> ref;
    {
        cfr::AfrPipeline single;
        CFR_CHECK(single.initialize(gpu0, nullptr, opt));
        ref = runFrames(single, N, refOrder);
        auto st = single.stats();
        CFR_CHECK(st.gpu1Frames == 0 && st.gpu0Frames == N && st.fallbackFrames == 0);
    }

    std::cout << "[AFR 1] ordering, no lost/duplicated frames, pixel equality with Single GPU...\n";
    if (!haveGpu1) {
        std::cout << "  SKIP: only one Vulkan GPU on this machine\n";
    } else {
        cfr::AfrPipeline afr;
        CFR_CHECK(afr.initialize(gpu0, &gpu1, opt));
        std::vector<uint32_t> order;
        auto frames = runFrames(afr, N, order);
        auto st = afr.stats();
        for (uint32_t i = 0; i < N; ++i) CFR_CHECK(order[i] == i);     // strictly in order, none skipped, none repeated
        CFR_CHECK(st.delivered == N && st.lostFrames == 0 && st.duplicatedFrames == 0);
        CFR_CHECK(st.gpu0Frames == N / 2 && st.gpu1Frames == N / 2 && st.fallbackFrames == 0 && !st.gpu1Disabled);

        int worstGpu0 = 0, worstGpu1 = 0;
        double meanGpu1 = 0;
        uint64_t diffPx = 0;
        for (uint32_t i = 0; i < N; ++i) {
            Diff d = compare(frames[i], ref[i]);
            if (i % 2 == 0) worstGpu0 = std::max(worstGpu0, d.maxChannel);
            else { worstGpu1 = std::max(worstGpu1, d.maxChannel); meanGpu1 = std::max(meanGpu1, d.meanChannel); diffPx += d.differingPixels; }
        }
        std::cout << "  frames=" << st.delivered << " gpu0=" << st.gpu0Frames << " gpu1=" << st.gpu1Frames
                  << " | GPU1 render avg=" << st.avgGpu1RenderMs << " ms, transfer avg=" << st.avgGpu1TransferMs
                  << " ms (max " << st.maxGpu1TransferMs << " ms)\n";
        std::cout << "  vs Single GPU: GPU0 frames max channel diff=" << worstGpu0
                  << " | GPU1 frames max channel diff=" << worstGpu1 << " (mean " << meanGpu1 << ", differing pixels=" << diffPx << ")\n";
        CFR_CHECK(worstGpu0 == 0);   // same GPU, same shader: must be bit-identical
        // Different GPUs may round float math differently, but the picture must be visually identical.
        CFR_CHECK(worstGpu1 <= 8);
        std::cout << "  PASS\n";
    }

    std::cout << "[AFR 2] watchdog: GPU 1 error -> Single GPU fallback, no frame lost...\n";
    if (haveGpu1) {
        cfr::AfrPipeline afr;
        CFR_CHECK(afr.initialize(gpu0, &gpu1, opt));
        afr.injectGpu1Failure(true);
        std::vector<uint32_t> order;
        auto frames = runFrames(afr, N, order);
        auto st = afr.stats();
        for (uint32_t i = 0; i < N; ++i) CFR_CHECK(order[i] == i);
        CFR_CHECK(st.delivered == N && st.lostFrames == 0);
        CFR_CHECK(st.gpu1Disabled && st.fallbackFrames >= 1 && st.gpu1Frames == 0);
        for (uint32_t i = 0; i < N; ++i) CFR_CHECK(compare(frames[i], ref[i]).maxChannel == 0);   // all from GPU 0 now
        std::cout << "  fallbackFrames=" << st.fallbackFrames << " reason='" << st.disableReason << "' | all frames identical to Single GPU\n";
        std::cout << "  PASS\n";
    } else {
        std::cout << "  SKIP\n";
    }

    std::cout << "[AFR 3] watchdog: GPU 1 stall beyond the limit -> fallback, ordered, no loss...\n";
    if (haveGpu1) {
        cfr::AfrPipelineOptions o2 = opt;
        o2.watchdogMs = 150;
        cfr::AfrPipeline afr;
        CFR_CHECK(afr.initialize(gpu0, &gpu1, o2));
        afr.injectGpu1StallMs(900);
        std::vector<uint32_t> order;
        auto frames = runFrames(afr, 8, order);
        auto st = afr.stats();
        for (uint32_t i = 0; i < 8; ++i) CFR_CHECK(order[i] == i);
        CFR_CHECK(st.delivered == 8 && st.lostFrames == 0 && st.gpu1Disabled && st.fallbackFrames >= 1);
        for (uint32_t i = 0; i < 8; ++i) CFR_CHECK(compare(frames[i], ref[i]).maxChannel == 0);
        std::cout << "  fallbackFrames=" << st.fallbackFrames << " reason='" << st.disableReason << "'\n";
        std::cout << "  PASS\n";
    } else {
        std::cout << "  SKIP\n";
    }

    std::cout << "[Split 1] split rendering by object ownership: memory halves, merge equals Single GPU...\n";
    if (haveGpu1) {
        cfr::SplitRenderOptions so;
        so.width = 960; so.height = 540; so.objects = 120; so.regionWords = 65536;   // 256 KB per object
        cfr::SplitRender sr;
        bool ok = sr.initialize(gpu0, gpu1, so);
        if (!ok) std::cout << "  init failed: " << sr.lastError() << "\n";
        CFR_CHECK(ok);
        cfr::SplitRenderStats st;
        uint64_t worstDiff = 0; int worstChan = 0;
        for (uint32_t f = 0; f < 4; ++f) {
            CFR_CHECK(sr.renderFrame(f, true, st));
            worstDiff = std::max(worstDiff, st.differingPixels);
            worstChan = std::max(worstChan, st.maxChannelDiff);
        }
        std::cout << "  texture memory: GPU0 " << st.texBytesGpu0 / 1048576 << " MB + GPU1 " << st.texBytesGpu1 / 1048576
                  << " MB vs one card " << st.texBytesSingle / 1048576 << " MB\n";
        std::cout << "  frame: gpu0 " << st.gpu0RenderMs << " ms | gpu1 " << st.gpu1RenderMs << " ms | transfer " << st.transferMs
                  << " ms (" << st.transferMB << " MB) | merge " << st.mergeMs << " ms | split frame " << st.frameMs
                  << " ms vs single " << st.singleFrameMs << " ms\n";
        std::cout << "  vs Single GPU: differing pixels=" << worstDiff << " of " << so.width * so.height << ", max channel diff=" << worstChan << "\n";
        CFR_CHECK(st.texBytesGpu0 + st.texBytesGpu1 == st.texBytesSingle);     // textures are divided, not duplicated
        CFR_CHECK(st.texBytesGpu0 < st.texBytesSingle && st.texBytesGpu1 < st.texBytesSingle);
        CFR_CHECK(worstDiff * 1000 <= static_cast<uint64_t>(so.width) * so.height);   // <= 0.1% (float rounding between vendors)
        std::cout << "  PASS\n";
    } else {
        std::cout << "  SKIP\n";
    }

    std::cout << "[AFR 4] \"Замер для двух карт\": bandwidth, 1080p frame transfer, AFR scaling, reports...\n";
    {
        auto m = cfr::DualGpuMeasure::runSync(ctx, 30);
        CFR_CHECK(m.finished && m.ok && !m.gpu0Name.empty());
        CFR_CHECK(m.gpu0HostToDeviceGBs > 0.1 && m.gpu0DeviceToHostGBs > 0.1);
        CFR_CHECK(!m.reportJsonPath.empty() && !m.reportMarkdownPath.empty() && !m.verdict.empty());
        if (m.hasGpu1) {
            CFR_CHECK(m.gpu1HostToDeviceGBs > 0.05 && m.frameTransferMs > 0.0 && m.singleFps > 0 && m.afrFps > 0);
            CFR_CHECK(m.theoreticalMaxPct > 0.0);
        }
        std::cout << "  GPU0 H2D=" << m.gpu0HostToDeviceGBs << " D2H=" << m.gpu0DeviceToHostGBs << " GB/s"
                  << " | GPU1 H2D=" << m.gpu1HostToDeviceGBs << " D2H=" << m.gpu1DeviceToHostGBs << " GB/s\n";
        std::cout << "  1080p frame transfer=" << m.frameTransferMs << " ms | Single=" << m.singleFps << " FPS, AFR=" << m.afrFps
                  << " FPS, scaling=" << m.scalingPct << "% (theoretical max " << m.theoreticalMaxPct << "%)\n";
        std::cout << "  report: " << m.reportMarkdownPath << "\n";
        std::cout << "  PASS\n";
    }

    gpu1.shutdown();
    gpu0.shutdown();
    transfer.shutdown();
    std::cout << "=== ALL AFR PIPELINE TESTS PASSED ===\n";
    return 0;
}
