#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "cfr/render/ComputePipelineHelper.h"

namespace cfr {

// Split rendering by object ownership ("each card owns its textures and draws its own objects"):
//  * objects are divided between two GPUs; each GPU keeps only the texture data of ITS objects in its own VRAM;
//  * both GPUs render their objects at the same time into color + depth;
//  * GPU 1's color + depth (8 bytes/pixel) travels GPU 1 -> host memory -> GPU 0, then GPU 0 merges by depth.
// The Single GPU reference holds all texture data in one card. This is a measurement scene for the idea, not a
// game integration: it tells how much the transfer over the PCIe link costs and whether memory really adds up.
struct SplitRenderOptions {
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t objects = 160;
    uint32_t regionWords = 4096;   // texture words per object (16 KB at 4096); raise to model big textures
};

struct SplitRenderStats {
    uint64_t texBytesGpu0 = 0;      // texture data resident on GPU 0
    uint64_t texBytesGpu1 = 0;      // texture data resident on GPU 1
    uint64_t texBytesSingle = 0;    // texture data one card would need for everything
    double gpu0RenderMs = 0;        // GPU 0 part (its objects)
    double gpu1RenderMs = 0;        // GPU 1 part
    double transferMs = 0;          // GPU 1 -> host -> GPU 0 (color + depth)
    double mergeMs = 0;             // depth merge on GPU 0
    double frameMs = 0;             // whole split frame (critical path)
    double singleFrameMs = 0;       // same scene fully on GPU 0
    uint64_t differingPixels = 0;   // merged vs single GPU reference
    int maxChannelDiff = 0;
    double transferMB = 0;
};

class SplitRender {
public:
    SplitRender() = default;
    ~SplitRender();
    SplitRender(const SplitRender&) = delete;
    SplitRender& operator=(const SplitRender&) = delete;

    bool initialize(VulkanComputeRunner& gpu0, VulkanComputeRunner& gpu1, const SplitRenderOptions& opt);
    void shutdown();

    // Renders one frame split over two GPUs and, if reference is true, the Single GPU reference to compare against.
    bool renderFrame(uint32_t frameIndex, bool reference, SplitRenderStats& out, std::vector<uint32_t>* mergedColor = nullptr);
    const std::string& lastError() const { return err_; }

private:
    bool fillTextures(VulkanComputeRunner& r, VulkanBufferAllocation& buf, uint64_t bytes, uint32_t ownersCount, uint32_t ownerId, uint32_t localObjects);
    bool dispatchObjects(VulkanComputeRunner& r, int pipe, const VulkanBufferAllocation& tex, uint64_t texBytes, VulkanBufferAllocation& out,
                         uint32_t ownersCount, uint32_t ownerId, uint32_t frame, double& ms);
    void freeAll();

    VulkanComputeRunner* g0_ = nullptr;
    VulkanComputeRunner* g1_ = nullptr;
    SplitRenderOptions opt_{};
    int objects0_ = -1, objects1_ = -1, fill0_ = -1, fill1_ = -1, merge0_ = -1;
    VulkanBufferAllocation tex0_, tex1_, texAll_;       // texture memory per card / single reference
    VulkanBufferAllocation out0_, out1_, outRef_;       // color+depth, 8 B/pixel
    VulkanBufferAllocation readback1_, upload0_, remote0_;
    VulkanBufferAllocation hostRead_;
    uint64_t tex0Bytes_ = 0, tex1Bytes_ = 0, texAllBytes_ = 0, outBytes_ = 0;
    std::string err_;
    bool initialized_ = false;
};

} // namespace cfr
