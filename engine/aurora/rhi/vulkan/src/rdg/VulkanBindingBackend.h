#pragma once

#include "VulkanDescriptorHeapLayout.h"
#include "VulkanGraphResources.h"

#include <array>
#include <memory>

namespace sky::aurora {
    struct VulkanFrameHeapBindState {
        bool enabled = false;
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        VkBindHeapInfoEXT resourceHeap{VK_STRUCTURE_TYPE_BIND_HEAP_INFO_EXT};
        VkBindHeapInfoEXT samplerHeap{VK_STRUCTURE_TYPE_BIND_HEAP_INFO_EXT};
#endif
    };

    struct VulkanGraphicsBindState {
        VkPipelineLayout layout = VK_NULL_HANDLE;
        struct BoundSet {
            VkDescriptorSet descriptor = VK_NULL_HANDLE;
            const uint32_t *offsets    = nullptr;
            uint32_t        offsetCnt  = 0;
        };
        std::array<BoundSet, MAX_SHADER_SETS> sets{};
        bool                                  boundBindlessSet = false;
        VulkanHeapPushHeader                  heapPush{};
        bool                                  hasHeapPush = false;
    };

    // Abstracts Vulkan resource binding between VulkanDescriptorSetBackend and VulkanDescriptorHeapBackend.
    class IVulkanBindingBackend {
    public:
        virtual ~IVulkanBindingBackend() = default;

        virtual bool UsesDescriptorHeap() const noexcept
        {
            return false;
        }

        // Binds active descriptor heaps at the start of primary and parallel secondary command buffers.
        virtual void BeginCommandBuffer(const VulkanDeviceFunctions &fn,
                                        VkCommandBuffer              command,
                                        const VulkanFrameHeapBindState &heaps) const noexcept
        {
            (void)fn;
            (void)command;
            (void)heaps;
        }

        virtual std::variant<FrameError, VulkanFrameBindings>
        ResolveBindings(VulkanRenderBackend                        &backend,
                        BackendFrameSlot                            slot,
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

    std::shared_ptr<const IVulkanBindingBackend> CreateVulkanDescriptorSetBackend(VulkanDevice &device);
    std::shared_ptr<const IVulkanBindingBackend> CreateVulkanDescriptorHeapBackend(VulkanDevice &device);
} // namespace sky::aurora
