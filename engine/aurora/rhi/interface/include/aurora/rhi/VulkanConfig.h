#pragma once

#include <cstdint>

namespace sky::aurora {
    struct VulkanConfig {
        bool dynamicRendering            = true;
        bool preferRenderPassOnTbdr      = true;
        bool allowSynchronization2       = true;
        bool allowDescriptorIndexing     = true;
        bool allowDepthStencilResolve    = true;
        bool allowDedicatedTransferQueue = true;
    };
} // namespace sky::aurora
