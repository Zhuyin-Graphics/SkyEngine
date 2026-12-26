//
// Created by Zach Lee on 2026/3/30.
//

#pragma once

#include <aurora/rhi/Core.h>
#include <cstdint>
#include <vector>

namespace sky::aurora {

    class Buffer;
    class Image;

    // Minimal raw-copy encoder used by FrameGraph readback and transfer paths.
    class BlitEncoder {
    public:
        BlitEncoder()          = default;
        virtual ~BlitEncoder() = default;

        virtual void CopyBuffer(Buffer *src, Buffer *dst, uint64_t size, uint64_t srcOffset, uint64_t dstOffset) = 0;
        virtual void CopyBufferToImage(Buffer *src, Image *dst, const std::vector<BufferImageCopy> &regions)     = 0;
        virtual void CopyImageToBuffer(Image *src, Buffer *dst, const std::vector<BufferImageCopy> &regions)     = 0;
    };

} // namespace sky::aurora