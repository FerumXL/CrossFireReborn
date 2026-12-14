#include "cfr/render/AfrPipeline.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

#include "cfr/common/Logger.h"

namespace cfr {

namespace {
using Clock = std::chrono::steady_clock;
double msSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}
} // namespace

AfrPipeline::~AfrPipeline() { shutdown(); }

bool AfrPipeline::initialize(VulkanComputeRunner& primary, VulkanComputeRunner* secondary, const AfrPipelineOptions& opt) {
    shutdown();
    if (!primary.isValid()) return false;
    primary_ = &primary;
    secondary_ = (secondary && secondary->isValid()) ? secondary : nullptr;
    opt_ = opt;
    opt_.slots = std::clamp<uint32_t>(opt_.slots, 2u, 8u);
    frameBytes_ = static_cast<uint64_t>(opt_.width) * opt_.height * sizeof(uint32_t);

    slots_.clear();
    slots_.resize(opt_.slots);
    for (auto& s : slots_) {
        if (!primary_->allocateDeviceBuffer(frameBytes_, s.gpu0Out)) { freeAll(); return false; }
        if (secondary_) {
            if (!secondary_->allocateDeviceBuffer(frameBytes_, s.gpu1Out) ||
                !secondary_->allocateStagingBuffer(frameBytes_, /*isReadback=*/true, s.gpu1Readback) ||
                !primary_->allocateStagingBuffer(frameBytes_, /*isReadback=*/false, s.gpu0Upload)) {
                freeAll();
                return false;
            }
        }
    }
    if (!primary_->allocateDeviceBuffer(frameBytes_, fallbackOut_) ||
        !primary_->allocateStagingBuffer(frameBytes_, /*isReadback=*/true, hostRead_)) {
        freeAll();
        return false;
    }
    stats_ = {};
    gpu1Done_ = 0;
    gpu1TransferSum_ = gpu1RenderSum_ = 0;
    gpu1Disabled_.store(secondary_ == nullptr);
    if (!secondary_) stats_.disableReason = "second GPU unavailable";
    stats_.gpu1Disabled = gpu1Disabled_.load();
    initialized_ = true;
    return true;
}

void AfrPipeline::freeAll() {
    for (auto& s : slots_) {
        if (s.job.valid()) s.job.wait();
        if (primary_) { primary_->freeBuffer(s.gpu0Out); primary_->freeBuffer(s.gpu0Upload); }
        if (secondary_) { secondary_->freeBuffer(s.gpu1Out); secondary_->freeBuffer(s.gpu1Readback); }
    }
    slots_.clear();
    if (primary_) { primary_->freeBuffer(fallbackOut_); primary_->freeBuffer(hostRead_); }
    order_.clear();
}

void AfrPipeline::shutdown() {
    if (!initialized_ && slots_.empty()) return;
    freeAll();
    initialized_ = false;
}

bool AfrPipeline::renderOnGpu0(Slot& s, uint32_t frame) {
    ComputePushConstants pc{};
    pc.dstWidth = opt_.width;
    pc.dstHeight = opt_.height;
    pc.yOffset = 0;
    pc.frameIndex = frame;
    pc.iterations = opt_.shaderIterations;
    double ms = 0;
    return primary_->dispatchScene(s.gpu0Out.buffer, frameBytes_, pc, opt_.height, ms);
}

bool AfrPipeline::renderOnGpu1AndTransfer(Slot& s, uint32_t frame) {
    if (injectFail_.load()) return false;
    if (uint32_t stall = injectStallMs_.load()) std::this_thread::sleep_for(std::chrono::milliseconds(stall));
    ComputePushConstants pc{};
    pc.dstWidth = opt_.width;
    pc.dstHeight = opt_.height;
    pc.yOffset = 0;
    pc.frameIndex = frame;
    pc.iterations = opt_.shaderIterations;
    double renderMs = 0;
    if (!secondary_->dispatchScene(s.gpu1Out.buffer, frameBytes_, pc, opt_.height, renderMs)) return false;
    auto t0 = Clock::now();
    double rb = 0, up = 0;
    if (!secondary_->copyBufferSync(s.gpu1Out.buffer, 0, s.gpu1Readback.buffer, 0, frameBytes_, rb)) return false;
    std::memcpy(s.gpu0Upload.mappedPtr, s.gpu1Readback.mappedPtr, static_cast<size_t>(frameBytes_));
    if (!primary_->copyBufferSync(s.gpu0Upload.buffer, 0, s.gpu0Out.buffer, 0, frameBytes_, up)) return false;
    s.gpu1RenderMs = renderMs;
    s.gpu1TransferMs = msSince(t0);
    return true;
}

bool AfrPipeline::slotReusable(Slot& s) {
    if (s.queued) return false;
    if (!s.job.valid()) return true;
    return s.job.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

bool AfrPipeline::ringFull() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return order_.size() >= slots_.size();
}

