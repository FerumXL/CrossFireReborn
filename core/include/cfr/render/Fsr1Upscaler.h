#pragma once

#include <cstdint>
#include <utility>

#include "cfr/render/ComputePipelineHelper.h"
#include "cfr/render/RenderTypes.h"

namespace cfr {

// AMD FidelityFX Super Resolution 1.0 (FSR 1.0) two-pass upscaler:
//   Pass 1: EASU (Edge-Adaptive Spatial Upsampling) internalRes -> outputRes
//   Pass 2: RCAS (Robust Contrast-Adaptive Sharpening) outputRes -> outputRes
class Fsr1Upscaler {
public:
    // Computes aligned internal render resolution (multiple of 16) for a given FSR 1.0 preset.
    static std::pair<uint32_t, uint32_t> computeInternalResolution(
        uint32_t outputWidth,
        uint32_t outputHeight,
        Fsr1Preset preset);

    // Executes EASU -> RCAS on the target VulkanComputeRunner.
    bool execute(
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
        double& outRcasMs) const;
};

} // namespace cfr
