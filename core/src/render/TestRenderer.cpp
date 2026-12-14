#include "cfr/render/TestRenderer.h"
#include "cfr/common/Logger.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <future>
#include <numeric>

namespace cfr {

TestRenderer::~TestRenderer() {
    shutdown();
}

bool TestRenderer::initialize(const VulkanContext& vkCtx) {
    shutdown();
    if (!vkCtx.isInitialized()) {
        Logger::warn("TestRenderer", "Cannot initialize TestRenderer: VulkanContext not ready");
        return false;
    }

    if (!primaryRunner_.initialize(vkCtx, 0)) {
        Logger::warn("TestRenderer", "Failed to initialize Primary VulkanComputeRunner: {}", primaryRunner_.lastError());
        return false;
    }

    if (vkCtx.hasSecondary()) {
        if (!secondaryRunner_.initialize(vkCtx, 1)) {
            Logger::warn("TestRenderer", "Secondary GPU ComputeRunner unavailable ({}); Dual Render will fallback to Single GPU",
                secondaryRunner_.lastError());
        }
    }

    initialized_.store(true);
    Logger::info("TestRenderer", "Initialized Phase 6 TestRenderer (Primary='{}', DualRender={})",
        primaryRunner_.deviceName(), hasDualGpuRenderer());
    return true;
}

void TestRenderer::shutdown() {
    closePreviewWindow();
    stopLiveRender();
    if (benchThread_.joinable()) {
        benchThread_.join();
    }
    {
        std::lock_guard<std::mutex> lock(renderMutex_);
        freeBuffers();
    }
    secondaryRunner_.shutdown();
    primaryRunner_.shutdown();
    initialized_.store(false);
}

void TestRenderer::setConfig(const RenderConfig& cfg) {
    std::lock_guard<std::mutex> lock(configMutex_);
    config_ = cfg;
    config_.outputWidth = std::clamp<uint32_t>(config_.outputWidth, 320u, 3840u);
    config_.outputHeight = std::clamp<uint32_t>(config_.outputHeight, 240u, 2160u);
    config_.rcasSharpness = std::clamp(config_.rcasSharpness, 0.0f, 1.0f);
    config_.shaderIterations = std::clamp<uint32_t>(config_.shaderIterations, 4u, 256u);
}

RenderConfig TestRenderer::getConfig() const {
    std::lock_guard<std::mutex> lock(configMutex_);
    return config_;
}

bool TestRenderer::ensureBuffers(const RenderConfig& cfg, bool useDual) {
    auto [iw, ih] = Fsr1Upscaler::computeInternalResolution(cfg.outputWidth, cfg.outputHeight, cfg.fsrPreset);
    const bool isAfrMode = (cfg.mode == RenderMode::ClassicAfr1to1 || cfg.mode == RenderMode::AdaptiveAfr);
    uint32_t secRows = 0u;
    if (useDual) {
        secRows = isAfrMode ? ih : std::max<uint32_t>(16u, (ih * 40u) / 100u);
        if (!isAfrMode && secRows >= ih) secRows = ih / 2u;
    }

    if (bufs_.internalW == iw && bufs_.internalH == ih &&
        bufs_.outputW == cfg.outputWidth && bufs_.outputH == cfg.outputHeight &&
        bufs_.secondaryRows == secRows && bufs_.gpu0Internal.buffer != VK_NULL_HANDLE) {
        return true;
    }

    freeBuffers();

    const uint64_t internalBytes = static_cast<uint64_t>(iw) * ih * sizeof(uint32_t);
    const uint64_t outputBytes = static_cast<uint64_t>(cfg.outputWidth) * cfg.outputHeight * sizeof(uint32_t);

    if (!primaryRunner_.allocateDeviceBuffer(internalBytes, bufs_.gpu0Internal) ||
        !primaryRunner_.allocateDeviceBuffer(outputBytes, bufs_.gpu0EasuMid) ||
        !primaryRunner_.allocateDeviceBuffer(outputBytes, bufs_.gpu0Final)) {
        freeBuffers();
        return false;
    }

    if (useDual && secRows > 0 && secondaryRunner_.isValid()) {
        const uint64_t stripBytes = static_cast<uint64_t>(iw) * secRows * sizeof(uint32_t);
        if (!secondaryRunner_.allocateDeviceBuffer(stripBytes, bufs_.gpu1Strip) ||
            !secondaryRunner_.allocateStagingBuffer(stripBytes, /*isReadback=*/true, bufs_.gpu1ReadbackStaging) ||
            !primaryRunner_.allocateStagingBuffer(stripBytes, /*isReadback=*/false, bufs_.gpu0UploadStaging)) {
            freeBuffers();
            return false;
        }
    }

    bufs_.internalW = iw;
    bufs_.internalH = ih;
    bufs_.outputW = cfg.outputWidth;
    bufs_.outputH = cfg.outputHeight;
    bufs_.secondaryRows = secRows;
    return true;
}

void TestRenderer::freeBuffers() {
    primaryRunner_.freeBuffer(bufs_.gpu0Internal);
    primaryRunner_.freeBuffer(bufs_.gpu0EasuMid);
    primaryRunner_.freeBuffer(bufs_.gpu0Final);
    primaryRunner_.freeBuffer(bufs_.gpu0UploadStaging);
    if (secondaryRunner_.isValid()) {
        secondaryRunner_.freeBuffer(bufs_.gpu1Strip);
        secondaryRunner_.freeBuffer(bufs_.gpu1ReadbackStaging);
    }
    bufs_.internalW = 0;
    bufs_.internalH = 0;
    bufs_.outputW = 0;
    bufs_.outputH = 0;
    bufs_.secondaryRows = 0;
}

bool TestRenderer::renderSingleFrame(
    const RenderConfig& cfg,
    uint32_t frameIndex,
    double& outFrameMs,
    double& outGpu0Ms,
    double& outGpu1Ms,
    double& outTransferComposeMs,
    double& outFsrMs) {
    outFrameMs = 0.0;
    outGpu0Ms = 0.0;
    outGpu1Ms = 0.0;
    outTransferComposeMs = 0.0;
    outFsrMs = 0.0;

    if (!initialized_.load() || !primaryRunner_.isValid()) return false;

    std::lock_guard<std::mutex> lock(renderMutex_);

    const bool isAfrMode = (cfg.mode == RenderMode::ClassicAfr1to1 || cfg.mode == RenderMode::AdaptiveAfr);
    const bool useDual = (cfg.mode == RenderMode::DualAssistRender || isAfrMode) && hasDualGpuRenderer();
    if (!ensureBuffers(cfg, useDual)) return false;

    const uint32_t iw = bufs_.internalW;
    const uint32_t ih = bufs_.internalH;
    const uint64_t internalBytes = static_cast<uint64_t>(iw) * ih * sizeof(uint32_t);
    const uint64_t outputBytes = static_cast<uint64_t>(cfg.outputWidth) * cfg.outputHeight * sizeof(uint32_t);

    auto frameT0 = std::chrono::steady_clock::now();

    if (!useDual) {
        // Single GPU & Capacity Mode path: GPU 0 renders 100% of internal frame locally (zero bus stall!)
        ComputePushConstants pc{};
        pc.dstWidth = iw;
        pc.dstHeight = ih;
        pc.yOffset = 0;
        pc.frameIndex = frameIndex;
        pc.iterations = cfg.shaderIterations;
        if (!primaryRunner_.dispatchScene(bufs_.gpu0Internal.buffer, internalBytes, pc, ih, outGpu0Ms)) {
            return false;
        }
        afrPacer_.recordGpu0FrameMs(outGpu0Ms);
    } else if (isAfrMode) {
        // Classic AFR (1:1) or Adaptive AFR (FramePacer 1:1 / 2:1 / 3:1)
        const SchedulerStrategy strat = (cfg.mode == RenderMode::ClassicAfr1to1)
            ? SchedulerStrategy::ClassicAfr1to1
            : SchedulerStrategy::AdaptiveAfr;
        const int targetGpu = afrPacer_.selectGpuForFrame(frameIndex, strat);

        ComputePushConstants pc{};
        pc.dstWidth = iw;
        pc.dstHeight = ih;
        pc.yOffset = 0;
        pc.frameIndex = frameIndex;
        pc.iterations = cfg.shaderIterations;

        if (targetGpu == 0) {
            if (!primaryRunner_.dispatchScene(bufs_.gpu0Internal.buffer, internalBytes, pc, ih, outGpu0Ms)) {
                return false;
            }
            afrPacer_.recordGpu0FrameMs(outGpu0Ms);
        } else {
            if (!secondaryRunner_.dispatchScene(bufs_.gpu1Strip.buffer, internalBytes, pc, ih, outGpu1Ms)) {
                return false;
            }
            auto tc0 = std::chrono::steady_clock::now();
            double rbMs = 0.0, upMs = 0.0;
            if (!secondaryRunner_.copyBufferSync(bufs_.gpu1Strip.buffer, 0, bufs_.gpu1ReadbackStaging.buffer, 0, internalBytes, rbMs)) {
                return false;
            }
            std::memcpy(bufs_.gpu0UploadStaging.mappedPtr, bufs_.gpu1ReadbackStaging.mappedPtr, static_cast<size_t>(internalBytes));
            if (!primaryRunner_.copyBufferSync(bufs_.gpu0UploadStaging.buffer, 0, bufs_.gpu0Internal.buffer, 0, internalBytes, upMs)) {
                return false;
            }
            auto tc1 = std::chrono::steady_clock::now();
            outTransferComposeMs = std::chrono::duration<double, std::milli>(tc1 - tc0).count();
            afrPacer_.recordGpu1FrameMs(outGpu1Ms, outTransferComposeMs, 0.0);
        }
    } else {
        // DualFrameComposer: Split-Frame Parallel Execution!
        // GPU 0 renders top (ih - secRows) while GPU 1 renders bottom (secRows) CONCURRENTLY.
        const uint32_t secRows = bufs_.secondaryRows;
        const uint32_t priRows = ih - secRows;
        const uint64_t stripBytes = static_cast<uint64_t>(iw) * secRows * sizeof(uint32_t);
        const uint64_t priOffsetBytes = static_cast<uint64_t>(iw) * priRows * sizeof(uint32_t);

        ComputePushConstants pc0{};
        pc0.dstWidth = iw;
        pc0.dstHeight = priRows;
        pc0.yOffset = 0;
        pc0.frameIndex = frameIndex;
        pc0.iterations = cfg.shaderIterations;

        ComputePushConstants pc1{};
        pc1.dstWidth = iw;
        pc1.dstHeight = secRows;
        pc1.yOffset = priRows;
        pc1.frameIndex = frameIndex;
        pc1.iterations = cfg.shaderIterations;

        // Asynchronous strip pipeline: the GPU 1 worker renders its strip, then immediately reads it back
        // to host staging and copies it into GPU 0's upload staging - all of that overlaps with GPU 0 still
        // rendering its own (larger) top part. Only the final upload into GPU 0's bottom rows is left on the
        // critical path, so "TransferCompose" now reports only the *exposed* (non-overlapped) transfer time.
        double gpu1MsLocal = 0.0;
        double asyncXferMs = 0.0; // readback + host copy, hidden behind GPU 0 rendering
        auto secFuture = std::async(std::launch::async, [&]() -> bool {
            if (!secondaryRunner_.dispatchScene(bufs_.gpu1Strip.buffer, stripBytes, pc1, secRows, gpu1MsLocal)) return false;
            auto x0 = std::chrono::steady_clock::now();
            double rbMs = 0.0;
            if (!secondaryRunner_.copyBufferSync(bufs_.gpu1Strip.buffer, 0, bufs_.gpu1ReadbackStaging.buffer, 0, stripBytes, rbMs)) return false;
            std::memcpy(bufs_.gpu0UploadStaging.mappedPtr, bufs_.gpu1ReadbackStaging.mappedPtr, static_cast<size_t>(stripBytes));
            asyncXferMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - x0).count();
            return true;
        });

        bool ok0 = primaryRunner_.dispatchScene(bufs_.gpu0Internal.buffer, internalBytes, pc0, priRows, outGpu0Ms);

        // Exposed transfer time starts the moment GPU 0 has finished its own part.
        auto tc0 = std::chrono::steady_clock::now();
        bool ok1 = secFuture.get();
        outGpu1Ms = gpu1MsLocal;
        if (!ok0 || !ok1) return false;

        double upMs = 0.0;
        if (!primaryRunner_.copyBufferSync(bufs_.gpu0UploadStaging.buffer, 0, bufs_.gpu0Internal.buffer, priOffsetBytes, stripBytes, upMs)) {
            return false;
        }
        auto tc1 = std::chrono::steady_clock::now();
        outTransferComposeMs = std::chrono::duration<double, std::milli>(tc1 - tc0).count();
        (void)asyncXferMs;
    }

