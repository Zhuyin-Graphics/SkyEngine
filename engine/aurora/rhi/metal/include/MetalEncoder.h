//
// Created on 2026/04/07.
//

#pragma once

#include <aurora/rhi/Encoder.h>

#include <vector>

namespace sky::aurora {

    class MetalDevice;
    class MetalCommandBuffer;

    // Wraps MTLBlitCommandEncoder as void* to keep Metal.h out of public headers.
    class MetalBlitEncoder : public BlitEncoder {
    public:
        MetalBlitEncoder(MetalDevice &device, MetalCommandBuffer *owner);
        ~MetalBlitEncoder() override;

        void CopyBuffer(Buffer *src, Buffer *dst, uint64_t size, uint64_t srcOffset, uint64_t dstOffset) override;
        void CopyBufferToImage(Buffer *src, Image *dst, const std::vector<BufferImageCopy> &regions) override;
        void CopyImageToBuffer(Image *src, Buffer *dst, const std::vector<BufferImageCopy> &regions) override;

    private:
        MetalDevice        &device;
        MetalCommandBuffer *owner       = nullptr;
        void               *blitEncoder = nullptr; // id<MTLBlitCommandEncoder>
    };

} // namespace sky::aurora
