#pragma once

#include <VulkanFunctions.h>

#include <vector>

namespace sky::aurora {

    class VulkanDevice;

    // Pre-translated Vulkan 1.0/1.1 sync1 barrier payload cached at frame-compile time.
    struct VulkanSync1Barriers {
        VkPipelineStageFlags               srcStageMask    = 0;
        VkPipelineStageFlags               dstStageMask    = 0;
        VkDependencyFlags                  dependencyFlags = 0;
        std::vector<VkMemoryBarrier>       memory;
        std::vector<VkBufferMemoryBarrier> buffers;
        std::vector<VkImageMemoryBarrier>  images;
        bool                               valid           = false;

        void Clear() noexcept
        {
            srcStageMask    = 0;
            dstStageMask    = 0;
            dependencyFlags = 0;
            memory.clear();
            buffers.clear();
            images.clear();
            valid = false;
        }
    };

    // Unified Vulkan sync2 -> sync1 translation exit for barriers and queue submissions.
    struct VulkanSync {
        static VkPipelineStageFlags TranslateStageMask2To1(VkPipelineStageFlags2 stage2,
                                                           bool                  isSrc,
                                                           bool                  hasGeometryShader     = false,
                                                           bool                  hasTessellationShader = false) noexcept;

        static VkAccessFlags TranslateAccessMask2To1(VkAccessFlags2 access2) noexcept;

        static void TranslateDependencyInfo(const VkDependencyInfo &dep2,
                                            VulkanSync1Barriers    &out,
                                            bool                    hasGeometryShader     = false,
                                            bool                    hasTessellationShader = false);

        static void CmdPipelineBarrier(const VulkanDevice     &device,
                                       VkCommandBuffer         command,
                                       const VkDependencyInfo &dep2) noexcept;

        static void CmdPipelineBarrierCached(const VulkanDevice        &device,
                                             VkCommandBuffer            command,
                                             const VkDependencyInfo    &dep2,
                                             const VulkanSync1Barriers &cached) noexcept;

        static VkResult QueueSubmit(const VulkanDevice  &device,
                                    VkQueue              queue,
                                    const VkSubmitInfo2 &submit2,
                                    VkFence              fence,
                                    bool                 hasTimelineWait   = false,
                                    bool                 hasTimelineSignal = false) noexcept;
    };

} // namespace sky::aurora
