#pragma once
// Pure logic for "texture quality under VRAM pressure": decide which sampled textures lose their top mip levels,
// and remap every later reference (copy regions, barrier ranges, view ranges) so the game never notices.
// No device calls here, so it is unit tested without a GPU.

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace cfr::layer {

enum class TextureQuality : int { Off = 0, Soft = 1, Strong = 2 };

inline uint32_t trimLevelsForQuality(TextureQuality q) {
    switch (q) {
        case TextureQuality::Soft: return 1;
        case TextureQuality::Strong: return 2;
        default: return 0;
    }
}

constexpr uint64_t kTrimMinImageBytes = 8ull * 1024 * 1024; // only genuinely big textures are trimmed
constexpr uint32_t kTrimMinRemainingMips = 3;
constexpr uint32_t kTrimMinRemainingDim = 64;

struct TrimImageDesc {
    VkImageType imageType = VK_IMAGE_TYPE_2D;
    VkImageTiling tiling = VK_IMAGE_TILING_OPTIMAL;
    VkImageCreateFlags flags = 0;
    VkImageUsageFlags usage = 0;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkExtent3D extent{1, 1, 1};
    uint32_t mipLevels = 1;
    uint32_t arrayLayers = 1;
};

// Rough size in bytes (4 bytes per texel, full mip chain). Good enough to tell big textures from small ones.
inline uint64_t estimateImageBytes(const TrimImageDesc& d) {
    uint64_t base = static_cast<uint64_t>(d.extent.width) * d.extent.height * std::max<uint32_t>(1, d.extent.depth) *
                    std::max<uint32_t>(1, d.arrayLayers) * 4ull;
    return d.mipLevels > 1 ? base + base / 3 : base;
}

// Returns how many top mip levels to drop (0 = leave the image alone).
// Only plain sampled, upload-only 2D textures qualify: render targets, storage images, images that are read back or
// used as blit/copy sources (mip generation!), sparse, cube and aliased images are never touched.
inline uint32_t decideTrimLevels(const TrimImageDesc& d, TextureQuality quality, uint32_t vramPressurePct,
                                 uint32_t thresholdPct, bool deviceFeaturesSafe,
                                 bool allowTransferSrcForTests = false) {
    const uint32_t want = trimLevelsForQuality(quality);
    if (want == 0 || !deviceFeaturesSafe) return 0;
    if (vramPressurePct < thresholdPct) return 0;
    if (d.imageType != VK_IMAGE_TYPE_2D || d.tiling != VK_IMAGE_TILING_OPTIMAL) return 0;
    if (d.samples != VK_SAMPLE_COUNT_1_BIT) return 0;
    const VkImageCreateFlags allowedFlags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    if (d.flags & ~allowedFlags) return 0;
    VkImageUsageFlags allowedUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (allowTransferSrcForTests) allowedUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT; // lab only: lets a test read mips back
    if (!(d.usage & VK_IMAGE_USAGE_SAMPLED_BIT) || (d.usage & ~allowedUsage)) return 0;
    if (estimateImageBytes(d) < kTrimMinImageBytes) return 0;
    uint32_t k = want;
    while (k > 0 && (d.mipLevels < k + kTrimMinRemainingMips ||
                     std::min(d.extent.width, d.extent.height) >> k < kTrimMinRemainingDim)) --k;
    return k;
}

inline VkExtent3D trimExtent(VkExtent3D e, uint32_t k) {
    return {std::max<uint32_t>(1, e.width >> k), std::max<uint32_t>(1, e.height >> k), e.depth};
}

// A buffer->image copy region addressed to an original mip level. False = region targets a dropped level: skip it.
inline bool remapBufferImageRegion(VkBufferImageCopy& r, uint32_t k) {
    if (r.imageSubresource.mipLevel < k) return false;
    r.imageSubresource.mipLevel -= k;
    return true;
}

inline bool remapImageCopyDst(VkImageCopy& r, uint32_t k) {
    if (r.dstSubresource.mipLevel < k) return false;
    r.dstSubresource.mipLevel -= k;
    return true;
}

inline bool remapImageBlitDst(VkImageBlit& r, uint32_t k) {
    if (r.dstSubresource.mipLevel < k) return false;
    r.dstSubresource.mipLevel -= k;
    return true;
}

// Subresource range remap. Returns false when the range only covers dropped levels (caller decides: barriers are
// dropped, views are clamped to the smallest remaining base level via clampToFirstLevel).
inline bool remapMipRange(uint32_t& baseMip, uint32_t& levelCount, uint32_t k) {
    if (levelCount == VK_REMAINING_MIP_LEVELS) {
        baseMip = baseMip > k ? baseMip - k : 0;
        return true;
    }
    const uint64_t end = static_cast<uint64_t>(baseMip) + levelCount;
    if (end <= k) return false;
    const uint32_t newBase = baseMip > k ? baseMip - k : 0;
    baseMip = newBase;
    levelCount = static_cast<uint32_t>(end - k) - newBase;
    return levelCount > 0;
}

inline void clampToFirstLevel(uint32_t& baseMip, uint32_t& levelCount) {
    baseMip = 0;
    levelCount = 1;
}

} // namespace cfr::layer
