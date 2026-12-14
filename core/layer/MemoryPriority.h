#pragma once
// Pure (Vulkan-header-only, no device calls) logic for choosing VK_EXT_memory_priority values.
// Kept separate from the layer so it can be unit tested without a GPU.

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <atomic>
#include <cstdint>
#include <cstring>

namespace cfr::layer {

enum class AllocClass : uint8_t {
    Unknown = 0,
    RenderTarget,   // color attachment / storage image used as a render target
    DepthStencil,
    Texture,        // sampled image, small or medium
    LargeTexture,   // sampled image above the large-texture threshold
    Buffer,         // vertex/index/uniform/storage buffers (dedicated)
    GenericPool     // sub-allocated block without a dedicated resource (engine allocators)
};

constexpr uint64_t kLargeTextureBytes = 8ull * 1024 * 1024;

inline AllocClass classifyImage(VkImageUsageFlags usage, uint64_t estimatedBytes) {
    if (usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) return AllocClass::DepthStencil;
    if (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                 VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT)) return AllocClass::RenderTarget;
    if (usage & VK_IMAGE_USAGE_SAMPLED_BIT)
        return estimatedBytes >= kLargeTextureBytes ? AllocClass::LargeTexture : AllocClass::Texture;
    if (usage & VK_IMAGE_USAGE_STORAGE_BIT) return AllocClass::RenderTarget;
    return AllocClass::Unknown;
}

// Priorities in [0,1]. Render targets and depth are touched every frame, so they must stay in VRAM.
// Big sampled textures are the first candidates to be demoted by the driver under pressure.
inline float selectMemoryPriority(AllocClass c, uint64_t allocationBytes) {
    switch (c) {
        case AllocClass::DepthStencil: return 1.0f;
        case AllocClass::RenderTarget: return 0.95f;
        case AllocClass::Buffer:       return allocationBytes >= kLargeTextureBytes ? 0.6f : 0.75f;
        case AllocClass::Texture:      return 0.5f;
        case AllocClass::LargeTexture: return 0.25f;
        case AllocClass::GenericPool:  return 0.5f; // unknown content: leave the driver's neutral default
        case AllocClass::Unknown:      return 0.5f;
    }
    return 0.5f;
}

enum class PriorityBucket : uint8_t { High = 0, Normal = 1, Low = 2 };

inline PriorityBucket bucketOf(float priority) {
    if (priority >= 0.75f) return PriorityBucket::High;
    if (priority >= 0.4f) return PriorityBucket::Normal;
    return PriorityBucket::Low;
}

// Live counters shared with the telemetry thread.
struct PriorityStats {
    std::atomic<uint64_t> count[3]{{0}, {0}, {0}};
    std::atomic<uint64_t> bytes[3]{{0}, {0}, {0}};
    std::atomic<uint64_t> gameProvided{0};   // allocations that already carried a game-chosen priority
    std::atomic<uint64_t> injected{0};       // allocations where the layer added a priority
    std::atomic<bool> extensionActive{false};

    void record(float priority, uint64_t size) {
        auto b = static_cast<size_t>(bucketOf(priority));
        count[b].fetch_add(1);
        bytes[b].fetch_add(size);
    }
};

// Walks the pNext chain with memcpy reads of the common header (strict-aliasing safe) and returns the
// first structure of the given type, or nullptr.
#if defined(__GNUC__)
__attribute__((noinline))
#endif
inline const void* findInChain(const void* head, VkStructureType type) {
    struct Hdr { uint32_t sType; uint32_t pad; const void* pNext; };
    const void* p = head;
    while (p) {
        Hdr h;
        std::memcpy(&h, p, sizeof h);
        if (h.sType == static_cast<uint32_t>(type)) return p;
        p = h.pNext;
    }
    return nullptr;
}

inline const VkMemoryPriorityAllocateInfoEXT* findPriorityInfo(const VkMemoryAllocateInfo* info) {
    return static_cast<const VkMemoryPriorityAllocateInfoEXT*>(
        findInChain(info ? info->pNext : nullptr, VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT));
}

inline const VkMemoryDedicatedAllocateInfo* findDedicatedInfo(const VkMemoryAllocateInfo* info) {
    return static_cast<const VkMemoryDedicatedAllocateInfo*>(
        findInChain(info ? info->pNext : nullptr, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO));
}

} // namespace cfr::layer
