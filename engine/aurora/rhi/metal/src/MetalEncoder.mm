//
// Created on 2026/04/07.
//

#include <MetalEncoder.h>

#include <MetalBuffer.h>
#include <MetalCommandPool.h>
#include <MetalDevice.h>
#include <MetalImage.h>
#include <aurora/rhi/Core.h>

#import <Metal/Metal.h>

namespace sky::aurora {

    MetalBlitEncoder::MetalBlitEncoder(MetalDevice &dev, MetalCommandBuffer *o) : device(dev), owner(o)
    {
        if (owner == nullptr || owner->GetNativeHandle() == nullptr) {
            return;
        }
        id<MTLCommandBuffer>      cb        = (__bridge id<MTLCommandBuffer>)owner->GetNativeHandle();
        id<MTLBlitCommandEncoder> nativeEnc = [cb blitCommandEncoder];
        if (nativeEnc == nil) {
            owner->RecordError({GpuErrorCode::OUT_OF_MEMORY});
            return;
        }
        blitEncoder = (__bridge_retained void *)nativeEnc;
        owner->NotifyEncoderBegin(MetalCommandBuffer::ActiveEncoderKind::Blit, (__bridge void *)nativeEnc);
    }

    MetalBlitEncoder::~MetalBlitEncoder()
    {
        if (blitEncoder != nullptr) {
            owner->NotifyEncoderWillEnd();
            id<MTLBlitCommandEncoder> enc = (__bridge_transfer id<MTLBlitCommandEncoder>)blitEncoder;
            [enc endEncoding];
            blitEncoder = nullptr;
            owner->NotifyEncoderEnd();
        }
    }

    void MetalBlitEncoder::CopyBuffer(Buffer *src, Buffer *dst, uint64_t size, uint64_t srcOffset, uint64_t dstOffset)
    {
        if (blitEncoder == nullptr || src == nullptr || dst == nullptr || src->GetDevice() != &device || dst->GetDevice() != &device) {
            return;
        }
        id<MTLBlitCommandEncoder> enc    = (__bridge id<MTLBlitCommandEncoder>)blitEncoder;
        id<MTLBuffer>             srcBuf = (__bridge id<MTLBuffer>)static_cast<MetalBuffer *>(src)->GetNativeHandle();
        id<MTLBuffer>             dstBuf = (__bridge id<MTLBuffer>)static_cast<MetalBuffer *>(dst)->GetNativeHandle();
        if (srcBuf == nil || dstBuf == nil) {
            return;
        }
        [enc copyFromBuffer:srcBuf
               sourceOffset:static_cast<NSUInteger>(srcOffset)
                   toBuffer:dstBuf
          destinationOffset:static_cast<NSUInteger>(dstOffset)
                       size:static_cast<NSUInteger>(size)];
    }

    void MetalBlitEncoder::CopyBufferToImage(Buffer *src, Image *dst, const std::vector<BufferImageCopy> &regions)
    {
        if (blitEncoder == nullptr || src == nullptr || dst == nullptr || src->GetDevice() != &device || dst->GetDevice() != &device) {
            return;
        }
        id<MTLBlitCommandEncoder> enc      = (__bridge id<MTLBlitCommandEncoder>)blitEncoder;
        const auto               *metalDst = static_cast<const MetalImage *>(dst);
        id<MTLBuffer>             srcBuf   = (__bridge id<MTLBuffer>)static_cast<MetalBuffer *>(src)->GetNativeHandle();
        id<MTLTexture>            dstTex   = (__bridge id<MTLTexture>)metalDst->GetNativeHandle();
        if (srcBuf == nil || dstTex == nil) {
            return;
        }

        for (const auto &region : regions) {
            MTLSize   sourceSize = MTLSizeMake(region.imageExtent.width, region.imageExtent.height, region.imageExtent.depth);
            MTLOrigin dstOrigin  = MTLOriginMake(region.imageOffset.x, region.imageOffset.y, region.imageOffset.z);

            const uint32_t   rowLength     = region.bufferRowLength > 0 ? region.bufferRowLength : region.imageExtent.width;
            const uint32_t   imageHeight   = region.bufferImageHeight > 0 ? region.bufferImageHeight : region.imageExtent.height;
            const NSUInteger bytesPerRow   = static_cast<NSUInteger>(GetImageRowPitch(metalDst->GetPixelFormat(), rowLength));
            const NSUInteger bytesPerImage = static_cast<NSUInteger>(GetImageSlicePitch(metalDst->GetPixelFormat(), rowLength, imageHeight));

            [enc copyFromBuffer:srcBuf
                       sourceOffset:static_cast<NSUInteger>(region.bufferOffset)
                  sourceBytesPerRow:bytesPerRow
                sourceBytesPerImage:bytesPerImage
                         sourceSize:sourceSize
                          toTexture:dstTex
                   destinationSlice:region.subRange.baseLayer
                   destinationLevel:region.subRange.level
                  destinationOrigin:dstOrigin];
        }
    }

    void MetalBlitEncoder::CopyImageToBuffer(Image *src, Buffer *dst, const std::vector<BufferImageCopy> &regions)
    {
        if (blitEncoder == nullptr || src == nullptr || dst == nullptr || src->GetDevice() != &device || dst->GetDevice() != &device) {
            return;
        }
        id<MTLBlitCommandEncoder> enc      = (__bridge id<MTLBlitCommandEncoder>)blitEncoder;
        const auto               *metalSrc = static_cast<const MetalImage *>(src);
        id<MTLTexture>            srcTex   = (__bridge id<MTLTexture>)metalSrc->GetNativeHandle();
        id<MTLBuffer>             dstBuf   = (__bridge id<MTLBuffer>)static_cast<MetalBuffer *>(dst)->GetNativeHandle();
        if (srcTex == nil || dstBuf == nil) {
            return;
        }

        for (const auto &region : regions) {
            MTLSize   sourceSize = MTLSizeMake(region.imageExtent.width, region.imageExtent.height, region.imageExtent.depth);
            MTLOrigin srcOrigin  = MTLOriginMake(region.imageOffset.x, region.imageOffset.y, region.imageOffset.z);

            const uint32_t   rowLength     = region.bufferRowLength > 0 ? region.bufferRowLength : region.imageExtent.width;
            const uint32_t   imageHeight   = region.bufferImageHeight > 0 ? region.bufferImageHeight : region.imageExtent.height;
            const NSUInteger bytesPerRow   = static_cast<NSUInteger>(GetImageRowPitch(metalSrc->GetPixelFormat(), rowLength));
            const NSUInteger bytesPerImage = static_cast<NSUInteger>(GetImageSlicePitch(metalSrc->GetPixelFormat(), rowLength, imageHeight));

            [enc copyFromTexture:srcTex
                             sourceSlice:region.subRange.baseLayer
                             sourceLevel:region.subRange.level
                            sourceOrigin:srcOrigin
                              sourceSize:sourceSize
                                toBuffer:dstBuf
                       destinationOffset:static_cast<NSUInteger>(region.bufferOffset)
                  destinationBytesPerRow:bytesPerRow
                destinationBytesPerImage:bytesPerImage];
        }
    }

} // namespace sky::aurora