    // Optional AMD FSR 1.0 (EASU + RCAS) two-pass upscaling
    if (cfg.fsrPreset != Fsr1Preset::Off) {
        double easuMs = 0.0, rcasMs = 0.0;
        if (!fsr1_.execute(
                primaryRunner_,
                bufs_.gpu0Internal.buffer, internalBytes,
                bufs_.gpu0EasuMid.buffer, outputBytes,
                bufs_.gpu0Final.buffer,
                iw, ih,
                cfg.outputWidth, cfg.outputHeight,
                cfg.rcasSharpness,
                easuMs, rcasMs)) {
            return false;
        }
        outFsrMs = easuMs + rcasMs;
    }

    auto frameT1 = std::chrono::steady_clock::now();
    outFrameMs = std::max(0.05, std::chrono::duration<double, std::milli>(frameT1 - frameT0).count());
    return true;
}

bool TestRenderer::startLiveRender() {
    if (!initialized_.load() || liveRunning_.load()) return false;
    if (liveThread_.joinable()) liveThread_.join();

    {
        std::lock_guard<std::mutex> lock(metricsMutex_);
        recentFrameTimesMs_.clear();
        metrics_ = FrameMetrics{};
        metrics_.running = true;
    }

    stopLive_.store(false);
    liveRunning_.store(true);
    liveThread_ = std::thread(&TestRenderer::liveRenderLoop, this);
    Logger::info("TestRenderer", "Started live Vulkan TestRenderer");
    return true;
}

