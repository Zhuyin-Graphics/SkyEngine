//
// Created on 2026/04/07.
//

#include <VulkanBuffer.h>
#include <VulkanConversion.h>
#include <VulkanDevice.h>
#include <VulkanEncoder.h>
#include <VulkanImage.h>
#include <core/logger/Logger.h>

namespace sky::aurora {

    static void FixImageSubresourceLayers(VkImageSubresourceLayers &subresource, VkFormat format)
    {
        if (subresource.aspectMask == 0) {
            subresource.aspectMask = InferImageAspectFlags(format, true);
        }
    }

    // ---- VulkanBlitEncoder ----

    VulkanBlitEncoder::VulkanBlitEncoder(VulkanDevice &device, VkCommandBuffer cmd) : owner(device), fn(device.GetDeviceFn()), cmd(cmd)
    {
    }

    void VulkanBlitEncoder::CopyBuffer(Buffer *src, Buffer *dst, uint64_t size, uint64_t srcOffset, uint64_t dstOffset)
    {
        if (src == nullptr || dst == nullptr || src->GetDevice() != &owner || dst->GetDevice() != &owner) {
            LOG_E("AuroraVulkan", "CopyBuffer received null or foreign buffer");
            return;
        }
        VkBufferCopy region = {};
        region.srcOffset    = srcOffset;
        region.dstOffset    = dstOffset;
        region.size         = size;
        fn.vkCmdCopyBuffer(cmd, static_cast<VulkanBuffer *>(src)->GetNativeHandle(), static_cast<VulkanBuffer *>(dst)->GetNativeHandle(), 1, &region);
    }

    void VulkanBlitEncoder::CopyBufferToImage(Buffer *src, Image *dst, const std::vector<BufferImageCopy> &regions)
    {
        if (src == nullptr || dst == nullptr || src->GetDevice() != &owner || dst->GetDevice() != &owner || regions.empty()) {
            return;
        }
        const auto                     dstFormat = static_cast<VulkanImage *>(dst)->GetVkFormat();
        std::vector<VkBufferImageCopy> vkRegions(regions.size());
        for (size_t i = 0; i < regions.size(); ++i) {
            auto &s             = regions[i];
            auto &d             = vkRegions[i];
            d.bufferOffset      = s.bufferOffset;
            d.bufferRowLength   = s.bufferRowLength;
            d.bufferImageHeight = s.bufferImageHeight;
            d.imageSubresource  = FromImageSubRangeLayers(s.subRange);
            FixImageSubresourceLayers(d.imageSubresource, dstFormat);
            d.imageOffset = {s.imageOffset.x, s.imageOffset.y, s.imageOffset.z};
            d.imageExtent = {s.imageExtent.width, s.imageExtent.height, s.imageExtent.depth};
        }
        fn.vkCmdCopyBufferToImage(cmd, static_cast<VulkanBuffer *>(src)->GetNativeHandle(), static_cast<VulkanImage *>(dst)->GetNativeHandle(),
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<uint32_t>(vkRegions.size()), vkRegions.data());
    }

    void VulkanBlitEncoder::CopyImageToBuffer(Image *src, Buffer *dst, const std::vector<BufferImageCopy> &regions)
    {
        if (src == nullptr || dst == nullptr || src->GetDevice() != &owner || dst->GetDevice() != &owner || regions.empty()) {
            return;
        }
        const auto                     srcFormat = static_cast<VulkanImage *>(src)->GetVkFormat();
        std::vector<VkBufferImageCopy> vkRegions(regions.size());
        for (size_t i = 0; i < regions.size(); ++i) {
            auto &s             = regions[i];
            auto &d             = vkRegions[i];
            d.bufferOffset      = s.bufferOffset;
            d.bufferRowLength   = s.bufferRowLength;
            d.bufferImageHeight = s.bufferImageHeight;
            d.imageSubresource  = FromImageSubRangeLayers(s.subRange);
            FixImageSubresourceLayers(d.imageSubresource, srcFormat);
            d.imageOffset = {s.imageOffset.x, s.imageOffset.y, s.imageOffset.z};
            d.imageExtent = {s.imageExtent.width, s.imageExtent.height, s.imageExtent.depth};
        }
        fn.vkCmdCopyImageToBuffer(cmd, static_cast<VulkanImage *>(src)->GetNativeHandle(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  static_cast<VulkanBuffer *>(dst)->GetNativeHandle(), static_cast<uint32_t>(vkRegions.size()), vkRegions.data());
    }

} // namespace sky::aurora
