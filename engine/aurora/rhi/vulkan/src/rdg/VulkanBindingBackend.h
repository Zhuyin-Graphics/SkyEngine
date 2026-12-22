#pragma once

#include "VulkanGraphResources.h"

#include <array>
#include <memory>

namespace sky::aurora {
    struct VulkanGraphicsBindState {
        VkPipelineLayout layout = VK_NULL_HANDLE;
        struct BoundSet {
            VkDescriptorSet descriptor = VK_NULL_HANDLE;
            const uint32_t *offsets    = nullptr;
            uint32_t        offsetCnt  = 0;
        };
        std::array<BoundSet, MAX_SHADER_SETS> sets{};
    };

    // Abstracts Vulkan resource binding so Phase 5 can drop VK_EXT_descriptor_heap behind the same seam.
    class IVulkanBindingBackend {
    public:
        virtual ~IVulkanBindingBackend() = default;

        virtual std::variant<FrameError, VulkanFrameBindings>
        ResolveBindings(VulkanDeviceFrameContext                   &context,
                        const DeviceFrameLease                     &lease,
                        VulkanGraphResources                       &resources,
                        VulkanShader                               &shader,
                        const FrameBindingGroups                   &groups,
                        std::optional<uint32_t>                     readOnlyDepthPhysical = {},
                        const VulkanInputAttachmentContext         *inputCtx              = nullptr,
                        VulkanGraphResources::DescriptorWriteBatch *writeBatch            = nullptr) const = 0;

        virtual void FlushWrites(VulkanDevice &device, VulkanGraphResources::DescriptorWriteBatch &batch) const noexcept = 0;

        virtual void BindGraphics(const VulkanDeviceFunctions &fn,
                                  VkCommandBuffer              command,
                                  VulkanGraphicsBindState     &state,
                                  const VulkanDraw            &draw) const noexcept = 0;

        virtual void BindCompute(const VulkanDeviceFunctions &fn,
                                 VkCommandBuffer              command,
                                 const VulkanComputeStep     &step) const noexcept = 0;
    };

    std::shared_ptr<const IVulkanBindingBackend> CreateVulkanDescriptorSetBackend();
} // namespace sky::aurora