size_t AfrPipeline::inFlight() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return order_.size();
}

bool AfrPipeline::submit(uint32_t frameIndex) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_ || order_.size() >= slots_.size()) return false;
    size_t idx = slots_.size();
    for (size_t i = 0; i < slots_.size(); ++i) {
        if (slotReusable(slots_[i])) { idx = i; break; }
    }
    if (idx == slots_.size()) return false;   // every free slot still has a stalled GPU 1 job writing into it

    Slot& s = slots_[idx];
    if (s.job.valid()) s.job.get();
    s.frame = frameIndex;
    s.gpu = (secondary_ && !gpu1Disabled_.load() && (frameIndex & 1u)) ? 1 : 0;
    s.queued = true;
    s.gpu1RenderMs = s.gpu1TransferMs = 0;
    s.job = std::async(std::launch::async, [this, &s, frameIndex]() -> bool {
        return s.gpu == 1 ? renderOnGpu1AndTransfer(s, frameIndex) : renderOnGpu0(s, frameIndex);
    });
    order_.push_back(idx);
    stats_.submitted++;
    return true;
}

bool AfrPipeline::collectNext(uint32_t& outFrameIndex, std::vector<uint32_t>* outPixels) {
    size_t idx = 0;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (order_.empty()) return false;
        idx = order_.front();
    }
    Slot& s = slots_[idx];

    // Watchdog: GPU 1 frames may time out; GPU 0 frames are waited for (a stuck GPU 0 is a hard error).
    bool ok = false;
    bool timedOut = false;
    if (s.gpu == 1) {
        if (s.job.wait_for(std::chrono::milliseconds(opt_.watchdogMs)) == std::future_status::ready) ok = s.job.get();
        else timedOut = true;
    } else {
        ok = s.job.get();
    }

    VulkanBufferAllocation* deliverFrom = &s.gpu0Out;
    bool usedFallback = false;
    if (s.gpu == 1 && !ok) {
        // GPU 1 failed or stalled: never lose the frame. Re-render it on GPU 0 into a private buffer (a stalled
        // job may still write into this slot's buffer later) and stay on Single GPU from now on.
        gpu1Disabled_.store(true);
        ComputePushConstants pc{};
        pc.dstWidth = opt_.width;
        pc.dstHeight = opt_.height;
        pc.frameIndex = s.frame;
        pc.iterations = opt_.shaderIterations;
        double ms = 0;
        if (!primary_->dispatchScene(fallbackOut_.buffer, frameBytes_, pc, opt_.height, ms)) {
            std::lock_guard<std::mutex> lk(mutex_);
            stats_.lostFrames++;
            order_.pop_front();
            s.queued = false;
            return false;
        }
        deliverFrom = &fallbackOut_;
        usedFallback = true;
    } else if (!ok) {
        std::lock_guard<std::mutex> lk(mutex_);
        stats_.lostFrames++;
        order_.pop_front();
        s.queued = false;
        return false;
    }

    if (outPixels) {
        std::lock_guard<std::mutex> lk(readMutex_);
        double ms = 0;
        if (!primary_->copyBufferSync(deliverFrom->buffer, 0, hostRead_.buffer, 0, frameBytes_, ms)) return false;
        outPixels->resize(static_cast<size_t>(opt_.width) * opt_.height);
        std::memcpy(outPixels->data(), hostRead_.mappedPtr, static_cast<size_t>(frameBytes_));
    }

    std::lock_guard<std::mutex> lk(mutex_);
    outFrameIndex = s.frame;
    stats_.delivered++;
    if (usedFallback) {
        stats_.fallbackFrames++;
        stats_.gpu0Frames++;
        stats_.gpu1Disabled = true;
        stats_.disableReason = timedOut ? "GPU 1 frame exceeded the watchdog limit" : "GPU 1 frame failed";
        Logger::warn("AfrPipeline", "GPU 1 disabled ({}), frame {} re-rendered on GPU 0", stats_.disableReason, s.frame);
    } else if (s.gpu == 1) {
        stats_.gpu1Frames++;
        gpu1Done_++;
        gpu1TransferSum_ += s.gpu1TransferMs;
        gpu1RenderSum_ += s.gpu1RenderMs;
        stats_.maxGpu1TransferMs = std::max(stats_.maxGpu1TransferMs, s.gpu1TransferMs);
        stats_.avgGpu1TransferMs = gpu1TransferSum_ / static_cast<double>(gpu1Done_);
        stats_.avgGpu1RenderMs = gpu1RenderSum_ / static_cast<double>(gpu1Done_);
    } else {
        stats_.gpu0Frames++;
    }
    order_.pop_front();
    s.queued = false;
    return true;
}

AfrPipelineStats AfrPipeline::stats() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return stats_;
}

} // namespace cfr
