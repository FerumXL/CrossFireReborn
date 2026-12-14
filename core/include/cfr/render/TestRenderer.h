#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "cfr/render/ComputePipelineHelper.h"
#include "cfr/render/Fsr1Upscaler.h"
#include "cfr/render/PreviewWindow.h"
#include "cfr/render/RenderTypes.h"
#include "cfr/scheduler/FramePacer.h"
#include "cfr/transfer/VulkanContext.h"

namespace cfr {

// Phase 6: TestRenderer + DualFrameComposer + FSR 1.0 Upscaler + Comparative RenderBenchmark.
// Runs real Vulkan 1.1 Compute workloads on GPU 0 (and GPU 1 in DualAssistRender mode) with VkFence sync,
// measuring authentic FPS, Avg FPS, 1% Low, 0.1% Low, and FrameTime (no fake numbers).
class TestRenderer {
public:
    TestRenderer() = default;
    ~TestRenderer();

    TestRenderer(const TestRenderer&) = delete;
    TestRenderer& operator=(const TestRenderer&) = delete;

    bool initialize(const VulkanContext& vkCtx);
    void shutdown();

    bool isInitialized() const { return initialized_.load(); }
    bool hasDualGpuRenderer() const { return primaryRunner_.isValid() && secondaryRunner_.isValid(); }

    void setConfig(const RenderConfig& cfg);
    RenderConfig getConfig() const;

    // Starts/stops continuous real-time rendering loop for live Overview FPS chart & telemetry.
    bool startLiveRender();
    void stopLiveRender();
    bool isLiveRenderRunning() const { return liveRunning_.load(); }

    // Optional live Win32 3D Preview Window (never affects offscreen tests / RenderBenchmark)
    bool openPreviewWindow(uint32_t width = 1280, uint32_t height = 720);
    void closePreviewWindow();
    bool isPreviewWindowOpen() const { return previewWindow_.isOpen(); }
    void setSplitCompare(bool enabled) { previewWindow_.setSplitCompare(enabled); }
    bool isSplitCompare() const { return previewWindow_.isSplitCompare(); }

    // Renders a single real frame synchronously (used by unit tests & RenderBenchmark).
    bool renderSingleFrame(
        const RenderConfig& cfg,
        uint32_t frameIndex,
        double& outFrameMs,
        double& outGpu0Ms,
        double& outGpu1Ms,
        double& outTransferComposeMs,
        double& outFsrMs);

    FrameMetrics getMetrics() const;

    // Comparative benchmark: 1) Single GPU (Native), 2) Single GPU + FSR 1, 3) Dual GPU, 4) Dual GPU + FSR 1
    bool startComparativeBenchmarkAsync(uint32_t framesPerMode = 30);
    RenderBenchmarkReport runComparativeBenchmarkSync(uint32_t framesPerMode = 20);

    // Adaptive Scheduler strategy comparison: Single GPU vs Classic AFR (1:1) vs Adaptive AFR vs Capacity Mode
    bool startStrategyBenchmarkAsync(uint32_t framesPerMode = 24);
    RenderBenchmarkReport runStrategyBenchmarkSync(uint32_t framesPerMode = 20);

    RenderBenchmarkReport getLatestBenchmarkReport() const;
    bool isBenchmarkRunning() const { return benchRunning_.load(); }

    // Computes authentic Avg FPS, 1% Low, and 0.1% Low from real per-frame durations (ms).
    static void computeFrameStats(
        const std::vector<double>& frameTimesMs,
        double& outAvgFps,
        double& outLow1Fps,
        double& outLow01Fps,
        double& outAvgMs);

private:
    struct RenderBuffers {
        uint32_t internalW = 0;
        uint32_t internalH = 0;
        uint32_t outputW = 0;
        uint32_t outputH = 0;
        uint32_t secondaryRows = 0;

        VulkanBufferAllocation gpu0Internal{};
        VulkanBufferAllocation gpu0EasuMid{};
        VulkanBufferAllocation gpu0Final{};
        VulkanBufferAllocation gpu0UploadStaging{};

        VulkanBufferAllocation gpu1Strip{};
        VulkanBufferAllocation gpu1ReadbackStaging{};
    };

    bool ensureBuffers(const RenderConfig& cfg, bool useDual);
    void freeBuffers();
    void liveRenderLoop();

    VulkanComputeRunner primaryRunner_;
    VulkanComputeRunner secondaryRunner_;
    Fsr1Upscaler fsr1_;
    FramePacer afrPacer_;
    PreviewWindow previewWindow_;
    RenderBuffers bufs_{};

    std::atomic<bool> initialized_{false};
    std::atomic<bool> liveRunning_{false};
    std::atomic<bool> stopLive_{false};
    std::thread liveThread_;

    std::atomic<bool> benchRunning_{false};
    std::thread benchThread_;

    mutable std::mutex configMutex_;
    RenderConfig config_{};

    mutable std::mutex renderMutex_; // Serializes GPU buffer access between live loop & benchmark

    mutable std::mutex metricsMutex_;
    FrameMetrics metrics_{};
    std::deque<double> recentFrameTimesMs_;

    mutable std::mutex benchMutex_;
    RenderBenchmarkReport latestBenchReport_{};
};

} // namespace cfr