void TestRenderer::stopLiveRender() {
    if (liveThread_.joinable()) {
        stopLive_.store(true);
        liveThread_.join();
    }
    liveRunning_.store(false);
    {
        std::lock_guard<std::mutex> lock(metricsMutex_);
        metrics_.running = false;
        metrics_.instantFps = 0.0;
        metrics_.activeRenderMode = "Ожидание";
    }
}

void TestRenderer::liveRenderLoop() {
    uint32_t frameIdx = 0;
    while (!stopLive_.load()) {
        RenderConfig cfg = getConfig();
        double frameMs = 0.0, gpu0Ms = 0.0, gpu1Ms = 0.0, tcMs = 0.0, fsrMs = 0.0;
        if (!renderSingleFrame(cfg, frameIdx++, frameMs, gpu0Ms, gpu1Ms, tcMs, fsrMs)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        const bool dualActive =
            (cfg.mode == RenderMode::DualAssistRender ||
             cfg.mode == RenderMode::ClassicAfr1to1 ||
             cfg.mode == RenderMode::AdaptiveAfr) &&
            hasDualGpuRenderer();
        const bool fsrOn = (cfg.fsrPreset != Fsr1Preset::Off);
        auto [iw, ih] = Fsr1Upscaler::computeInternalResolution(cfg.outputWidth, cfg.outputHeight, cfg.fsrPreset);

        std::string modeLabel = "Single GPU";
        if (cfg.mode == RenderMode::AdaptiveAfr && hasDualGpuRenderer()) {
            modeLabel = "Adaptive AFR (" + toString(afrPacer_.computeOptimalRatio()) + ")";
        } else if (cfg.mode == RenderMode::ClassicAfr1to1 && hasDualGpuRenderer()) {
            modeLabel = "Classic AFR (1:1)";
        } else if (cfg.mode == RenderMode::CapacityMode) {
            modeLabel = "Capacity Mode";
        } else if (cfg.mode == RenderMode::DualAssistRender && hasDualGpuRenderer()) {
            modeLabel = "Dual Render";
        }

        PreviewHudState hud{};
        uint32_t frameNum = 0;
        {
            std::lock_guard<std::mutex> lock(metricsMutex_);
            recentFrameTimesMs_.push_back(frameMs);
            while (recentFrameTimesMs_.size() > 240) {
                recentFrameTimesMs_.pop_front();
            }

            std::vector<double> window(recentFrameTimesMs_.begin(), recentFrameTimesMs_.end());
            double avgFps = 0.0, low1 = 0.0, low01 = 0.0, avgMs = 0.0;
            computeFrameStats(window, avgFps, low1, low01, avgMs);

            metrics_.running = true;
            metrics_.dualGpuActive = dualActive;
            metrics_.fsrEnabled = fsrOn;
            metrics_.fsrPresetName = toString(cfg.fsrPreset);
            metrics_.activeRenderMode = modeLabel +
                                        (fsrOn ? (" + FSR 1 (" + metrics_.fsrPresetName + ")") : " (Native)");
            metrics_.internalWidth = iw;
            metrics_.internalHeight = ih;
            metrics_.outputWidth = cfg.outputWidth;
            metrics_.outputHeight = cfg.outputHeight;
            metrics_.instantFps = 1000.0 / frameMs;
            metrics_.avgFps = avgFps;
            metrics_.low1PercentFps = low1;
            metrics_.low01PercentFps = low01;
            metrics_.frameTimeMs = frameMs;
            metrics_.gpu0RenderMs = gpu0Ms;
            metrics_.gpu1RenderMs = gpu1Ms;
            metrics_.transferAndComposeMs = tcMs;
            metrics_.fsrMs = fsrMs;
            metrics_.framesRendered++;

            frameNum = static_cast<uint32_t>(metrics_.framesRendered);
            hud.modeName = metrics_.activeRenderMode;
            hud.fsrPresetName = metrics_.fsrPresetName;
            hud.internalWidth = iw;
            hud.internalHeight = ih;
            hud.outputWidth = cfg.outputWidth;
            hud.outputHeight = cfg.outputHeight;
            hud.fps = avgFps > 0.1 ? avgFps : metrics_.instantFps;
            hud.frameTimeMs = frameMs;
            hud.rcasSharpness = cfg.rcasSharpness;
            hud.splitCompare = previewWindow_.isSplitCompare();
            hud.fsrPreset = cfg.fsrPreset;
        }

        if (previewWindow_.isOpen()) {
            previewWindow_.presentFrame(frameNum, hud);
        }
    }
    liveRunning_.store(false);
}

bool TestRenderer::openPreviewWindow(uint32_t width, uint32_t height) {
    if (!initialized_.load()) return false;
    bool ok = previewWindow_.open(width, height);
    if (ok && !liveRunning_.load()) {
        startLiveRender();
    }
    return ok;
}

void TestRenderer::closePreviewWindow() {
    previewWindow_.close();
}

FrameMetrics TestRenderer::getMetrics() const {
    std::lock_guard<std::mutex> lock(metricsMutex_);
    FrameMetrics m = metrics_;
    m.previewOpen = previewWindow_.isOpen();
    m.splitCompare = previewWindow_.isSplitCompare();
    return m;
}

void TestRenderer::computeFrameStats(
    const std::vector<double>& frameTimesMs,
    double& outAvgFps,
    double& outLow1Fps,
    double& outLow01Fps,
    double& outAvgMs) {
    if (frameTimesMs.empty()) {
        outAvgFps = outLow1Fps = outLow01Fps = outAvgMs = 0.0;
        return;
    }

    double sum = std::accumulate(frameTimesMs.begin(), frameTimesMs.end(), 0.0);
    outAvgMs = sum / static_cast<double>(frameTimesMs.size());
    outAvgFps = (outAvgMs > 0.0001) ? (1000.0 / outAvgMs) : 0.0;

    // Sort descending (slowest frame times first -> 1% Low and 0.1% Low FPS)
    std::vector<double> sorted = frameTimesMs;
    std::sort(sorted.begin(), sorted.end(), std::greater<double>());

    size_t count1 = std::max<size_t>(1, static_cast<size_t>(std::ceil(sorted.size() * 0.01)));
    size_t count01 = std::max<size_t>(1, static_cast<size_t>(std::ceil(sorted.size() * 0.001)));

    double avgSlow1 = std::accumulate(sorted.begin(), sorted.begin() + static_cast<ptrdiff_t>(count1), 0.0) /
                      static_cast<double>(count1);
    double avgSlow01 = std::accumulate(sorted.begin(), sorted.begin() + static_cast<ptrdiff_t>(count01), 0.0) /
                       static_cast<double>(count01);

    outLow1Fps = (avgSlow1 > 0.0001) ? (1000.0 / avgSlow1) : 0.0;
    outLow01Fps = (avgSlow01 > 0.0001) ? (1000.0 / avgSlow01) : 0.0;
}

bool TestRenderer::startComparativeBenchmarkAsync(uint32_t framesPerMode) {
    if (!initialized_.load() || benchRunning_.load()) return false;
    if (benchThread_.joinable()) benchThread_.join();

    // Pause live render if active so benchmark gets clean exclusive GPU timings
    stopLiveRender();

    benchRunning_.store(true);
    {
        std::lock_guard<std::mutex> lock(benchMutex_);
        latestBenchReport_ = RenderBenchmarkReport{};
        latestBenchReport_.running = true;
        latestBenchReport_.completed = false;
        latestBenchReport_.progressPercent = 4;
        latestBenchReport_.hasDualGpu = hasDualGpuRenderer();
    }

    benchThread_ = std::thread([this, framesPerMode]() {
        auto report = runComparativeBenchmarkSync(framesPerMode);
        {
            std::lock_guard<std::mutex> lock(benchMutex_);
            latestBenchReport_ = report;
        }
        benchRunning_.store(false);
    });
    return true;
}

RenderBenchmarkReport TestRenderer::runComparativeBenchmarkSync(uint32_t framesPerMode) {
    RenderBenchmarkReport report;
    report.running = true;
    report.completed = false;
    report.hasDualGpu = hasDualGpuRenderer();

    RenderConfig baseCfg = getConfig();
    report.outputRes = std::to_string(baseCfg.outputWidth) + "x" + std::to_string(baseCfg.outputHeight);

    if (!initialized_.load()) {
        report.running = false;
        report.errorMessage = "TestRenderer не инициализирован (Vulkan недоступен)";
        report.summaryVerdict = "Невозможно провести тест рендеринга: Vulkan недоступен.";
        return report;
    }

    const Fsr1Preset fsrTestPreset = (baseCfg.fsrPreset != Fsr1Preset::Off)
        ? baseCfg.fsrPreset
        : Fsr1Preset::Quality;

    struct ModeSpec {
        std::string name;
        RenderMode mode;
        Fsr1Preset preset;
    };

    std::vector<ModeSpec> specs = {
        {"Single GPU (Native)", RenderMode::SingleGpu, Fsr1Preset::Off},
        {"Single GPU + FSR 1 (" + toString(fsrTestPreset) + ")", RenderMode::SingleGpu, fsrTestPreset},
        {report.hasDualGpu ? "Dual GPU (Composite)" : "Dual GPU (Fallback → Single)", RenderMode::DualAssistRender, Fsr1Preset::Off},
        {report.hasDualGpu ? ("Dual GPU + FSR 1 (" + toString(fsrTestPreset) + ")") : "Dual GPU + FSR 1 (Fallback)", RenderMode::DualAssistRender, fsrTestPreset}
    };

    const uint32_t frames = std::clamp<uint32_t>(framesPerMode, 5u, 120u);
    double baselineFps = 0.0;

    for (size_t s = 0; s < specs.size(); ++s) {
        RenderConfig cfg = baseCfg;
        cfg.mode = specs[s].mode;
        cfg.fsrPreset = specs[s].preset;

        auto [iw, ih] = Fsr1Upscaler::computeInternalResolution(cfg.outputWidth, cfg.outputHeight, cfg.fsrPreset);

        // Warm-up 2 frames
        for (uint32_t w = 0; w < 2; ++w) {
            double d1, d2, d3, d4, d5;
            renderSingleFrame(cfg, w, d1, d2, d3, d4, d5);
        }

        std::vector<double> times;
        times.reserve(frames);
        double transferSum = 0.0;

        for (uint32_t f = 0; f < frames; ++f) {
            double fMs = 0.0, g0 = 0.0, g1 = 0.0, tc = 0.0, fsr = 0.0;
            if (renderSingleFrame(cfg, f + 10, fMs, g0, g1, tc, fsr)) {
                times.push_back(fMs);
                transferSum += tc;
            }
        }

        double avgFps = 0.0, low1 = 0.0, low01 = 0.0, avgMs = 0.0;
        computeFrameStats(times, avgFps, low1, low01, avgMs);
        if (s == 0) baselineFps = avgFps;

        RenderBenchmarkRow row;
        row.modeName = specs[s].name;
        row.internalRes = std::to_string(iw) + "x" + std::to_string(ih);
        row.outputRes = report.outputRes;
        row.avgFps = avgFps;
        row.low1PercentFps = low1;
        row.low01PercentFps = low01;
        row.avgFrameTimeMs = avgMs;
        row.transferCostMs = times.empty() ? 0.0 : (transferSum / static_cast<double>(times.size()));
        row.fpsGainPercent = (baselineFps > 0.001) ? (((avgFps - baselineFps) / baselineFps) * 100.0) : 0.0;
        report.rows.push_back(row);

        {
            std::lock_guard<std::mutex> lock(benchMutex_);
            latestBenchReport_.rows = report.rows;
            latestBenchReport_.progressPercent = static_cast<int>(((s + 1) * 100) / specs.size());
        }
    }

    report.running = false;
    report.completed = true;
    report.progressPercent = 100;

    if (report.rows.size() >= 2) {
        double fsrGain = report.rows[1].fpsGainPercent;
        double dualGain = report.rows.size() >= 3 ? report.rows[2].fpsGainPercent : 0.0;
        report.summaryVerdict =
            "FSR 1 (" + toString(fsrTestPreset) + ") дал " +
            (fsrGain >= 0.0 ? "+" : "") + std::to_string(static_cast<int>(std::round(fsrGain))) +
            "% к среднему FPS. " +
            (report.hasDualGpu
                ? ("Dual GPU композиция через ОЗУ: " +
                   std::string(dualGain >= 0.0 ? "+" : "") + std::to_string(static_cast<int>(std::round(dualGain))) +
                   "% (затраты на передачу полосы: " + std::to_string(static_cast<int>(std::round(report.rows[2].transferCostMs))) + " мс/кадр).")
                : "В системе 1 Vulkan GPU — Dual Render безопасно переключён на Single GPU.");
    }

    Logger::info("RenderBenchmark", "Completed 4-mode comparison: {}", report.summaryVerdict);
    return report;
}

RenderBenchmarkReport TestRenderer::getLatestBenchmarkReport() const {
    std::lock_guard<std::mutex> lock(benchMutex_);
    return latestBenchReport_;
}

bool TestRenderer::startStrategyBenchmarkAsync(uint32_t framesPerMode) {
    if (!initialized_.load() || benchRunning_.load()) return false;
    if (benchThread_.joinable()) benchThread_.join();

    stopLiveRender();

    benchRunning_.store(true);
    {
        std::lock_guard<std::mutex> lock(benchMutex_);
        latestBenchReport_ = RenderBenchmarkReport{};
        latestBenchReport_.running = true;
        latestBenchReport_.completed = false;
        latestBenchReport_.progressPercent = 4;
        latestBenchReport_.hasDualGpu = hasDualGpuRenderer();
    }

    benchThread_ = std::thread([this, framesPerMode]() {
        auto report = runStrategyBenchmarkSync(framesPerMode);
        {
            std::lock_guard<std::mutex> lock(benchMutex_);
            latestBenchReport_ = report;
        }
        benchRunning_.store(false);
    });
    return true;
}

RenderBenchmarkReport TestRenderer::runStrategyBenchmarkSync(uint32_t framesPerMode) {
    RenderBenchmarkReport report;
    report.running = true;
    report.completed = false;
    report.hasDualGpu = hasDualGpuRenderer();

    RenderConfig baseCfg = getConfig();
    report.outputRes = std::to_string(baseCfg.outputWidth) + "x" + std::to_string(baseCfg.outputHeight);

    if (!initialized_.load()) {
        report.running = false;
        report.errorMessage = "TestRenderer не инициализирован";
        report.summaryVerdict = "Невозможно провести тест стратегий: Vulkan недоступен.";
        return report;
    }

    afrPacer_.reset();
    const Fsr1Preset preFsrPreset = (baseCfg.fsrPreset != Fsr1Preset::Off) ? baseCfg.fsrPreset : Fsr1Preset::Quality;

    struct StratSpec {
        std::string name;
        RenderMode mode;
        Fsr1Preset preset;
    };

    std::vector<StratSpec> specs = {
        {"Single GPU (Native)", RenderMode::SingleGpu, Fsr1Preset::Off},
        {"Classic AFR (1:1)", RenderMode::ClassicAfr1to1, preFsrPreset},
        {"Adaptive AFR (Paced)", RenderMode::AdaptiveAfr, preFsrPreset},
        {"Capacity Mode (Pre-FSR1)", RenderMode::CapacityMode, preFsrPreset}
    };

    const uint32_t frames = std::clamp<uint32_t>(framesPerMode, 6u, 100u);
    double baselineFps = 0.0;

    for (size_t s = 0; s < specs.size(); ++s) {
        RenderConfig cfg = baseCfg;
        cfg.mode = specs[s].mode;
        cfg.fsrPreset = specs[s].preset;

        auto [iw, ih] = Fsr1Upscaler::computeInternalResolution(cfg.outputWidth, cfg.outputHeight, cfg.fsrPreset);

        // Warm-up 3 frames so FramePacer EMA locks onto real GPU0/GPU1 timings
        for (uint32_t w = 0; w < 3; ++w) {
            double d1, d2, d3, d4, d5;
            renderSingleFrame(cfg, w, d1, d2, d3, d4, d5);
        }

        std::vector<double> times;
        times.reserve(frames);
        double transferSum = 0.0;

        for (uint32_t f = 0; f < frames; ++f) {
            double fMs = 0.0, g0 = 0.0, g1 = 0.0, tc = 0.0, fsr = 0.0;
            if (renderSingleFrame(cfg, f + 10, fMs, g0, g1, tc, fsr)) {
                times.push_back(fMs);
                transferSum += tc;
            }
        }

        double avgFps = 0.0, low1 = 0.0, low01 = 0.0, avgMs = 0.0;
        computeFrameStats(times, avgFps, low1, low01, avgMs);
        if (s == 0) baselineFps = avgFps;

        RenderBenchmarkRow row;
        row.modeName = specs[s].name;
        if (specs[s].mode == RenderMode::AdaptiveAfr) {
            row.modeName += " [" + toString(afrPacer_.computeOptimalRatio()) + "]";
        }
        row.internalRes = std::to_string(iw) + "x" + std::to_string(ih);
        row.outputRes = report.outputRes;
        row.avgFps = avgFps;
        row.low1PercentFps = low1;
        row.low01PercentFps = low01;
        row.avgFrameTimeMs = avgMs;
        row.transferCostMs = times.empty() ? 0.0 : (transferSum / static_cast<double>(times.size()));
        row.fpsGainPercent = (baselineFps > 0.001) ? (((avgFps - baselineFps) / baselineFps) * 100.0) : 0.0;
        report.rows.push_back(row);

        {
            std::lock_guard<std::mutex> lock(benchMutex_);
            latestBenchReport_.rows = report.rows;
            latestBenchReport_.progressPercent = static_cast<int>(((s + 1) * 100) / specs.size());
        }
    }

    report.running = false;
    report.completed = true;
    report.progressPercent = 100;

    if (report.rows.size() >= 4) {
        report.summaryVerdict =
            "Сравнение стратегий (" + report.outputRes + "): "
            "Adaptive AFR (" + toString(afrPacer_.computeOptimalRatio()) + ") = " +
            std::to_string(static_cast<int>(std::round(report.rows[2].avgFps))) + " FPS vs Classic AFR (1:1) = " +
            std::to_string(static_cast<int>(std::round(report.rows[1].avgFps))) + " FPS; "
            "Capacity Mode (Pre-FSR1) = " +
            std::to_string(static_cast<int>(std::round(report.rows[3].avgFps))) + " FPS (" +
            (report.rows[3].fpsGainPercent >= 0 ? "+" : "") +
            std::to_string(static_cast<int>(std::round(report.rows[3].fpsGainPercent))) + "% к Native).";
    }

    Logger::info("RenderBenchmark", "Strategy comparison complete: {}", report.summaryVerdict);
    return report;
}

} // namespace cfr
