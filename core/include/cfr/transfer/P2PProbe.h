#pragma once

#include "cfr/transfer/TransferTypes.h"
#include "cfr/transfer/VulkanContext.h"

namespace cfr {

// Honest runtime probe for Vulkan Multi-GPU Device Groups and Peer-to-Peer memory copy features.
// Never fakes or assumes P2P support — falls back transparently to System RAM Staging when unavailable.
class P2PProbe {
public:
    P2PProbeResult probe(const VulkanContext& vkCtx) const;
};

} // namespace cfr
