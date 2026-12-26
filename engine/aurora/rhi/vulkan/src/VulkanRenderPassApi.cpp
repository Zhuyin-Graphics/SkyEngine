#include "VulkanRenderPassApi.h"

#include "VulkanAllocationCallbacks.h"
#include <VulkanDevice.h>

namespace sky::aurora {

    VkResult VulkanRenderPassApi::CreateRenderPass(const VulkanDevice            &device,
                                                   const VkRenderPassCreateInfo2 &info2,
                                                   VkRenderPass                  *outRenderPass) noexcept
    {
        if (!outRenderPass) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const auto &fn = device.GetDeviceFn();
        if (!fn.vkCreateRenderPass2) {
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        return fn.vkCreateRenderPass2(device.GetNativeHandle(), &info2, GetVulkanAllocationCallbacks(), outRenderPass);
    }

    void VulkanRenderPassApi::CmdBeginRenderPass(const VulkanDevice          &device,
                                                 VkCommandBuffer              command,
                                                 const VkRenderPassBeginInfo &beginInfo,
                                                 VkSubpassContents            contents) noexcept
    {
        const auto &fn = device.GetDeviceFn();
        if (fn.vkCmdBeginRenderPass2) {
            VkSubpassBeginInfo subBegin{VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO};
            subBegin.contents = contents;
            fn.vkCmdBeginRenderPass2(command, &beginInfo, &subBegin);
        }
    }

    void VulkanRenderPassApi::CmdNextSubpass(const VulkanDevice &device, VkCommandBuffer command, VkSubpassContents contents) noexcept
    {
        const auto &fn = device.GetDeviceFn();
        if (fn.vkCmdNextSubpass2) {
            VkSubpassBeginInfo subBegin{VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO};
            subBegin.contents = contents;
            VkSubpassEndInfo subEnd{VK_STRUCTURE_TYPE_SUBPASS_END_INFO};
            fn.vkCmdNextSubpass2(command, &subBegin, &subEnd);
        }
    }

    void VulkanRenderPassApi::CmdEndRenderPass(const VulkanDevice &device, VkCommandBuffer command) noexcept
    {
        const auto &fn = device.GetDeviceFn();
        if (fn.vkCmdEndRenderPass2) {
            VkSubpassEndInfo subEnd{VK_STRUCTURE_TYPE_SUBPASS_END_INFO};
            fn.vkCmdEndRenderPass2(command, &subEnd);
        }
    }

} // namespace sky::aurora
