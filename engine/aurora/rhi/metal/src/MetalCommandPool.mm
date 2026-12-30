//
// Created on 2026/04/07.
//

#include <MetalCommandPool.h>

#import <Metal/Metal.h>
#include <MetalDevice.h>
#include <aurora/rhi/Core.h>

namespace sky::aurora {

    // ---- MetalCommandBuffer ----

    MetalCommandBuffer::MetalCommandBuffer(MetalDevice &dev, void *q) : device(dev), queue(q)
    {
    }

    MetalCommandBuffer::~MetalCommandBuffer()
    {
        for (void *fencePtr : aliasFences) {
            if (fencePtr != nullptr) {
                id<MTLFence> f = (__bridge_transfer id<MTLFence>)fencePtr;
                f              = nil;
            }
        }
        aliasFences.clear();
        if (cmdBuffer != nullptr) {
            id<MTLCommandBuffer> cb = (__bridge_transfer id<MTLCommandBuffer>)cmdBuffer;
            cb                      = nil;
            cmdBuffer               = nullptr;
        }
    }

    const Device *MetalCommandBuffer::GetDevice() const noexcept
    {
        return &device;
    }

    void MetalCommandBuffer::ResetNativeHandle() noexcept
    {
        activeEncoder      = nullptr;
        activeKind         = ActiveEncoderKind::None;
        pendingWaitFences.clear();
        pendingSignalFence = UINT32_MAX;
        recordingError     = {};
        if (cmdBuffer != nullptr) {
            (void)(__bridge_transfer id<MTLCommandBuffer>)cmdBuffer;
            cmdBuffer = nullptr;
        }
    }

    void MetalCommandBuffer::Begin()
    {
        ResetNativeHandle();
        aliasFenceSignaled.clear();
        id<MTLCommandQueue>  mtlQueue = (__bridge id<MTLCommandQueue>)queue;
        id<MTLCommandBuffer> cb       = [mtlQueue commandBuffer];
        cmdBuffer                     = (__bridge_retained void *)cb;
        if (!cb)
            RecordError({GpuErrorCode::OUT_OF_MEMORY});
    }

    void MetalCommandBuffer::End()
    {
        // Metal command buffer commit happens at submit time, not here.
    }

    void MetalCommandBuffer::RecordError(GpuError error) noexcept
    {
        if (recordingError.code == GpuErrorCode::NONE || error.code == GpuErrorCode::DEVICE_LOST)
            recordingError = error;
    }

    void MetalCommandBuffer::PrepareAliasFences(uint32_t count)
    {
        if (count == 0) {
            aliasFenceSignaled.clear();
            return;
        }
        id<MTLDevice> mtlDevice = (__bridge id<MTLDevice>)device.GetNativeDevice();
        while (aliasFences.size() < count) {
            id<MTLFence> fence = mtlDevice ? [mtlDevice newFence] : nil;
            if (!fence) {
                RecordError({GpuErrorCode::OUT_OF_MEMORY});
                return;
            }
            aliasFences.push_back((__bridge_retained void *)fence);
        }
        aliasFenceSignaled.assign(count, 0u);
    }

    void MetalCommandBuffer::SetStepAliasFences(std::span<const uint32_t> waitFences, uint32_t signalFence) noexcept
    {
        pendingWaitFences.assign(waitFences.begin(), waitFences.end());
        pendingSignalFence = signalFence;
    }

    void MetalCommandBuffer::ClearStepAliasFences() noexcept
    {
        pendingWaitFences.clear();
        pendingSignalFence = UINT32_MAX;
    }

    void MetalCommandBuffer::NotifyEncoderBegin(ActiveEncoderKind kind, void *encoder)
    {
        if (!encoder) {
            RecordError({GpuErrorCode::OUT_OF_MEMORY});
            return;
        }
        activeEncoder = encoder;
        activeKind    = kind;

        if (!pendingWaitFences.empty()) {
            for (const uint32_t fenceIdx : pendingWaitFences) {
                if (fenceIdx >= aliasFences.size() || fenceIdx >= aliasFenceSignaled.size() || !aliasFenceSignaled[fenceIdx])
                    continue;
                id<MTLFence> fence = (__bridge id<MTLFence>)aliasFences[fenceIdx];
                switch (kind) {
                case ActiveEncoderKind::Render:
                    [(__bridge id<MTLRenderCommandEncoder>)encoder waitForFence:fence
                                                                    beforeStages:MTLRenderStageVertex | MTLRenderStageFragment];
                    break;
                case ActiveEncoderKind::Compute: [(__bridge id<MTLComputeCommandEncoder>)encoder waitForFence:fence]; break;
                case ActiveEncoderKind::Blit: [(__bridge id<MTLBlitCommandEncoder>)encoder waitForFence:fence]; break;
                case ActiveEncoderKind::None: break;
                }
            }
            pendingWaitFences.clear();
        }
    }

    void MetalCommandBuffer::NotifyEncoderWillEnd()
    {
        if (!activeEncoder || pendingSignalFence >= aliasFences.size() || pendingSignalFence >= aliasFenceSignaled.size())
            return;
        id<MTLFence> fence = (__bridge id<MTLFence>)aliasFences[pendingSignalFence];
        switch (activeKind) {
        case ActiveEncoderKind::Render:
            [(__bridge id<MTLRenderCommandEncoder>)activeEncoder updateFence:fence
                                                                 afterStages:MTLRenderStageVertex | MTLRenderStageFragment];
            break;
        case ActiveEncoderKind::Compute: [(__bridge id<MTLComputeCommandEncoder>)activeEncoder updateFence:fence]; break;
        case ActiveEncoderKind::Blit: [(__bridge id<MTLBlitCommandEncoder>)activeEncoder updateFence:fence]; break;
        case ActiveEncoderKind::None: break;
        }
        aliasFenceSignaled[pendingSignalFence] = 1u;
    }

    void MetalCommandBuffer::NotifyEncoderEnd()
    {
        activeEncoder = nullptr;
        activeKind    = ActiveEncoderKind::None;
    }

    // ---- MetalCommandPool ----

    MetalCommandPool::MetalCommandPool(MetalDevice &dev, void *q) : device(dev), queue(q)
    {
    }

    MetalCommandPool::~MetalCommandPool()
    {
        for (auto *buffer : allocatedBuffers) {
            delete buffer;
        }
        allocatedBuffers.clear();
    }

    bool MetalCommandPool::Init()
    {
        return true;
    }

    GpuOperationResult MetalCommandPool::TryReset() noexcept
    {
        // MTLCommandBuffer cannot be reset, but MetalCommandBuffer::Begin() re-creates the native handle.
        freeList = allocatedBuffers;
        return {};
    }

    CommandBuffer *MetalCommandPool::Allocate()
    {
        if (!freeList.empty()) {
            auto *cmdBuffer = freeList.back();
            freeList.pop_back();
            return cmdBuffer;
        }
        auto *cmdBuffer = new MetalCommandBuffer(device, queue);
        allocatedBuffers.push_back(cmdBuffer);
        return cmdBuffer;
    }

} // namespace sky::aurora
