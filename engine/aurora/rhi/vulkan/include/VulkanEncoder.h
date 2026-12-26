//
// Created on 2026/04/07.
//

#pragma once

#include <VulkanFunctions.h>
#include <aurora/rhi/Encoder.h>

namespace sky::aurora {

    class VulkanDevice;

    class VulkanBlitEncoder : public BlitEncoder {
    public:
        VulkanBlitEncoder(VulkanDevice &device, VkCommandBuffer cmd);
        ~VulkanBlitEncoder() override = default;

        void CopyBuffer(Buffer *src, Buffer *dst, uint64_t size, uint64_t srcOffset, uint64_t dstOffset) override;
        void CopyBufferToImage(Buffer *src, Image *dst, const std::vector<BufferImageCopy> &regions) override;
        void CopyImageToBuffer(Image *src, Buffer *dst, const std::vector<BufferImageCopy> &regions) override;

    private:
        VulkanDevice                &owner;
        const VulkanDeviceFunctions &fn;
        VkCommandBuffer              cmd = VK_NULL_HANDLE;
    };

} // namespace sky::aurora
