#include "cfr/render/SplitRender.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <future>

#include "SplitShaders.inc"

namespace cfr {

namespace {
using Clock = std::chrono::steady_clock;
double msSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}
} // namespace

SplitRender::~SplitRender() { shutdown(); }

void SplitRender::freeAll() {
    if (g0_) {
        g0_->freeBuffer(tex0_); g0_->freeBuffer(texAll_); g0_->freeBuffer(out0_); g0_->freeBuffer(outRef_);
        g0_->freeBuffer(upload0_); g0_->freeBuffer(remote0_); g0_->freeBuffer(hostRead_);
    }
    if (g1_) { g1_->freeBuffer(tex1_); g1_->freeBuffer(out1_); g1_->freeBuffer(readback1_); }
}

void SplitRender::shutdown() {
    if (initialized_ || g0_) freeAll();
    initialized_ = false;
    g0_ = g1_ = nullptr;
}

bool SplitRender::fillTextures(VulkanComputeRunner& r, VulkanBufferAllocation& buf, uint64_t bytes,
                               uint32_t ownersCount, uint32_t ownerId, uint32_t localObjects) {
    const int pipe = (&r == g0_) ? fill0_ : fill1_;
    const uint64_t totalWords = bytes / 4;
    const uint32_t gx = 4096;                       // 4096 groups * 256 threads = 1M words per row
    const uint32_t rowWords = gx * 256u;
    const uint32_t rows = static_cast<uint32_t>((totalWords + rowWords - 1) / rowWords);
    ComputePushConstants pc{};
    pc.dstWidth = rowWords;
    pc.dstHeight = static_cast<uint32_t>(totalWords);   // totalWords (fits: textures are limited below 4 GB)
    pc.srcWidth = opt_.regionWords;
    pc.srcHeight = ownersCount;
    pc.yOffset = ownerId;
    (void)localObjects;
    double ms = 0;
    if (rows > 65535) return false;
    return r.dispatchCustom(pipe, buf.buffer, bytes, buf.buffer, bytes, pc, gx, rows, ms);
}

bool SplitRender::dispatchObjects(VulkanComputeRunner& r, int pipe, const VulkanBufferAllocation& tex, uint64_t texBytes,
                                  VulkanBufferAllocation& out, uint32_t ownersCount, uint32_t ownerId, uint32_t frame, double& ms) {
    ComputePushConstants pc{};
    pc.dstWidth = opt_.width;
    pc.dstHeight = opt_.height;
    pc.srcWidth = opt_.regionWords;
    pc.srcHeight = ownersCount;
    pc.yOffset = ownerId;
    pc.frameIndex = frame;
    pc.iterations = opt_.objects;
    return r.dispatchCustom(pipe, tex.buffer, texBytes, out.buffer, outBytes_, pc, (opt_.width + 15) / 16, (opt_.height + 15) / 16, ms);
}

bool SplitRender::initialize(VulkanComputeRunner& gpu0, VulkanComputeRunner& gpu1, const SplitRenderOptions& opt) {
    shutdown();
    if (!gpu0.isValid() || !gpu1.isValid()) { err_ = "нужны две видеокарты"; return false; }
    g0_ = &gpu0;
    g1_ = &gpu1;
    opt_ = opt;
    opt_.regionWords = std::max<uint32_t>(opt_.regionWords, 64u);
    outBytes_ = static_cast<uint64_t>(opt_.width) * opt_.height * 8ull;

    auto add = [&](VulkanComputeRunner& r, const uint32_t* code, size_t n) { return r.addCustomPipeline(code, n); };
    objects0_ = add(gpu0, cfr::shaders::kSplitObjectsSpv, std::size(cfr::shaders::kSplitObjectsSpv));
    objects1_ = add(gpu1, cfr::shaders::kSplitObjectsSpv, std::size(cfr::shaders::kSplitObjectsSpv));
    fill0_ = add(gpu0, cfr::shaders::kSplitTexfillSpv, std::size(cfr::shaders::kSplitTexfillSpv));
    fill1_ = add(gpu1, cfr::shaders::kSplitTexfillSpv, std::size(cfr::shaders::kSplitTexfillSpv));
    merge0_ = add(gpu0, cfr::shaders::kSplitMergeSpv, std::size(cfr::shaders::kSplitMergeSpv));
    if (objects0_ < 0 || objects1_ < 0 || fill0_ < 0 || fill1_ < 0 || merge0_ < 0) {
        err_ = "не удалось создать вычислительные пайплайны";
        return false;
    }

    // Texture memory: GPU 0 holds objects 0,2,4,... and GPU 1 holds objects 1,3,5,...; the reference holds all.
    const uint64_t perObject = static_cast<uint64_t>(opt_.regionWords) * 4ull;
    const uint32_t n0 = (opt_.objects + 1) / 2, n1 = opt_.objects / 2;
    tex0Bytes_ = perObject * n0;
    tex1Bytes_ = perObject * std::max<uint32_t>(n1, 1);
    texAllBytes_ = perObject * opt_.objects;
    const uint64_t limit0 = gpu0.maxStorageBufferRange(), limit1 = gpu1.maxStorageBufferRange();
    if ((limit0 && texAllBytes_ > limit0) || (limit1 && tex1Bytes_ > limit1)) {
        err_ = "текстуры не помещаются в один storage-буфер этой видеокарты (уменьшите размер)";
        return false;
    }

    if (!gpu0.allocateDeviceBuffer(tex0Bytes_, tex0_) || !gpu1.allocateDeviceBuffer(tex1Bytes_, tex1_) ||
        !gpu0.allocateDeviceBuffer(texAllBytes_, texAll_) ||
        !gpu0.allocateDeviceBuffer(outBytes_, out0_) || !gpu1.allocateDeviceBuffer(outBytes_, out1_) ||
        !gpu0.allocateDeviceBuffer(outBytes_, outRef_) || !gpu0.allocateDeviceBuffer(outBytes_, remote0_) ||
        !gpu1.allocateStagingBuffer(outBytes_, true, readback1_) || !gpu0.allocateStagingBuffer(outBytes_, false, upload0_) ||
        !gpu0.allocateStagingBuffer(outBytes_, true, hostRead_)) {
        err_ = "не хватило памяти под буферы сцены";
        freeAll();
        return false;
    }

    if (!fillTextures(gpu0, tex0_, tex0Bytes_, 2, 0, n0) || !fillTextures(gpu1, tex1_, tex1Bytes_, 2, 1, n1) ||
        !fillTextures(gpu0, texAll_, texAllBytes_, 1, 0, opt_.objects)) {
        err_ = "не удалось заполнить текстуры";
        freeAll();
        return false;
    }
    initialized_ = true;
    return true;
}

