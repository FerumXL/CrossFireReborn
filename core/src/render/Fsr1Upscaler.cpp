#include "cfr/render/Fsr1Upscaler.h"

#include <algorithm>
#include <cmath>

namespace cfr {

namespace {

uint32_t align16(uint32_t v) {
    uint32_t aligned = ((v + 8u) / 16u) * 16u;
    return std::max<uint32_t>(64u, aligned);
}

} // namespace

std::pair<uint32_t, uint32_t> Fsr1Upscaler::computeInternalResolution(
    uint32_t outputWidth,
    uint32_t outputHeight,
    Fsr1Preset preset) {
    if (preset == Fsr1Preset::Off) {
        return {std::max<uint32_t>(64u, outputWidth), std::max<uint32_t>(64u, outputHeight)};
    }
    const double scale = fsr1ScaleFactor(preset);
    uint32_t iw = align16(static_cast<uint32_t>(std::round(static_cast<double>(outputWidth) * scale)));
    uint32_t ih = align16(static_cast<uint32_t>(std::round(static_cast<double>(outputHeight) * scale)));
    iw = std::min(iw, outputWidth);
    ih = std::min(ih, outputHeight);
    return {iw, ih};
}

bool Fsr1Upscaler::execute(
    VulkanComputeRunner& runner,
    VkBuffer internalSrcBuffer,
    uint64_t internalSrcBytes,
    VkBuffer easuMidBuffer,
    uint64_t outputBytes,
    VkBuffer finalDstBuffer,
    uint32_t internalWidth,
    uint32_t internalHeight,
    uint32_t outputWidth,
    uint32_t outputHeight,
    float rcasSharpness,
    double& outEasuMs,
    double& outRcasMs) const {
    outEasuMs = 0.0;
    outRcasMs = 0.0;

    ComputePushConstants pc{};
    pc.dstWidth = outputWidth;
    pc.dstHeight = outputHeight;
    pc.srcWidth = internalWidth;
    pc.srcHeight = internalHeight;
    pc.sharpness = std::clamp(rcasSharpness, 0.0f, 1.0f);

    // Pass 1: EASU (Edge-Adaptive Spatial Upsampling)
    if (!runner.dispatchFsr1Easu(internalSrcBuffer, internalSrcBytes, easuMidBuffer, outputBytes, pc, outEasuMs)) {
        return false;
    }

    // Pass 2: RCAS (Robust Contrast-Adaptive Sharpening)
    pc.srcWidth = outputWidth;
    pc.srcHeight = outputHeight;
    if (!runner.dispatchFsr1Rcas(easuMidBuffer, outputBytes, finalDstBuffer, outputBytes, pc, outRcasMs)) {
        return false;
    }

    return true;
}

} // namespace cfr
