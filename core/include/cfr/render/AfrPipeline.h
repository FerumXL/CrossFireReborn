#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <future>
#include <mutex>
#include <string>
#include <vector>

#include "cfr/render/ComputePipelineHelper.h"

namespace cfr {

struct AfrPipelineOptions {
    uint32_t width = 1280;
    uint32_t height = 720;
    uint32_t shaderIterations = 16;
    uint32_t slots = 3;          // frames in flight (ring size)
    uint32_t watchdogMs = 400;   // a frame that is not ready after this long triggers the Single GPU fallback
};

struct AfrPipelineStats {
    uint64_t submitted = 0;
    uint64_t delivered = 0;        // frames handed to the consumer, always in submission order
    uint64_t gpu0Frames = 0;
    uint64_t gpu1Frames = 0;
    uint64_t fallbackFrames = 0;   // frames re-rendered on GPU 0 after a GPU 1 failure / timeout
    uint64_t lostFrames = 0;       // submitted but never delivered (must stay 0)
    uint64_t duplicatedFrames = 0; // delivered more than once (must stay 0)
    double avgGpu1TransferMs = 0;  // GPU 1 -> host -> GPU 0 time of finished GPU 1 frames
    double maxGpu1TransferMs = 0;
    double avgGpu1RenderMs = 0;
    bool gpu1Disabled = false;
    std::string disableReason;
};

// Alternate-frame rendering for the test scene (compute shader writing RGBA8 pixels):
//  * even frames render on GPU 0, odd frames on GPU 1; both GPUs work at the same time;
//  * a finished GPU 1 frame travels GPU 1 -> pinned host memory -> GPU 0 asynchronously (the host-side copy
//    runs on the GPU 1 worker thread, so it never blocks GPU 0 rendering);
//  * frames are delivered strictly in submission order, so the picture shown always comes from GPU 0's buffer;
//  * a watchdog turns any GPU 1 error or stall into a permanent Single GPU fallback: the affected frame is
//    re-rendered on GPU 0 and no frame is lost or repeated.
class AfrPipeline {
public:
    AfrPipeline() = default;
    ~AfrPipeline();
    AfrPipeline(const AfrPipeline&) = delete;
    AfrPipeline& operator=(const AfrPipeline&) = delete;

    // secondary may be nullptr or invalid: the pipeline then simply runs everything on GPU 0.
    bool initialize(VulkanComputeRunner& primary, VulkanComputeRunner* secondary, const AfrPipelineOptions& opt);
    void shutdown();

    // Starts rendering a frame. Returns false when the ring is full (call collectNext first).
    bool submit(uint32_t frameIndex);
    bool ringFull() const;
    size_t inFlight() const;

    // Waits for the oldest submitted frame (in order). If outPixels is given, the GPU 0 copy of the frame is read back.
    bool collectNext(uint32_t& outFrameIndex, std::vector<uint32_t>* outPixels = nullptr);

    AfrPipelineStats stats() const;

    // Test hooks: make GPU 1 jobs fail or stall (milliseconds) to exercise the watchdog fallback.
    void injectGpu1Failure(bool fail) { injectFail_.store(fail); }
    void injectGpu1StallMs(uint32_t ms) { injectStallMs_.store(ms); }

private:
    struct Slot {
        VulkanBufferAllocation gpu0Out;       // final frame, device memory on GPU 0
        VulkanBufferAllocation gpu1Out;       // GPU 1 render target
        VulkanBufferAllocation gpu1Readback;  // GPU 1 -> host
        VulkanBufferAllocation gpu0Upload;    // host -> GPU 0
        std::future<bool> job;
        uint32_t frame = 0;
        int gpu = 0;
        bool queued = false;                  // submitted and not yet collected
        double gpu1RenderMs = 0;
        double gpu1TransferMs = 0;
    };

    bool renderOnGpu0(Slot& s, uint32_t frame);
    bool renderOnGpu1AndTransfer(Slot& s, uint32_t frame);
    void freeAll();
    bool slotReusable(Slot& s);

    VulkanComputeRunner* primary_ = nullptr;
    VulkanComputeRunner* secondary_ = nullptr;
    AfrPipelineOptions opt_{};
    uint64_t frameBytes_ = 0;
    std::vector<Slot> slots_;
    std::deque<size_t> order_;          // slot indices in submission order
    VulkanBufferAllocation fallbackOut_; // private GPU 0 buffer for frames re-rendered after a GPU 1 failure
    VulkanBufferAllocation hostRead_;   // GPU 0 -> host readback for consumers/tests
    std::mutex readMutex_;
    mutable std::mutex mutex_;
    AfrPipelineStats stats_{};
    uint64_t gpu1Done_ = 0;
    double gpu1TransferSum_ = 0;
    double gpu1RenderSum_ = 0;
    std::atomic<bool> injectFail_{false};
    std::atomic<uint32_t> injectStallMs_{0};
    std::atomic<bool> gpu1Disabled_{false};
    bool initialized_ = false;
};

} // namespace cfr