bool SplitRender::renderFrame(uint32_t frameIndex, bool reference, SplitRenderStats& out, std::vector<uint32_t>* mergedColor) {
    if (!initialized_) return false;
    out = {};
    out.texBytesGpu0 = tex0Bytes_;
    out.texBytesGpu1 = tex1Bytes_;
    out.texBytesSingle = texAllBytes_;
    out.transferMB = static_cast<double>(outBytes_) / (1024.0 * 1024.0);

    auto frameT0 = Clock::now();
    double g1ms = 0, xferMs = 0;
    bool ok1 = true;
    // GPU 1: render its objects, then move color+depth to GPU 0's upload staging (host memory) on a worker thread.
    auto fut = std::async(std::launch::async, [&]() -> bool {
        if (!dispatchObjects(*g1_, objects1_, tex1_, tex1Bytes_, out1_, 2, 1, frameIndex, g1ms)) return false;
        auto x0 = Clock::now();
        double rb = 0;
        if (!g1_->copyBufferSync(out1_.buffer, 0, readback1_.buffer, 0, outBytes_, rb)) return false;
        std::memcpy(upload0_.mappedPtr, readback1_.mappedPtr, static_cast<size_t>(outBytes_));
        xferMs = msSince(x0);
        return true;
    });

    double g0ms = 0;
    bool ok0 = dispatchObjects(*g0_, objects0_, tex0_, tex0Bytes_, out0_, 2, 0, frameIndex, g0ms);
    ok1 = fut.get();
    if (!ok0 || !ok1) { err_ = "ошибка рендера части кадра"; return false; }

    // Upload remote result into GPU 0 and merge by depth.
    auto u0 = Clock::now();
    double up = 0;
    if (!g0_->copyBufferSync(upload0_.buffer, 0, remote0_.buffer, 0, outBytes_, up)) { err_ = "ошибка загрузки на GPU 0"; return false; }
    xferMs += msSince(u0);
    ComputePushConstants pc{};
    pc.dstWidth = opt_.width;
    pc.dstHeight = opt_.height;
    double mergeMs = 0;
    if (!g0_->dispatchCustom(merge0_, remote0_.buffer, outBytes_, out0_.buffer, outBytes_, pc, (opt_.width + 15) / 16, (opt_.height + 15) / 16, mergeMs)) {
        err_ = "ошибка слияния по глубине";
        return false;
    }
    out.frameMs = msSince(frameT0);
    out.gpu0RenderMs = g0ms;
    out.gpu1RenderMs = g1ms;
    out.transferMs = xferMs;
    out.mergeMs = mergeMs;

    if (reference || mergedColor) {
        double refMs = 0;
        auto r0 = Clock::now();
        if (!dispatchObjects(*g0_, objects0_, texAll_, texAllBytes_, outRef_, 1, 0, frameIndex, refMs)) { err_ = "ошибка эталона"; return false; }
        out.singleFrameMs = msSince(r0);
        double ms = 0;
        std::vector<uint32_t> merged(static_cast<size_t>(opt_.width) * opt_.height * 2), ref(merged.size());
        if (!g0_->copyBufferSync(out0_.buffer, 0, hostRead_.buffer, 0, outBytes_, ms)) return false;
        std::memcpy(merged.data(), hostRead_.mappedPtr, static_cast<size_t>(outBytes_));
        if (!g0_->copyBufferSync(outRef_.buffer, 0, hostRead_.buffer, 0, outBytes_, ms)) return false;
        std::memcpy(ref.data(), hostRead_.mappedPtr, static_cast<size_t>(outBytes_));
        const size_t px = merged.size() / 2;
        for (size_t i = 0; i < px; ++i) {
            const uint32_t a = merged[i * 2], b = ref[i * 2];
            if (a == b) continue;
            out.differingPixels++;
            for (int sh = 0; sh < 24; sh += 8) {
                int d = std::abs(static_cast<int>((a >> sh) & 0xFF) - static_cast<int>((b >> sh) & 0xFF));
                out.maxChannelDiff = std::max(out.maxChannelDiff, d);
            }
        }
        if (mergedColor) {
            mergedColor->resize(px);
            for (size_t i = 0; i < px; ++i) (*mergedColor)[i] = merged[i * 2];
        }
    }
    return true;
}

} // namespace cfr
