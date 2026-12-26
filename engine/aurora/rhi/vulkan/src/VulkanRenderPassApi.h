#pragma once

#include <VulkanFunctions.h>

namespace sky::aurora {

    class VulkanDevice;

    // Vulkan 1.2 RenderPass2 dispatch wrapper for TBDR subpass merging and depth/stencil resolve.
    struct VulkanRenderPassApi {
        static VkResult CreateRenderPass(const VulkanDevice            &device,
                                         const VkRenderPassCreateInfo2 &info2,
                                         VkRenderPass                  *outRenderPass) noexcept;

        static void CmdBeginRenderPass(const VulkanDevice          &device,
                                       VkCommandBuffer              command,
                                       const VkRenderPassBeginInfo &beginInfo,
                                       VkSubpassContents            contents) noexcept;

        static void CmdNextSubpass(const VulkanDevice &device, VkCommandBuffer command, VkSubpassContents contents) noexcept;

        static void CmdEndRenderPass(const VulkanDevice &device, VkCommandBuffer command) noexcept;
    };

} // namespace sky::aurora
