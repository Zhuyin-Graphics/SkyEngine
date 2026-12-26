//
// Created on 2026/04/07.
//

#pragma once

#include <aurora/rhi/Encoder.h>
#include <d3d12.h>

namespace sky::aurora {

    class D3D12Device;

    class D3D12BlitEncoder : public BlitEncoder {
    public:
        D3D12BlitEncoder(D3D12Device &device, ID3D12GraphicsCommandList *cmdList);
        ~D3D12BlitEncoder() override = default;

        void CopyBuffer(Buffer *src, Buffer *dst, uint64_t size, uint64_t srcOffset, uint64_t dstOffset) override;
        void CopyBufferToImage(Buffer *src, Image *dst, const std::vector<BufferImageCopy> &regions) override;
        void CopyImageToBuffer(Image *src, Buffer *dst, const std::vector<BufferImageCopy> &regions) override;

    private:
        D3D12Device               &device;
        ID3D12GraphicsCommandList *cmdList = nullptr;
    };

} // namespace sky::aurora
