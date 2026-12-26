//
// Created on 2026/04/07.
//

#include <D3D12Encoder.h>

#include <D3D12Buffer.h>
#include <D3D12Device.h>
#include <D3D12Image.h>

namespace sky::aurora {

    // ---- D3D12BlitEncoder ----

    D3D12BlitEncoder::D3D12BlitEncoder(D3D12Device &device, ID3D12GraphicsCommandList *cmdList) : device(device), cmdList(cmdList)
    {
    }

    void D3D12BlitEncoder::CopyBuffer(Buffer *src, Buffer *dst, uint64_t size, uint64_t srcOffset, uint64_t dstOffset)
    {
        if (src == nullptr || dst == nullptr || src->GetDevice() != &device || dst->GetDevice() != &device) {
            return;
        }
        cmdList->CopyBufferRegion(static_cast<D3D12Buffer *>(dst)->GetNativeHandle(), dstOffset, static_cast<D3D12Buffer *>(src)->GetNativeHandle(),
                                  srcOffset, size);
    }

    void D3D12BlitEncoder::CopyBufferToImage(Buffer *src, Image *dst, const std::vector<BufferImageCopy> &regions)
    {
        if (src == nullptr || dst == nullptr || src->GetDevice() != &device || dst->GetDevice() != &device) {
            return;
        }
        auto *srcBuf = static_cast<D3D12Buffer *>(src);
        auto *dstImg = static_cast<D3D12Image *>(dst);

        const auto    &fmtInfo = GetImageFormatInfo(dstImg->GetPixelFormat());
        const uint32_t bw      = fmtInfo.blockWidth > 0u ? fmtInfo.blockWidth : 1u;
        const uint32_t bh      = fmtInfo.blockHeight > 0u ? fmtInfo.blockHeight : 1u;

        for (const auto &region : regions) {
            const uint32_t alignedW = ((region.imageExtent.width + bw - 1u) / bw) * bw;
            const uint32_t alignedH = ((region.imageExtent.height + bh - 1u) / bh) * bh;

            D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
            dstLoc.pResource                   = dstImg->GetNativeHandle();
            dstLoc.Type                        = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dstLoc.SubresourceIndex            = region.subRange.level + region.subRange.baseLayer * dstImg->GetMipLevels();

            D3D12_TEXTURE_COPY_LOCATION srcLoc        = {};
            srcLoc.pResource                          = srcBuf->GetNativeHandle();
            srcLoc.Type                               = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcLoc.PlacedFootprint.Offset             = region.bufferOffset;
            srcLoc.PlacedFootprint.Footprint.Format   = dstImg->GetDxgiFormat();
            srcLoc.PlacedFootprint.Footprint.Width    = alignedW;
            srcLoc.PlacedFootprint.Footprint.Height   = alignedH;
            srcLoc.PlacedFootprint.Footprint.Depth    = region.imageExtent.depth;
            const uint32_t rowLength                  = region.bufferRowLength > 0 ? region.bufferRowLength : region.imageExtent.width;
            srcLoc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(GetImageRowPitch(dstImg->GetPixelFormat(), rowLength));

            D3D12_BOX srcBox = {};
            srcBox.left      = 0;
            srcBox.top       = 0;
            srcBox.front     = 0;
            srcBox.right     = alignedW;
            srcBox.bottom    = alignedH;
            srcBox.back      = region.imageExtent.depth;

            cmdList->CopyTextureRegion(&dstLoc, static_cast<UINT>(region.imageOffset.x), static_cast<UINT>(region.imageOffset.y),
                                       static_cast<UINT>(region.imageOffset.z), &srcLoc, &srcBox);
        }
    }

    void D3D12BlitEncoder::CopyImageToBuffer(Image *src, Buffer *dst, const std::vector<BufferImageCopy> &regions)
    {
        if (src == nullptr || dst == nullptr || src->GetDevice() != &device || dst->GetDevice() != &device) {
            return;
        }
        auto          *srcImg  = static_cast<D3D12Image *>(src);
        auto          *dstBuf  = static_cast<D3D12Buffer *>(dst);
        const auto    &fmtInfo = GetImageFormatInfo(srcImg->GetPixelFormat());
        const uint32_t bw      = fmtInfo.blockWidth > 0u ? fmtInfo.blockWidth : 1u;
        const uint32_t bh      = fmtInfo.blockHeight > 0u ? fmtInfo.blockHeight : 1u;

        for (const auto &region : regions) {
            const uint32_t alignedW = ((region.imageExtent.width + bw - 1u) / bw) * bw;
            const uint32_t alignedH = ((region.imageExtent.height + bh - 1u) / bh) * bh;

            D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
            srcLoc.pResource                   = srcImg->GetNativeHandle();
            srcLoc.Type                        = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            srcLoc.SubresourceIndex            = region.subRange.level + region.subRange.baseLayer * srcImg->GetMipLevels();

            D3D12_TEXTURE_COPY_LOCATION dstLoc        = {};
            dstLoc.pResource                          = dstBuf->GetNativeHandle();
            dstLoc.Type                               = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dstLoc.PlacedFootprint.Offset             = region.bufferOffset;
            dstLoc.PlacedFootprint.Footprint.Format   = srcImg->GetDxgiFormat();
            dstLoc.PlacedFootprint.Footprint.Width    = alignedW;
            dstLoc.PlacedFootprint.Footprint.Height   = alignedH;
            dstLoc.PlacedFootprint.Footprint.Depth    = region.imageExtent.depth;
            const uint32_t rowLength                  = region.bufferRowLength > 0 ? region.bufferRowLength : region.imageExtent.width;
            dstLoc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(GetImageRowPitch(srcImg->GetPixelFormat(), rowLength));

            D3D12_BOX srcBox = {};
            srcBox.left      = static_cast<UINT>(region.imageOffset.x);
            srcBox.top       = static_cast<UINT>(region.imageOffset.y);
            srcBox.front     = static_cast<UINT>(region.imageOffset.z);
            srcBox.right     = static_cast<UINT>(region.imageOffset.x) + alignedW;
            srcBox.bottom    = static_cast<UINT>(region.imageOffset.y) + alignedH;
            srcBox.back      = static_cast<UINT>(region.imageOffset.z) + region.imageExtent.depth;

            cmdList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, &srcBox);
        }
    }

} // namespace sky::aurora
