#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <mutex>
#include <string>

#include "cfr/transfer/VulkanContext.h"

namespace cfr {

// "Замер для двух карт": one scenario that produces the numbers needed to judge a real GPU pair (target: 2x R9 270X,
// the second one on a PCIe x4 chipset slot). Everything is measured on the test scene with real Vulkan; nothing is
// estimated from specifications. Writes a .md and a .json report into %LocalAppData%\CrossFireReborn\reports\.
struct DualGpuMeasureResult {
    bool started = false;
    bool running = false;
    bool finished = false;
    bool ok = false;
    std::string progress;
    std::string error;

    std::string gpu0Name, gpu1Name;
    bool hasGpu1 = false;

    // Host <-> GPU bandwidth (64 MB blocks, median of several runs), GB/s. "x4" shows up in gpu1 numbers.
    double gpu0HostToDeviceGBs = 0, gpu0DeviceToHostGBs = 0;
    double gpu1HostToDeviceGBs = 0, gpu1DeviceToHostGBs = 0;

    // One 1080p RGBA frame GPU 1 -> host memory -> GPU 0 (what AFR pays for every second frame).
    double frameBytesMB = 0;
    double frameTransferMs = 0;

    // Test-scene AFR scaling (1080p).
    uint32_t width = 1920, height = 1080, frames = 0;
    double gpu0FrameMs = 0, gpu1FrameMs = 0;
    double singleFps = 0, afrFps = 0;
    double scalingPct = 0;         // measured AFR gain over Single GPU
    double theoreticalMaxPct = 0;  // gain if frame transfer were free: gpu0FrameMs / gpu1FrameMs * 100
    double efficiencyPct = 0;      // measured / theoretical
    double goalPct = 70.0;
    bool goalReached = false;

    // Split rendering by object ownership (each card owns its textures; color+depth is merged on GPU 0).
    bool splitRan = false;
    std::string splitError;
    double splitTexGpu0MB = 0, splitTexGpu1MB = 0, splitTexSingleMB = 0;   // texture memory resident per card / on one card
    double splitFrameMs = 0, splitSingleMs = 0, splitTransferMs = 0, splitMergeMs = 0;
    double splitGainPct = 0;       // (single frame time / split frame time - 1) * 100
    uint64_t splitDiffPixels = 0;  // merged picture vs Single GPU reference

    std::string verdict;
    std::string reportJsonPath;
    std::string reportMarkdownPath;
};

class DualGpuMeasure {
public:
    ~DualGpuMeasure();

    // Starts the measurement on a worker thread. Returns false if one is already running.
    bool startAsync(const VulkanContext& ctx, uint32_t frames = 90);
    DualGpuMeasureResult getResult() const;

    // Synchronous version (tests, CLI). progress may be null.
    static DualGpuMeasureResult runSync(const VulkanContext& ctx, uint32_t frames = 90,
                                        const std::function<void(const std::string&)>& progress = nullptr);

    static std::string buildMarkdown(const DualGpuMeasureResult& r);
    static std::string buildJson(const DualGpuMeasureResult& r);

private:
    mutable std::mutex mutex_;
    DualGpuMeasureResult result_{};
    std::future<void> worker_;
    std::atomic<bool> running_{false};
};

} // namespace cfr
