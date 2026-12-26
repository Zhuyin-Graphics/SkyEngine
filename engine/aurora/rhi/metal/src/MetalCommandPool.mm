//
// Created on 2026/04/07.
//

#include <MetalCommandPool.h>

#import <Metal/Metal.h>
#include <MetalDevice.h>
#include <MetalEncoder.h>
#include <aurora/rhi/Buffer.h>
#include <aurora/rhi/Core.h>
#include <aurora/rhi/Image.h>
#include <core/logger/Logger.h>

namespace sky::aurora {

    namespace {
        MTLBarrierScope ScopeForBarrierInfo(const BarrierInfo &info)
        {
            MTLBarrierScope s = (MTLBarrierScope)0;
            if (!info.bufferBarriers.empty() || !info.memoryBarriers.empty()) {
                s |= MTLBarrierScopeBuffers;
            }
            if (!info.imageBarriers.empty() || !info.memoryBarriers.empty()) {
                s |= MTLBarrierScopeTextures;
            }
            return s;
        }

        MTLRenderStages StagesForRender(const PipelineStageFlags &flags)
        {
            MTLRenderStages r = (MTLRenderStages)0;
            if (flags & PipelineStageBit::VERTEX_SHADER) {
                r |= MTLRenderStageVertex;
            }
            if (flags & PipelineStageBit::FRAGMENT_SHADER) {
                r |= MTLRenderStageFragment;
            }
            // top/bottom/color-output etc. roll into both stages
            if (flags &
                (PipelineStageBit::TOP | PipelineStageBit::COLOR_OUTPUT | PipelineStageBit::EARLY_FRAGMENT | PipelineStageBit::LATE_FRAGMENT)) {
                r |= MTLRenderStageFragment;
            }
            if (r == (MTLRenderStages)0) {
                r = MTLRenderStageVertex | MTLRenderStageFragment;
            }
            return r;
        }
    } // namespace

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

    void MetalCommandBuffer::Begin()
    {
        activeEncoder = nullptr;
        activeKind    = ActiveEncoderKind::None;
        pendingBarriers.clear();
        aliasFenceSignaled.clear();
        pendingWaitFences.clear();
        pendingSignalFence = UINT32_MAX;
        recordingError     = {};
        if (cmdBuffer != nullptr) {
            id<MTLCommandBuffer> old = (__bridge_transfer id<MTLCommandBuffer>)cmdBuffer;
            old                      = nil;
            cmdBuffer                = nullptr;
        }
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

    void MetalCommandBuffer::PipelineBarrier(const BarrierInfo &info)
    {
        if (recordingError.code != GpuErrorCode::NONE)
            return;
        // Filter null or foreign-device barriers before deferring or computing barrier scope.
        BarrierInfo owned{};
        owned.srcStage       = info.srcStage;
        owned.dstStage       = info.dstStage;
        owned.memoryBarriers = info.memoryBarriers;
        owned.bufferBarriers.reserve(info.bufferBarriers.size());
        for (const auto &bb : info.bufferBarriers) {
            if (bb.buffer != nullptr && bb.buffer->GetDevice() == &device) {
                owned.bufferBarriers.push_back(bb);
            }
        }
        owned.imageBarriers.reserve(info.imageBarriers.size());
        for (const auto &ib : info.imageBarriers) {
            if (ib.image != nullptr && ib.image->GetDevice() == &device) {
                owned.imageBarriers.push_back(ib);
            }
        }
        if (owned.imageBarriers.empty() && owned.bufferBarriers.empty() && owned.memoryBarriers.empty()) {
            return;
        }

        if (activeEncoder == nullptr) {
            // No encoder yet; defer until next encoder begins.
            pendingBarriers.push_back(std::move(owned));
            return;
        }

        // Route to active encoder; layout transitions are no-ops on Metal.
        const MTLBarrierScope scope = ScopeForBarrierInfo(owned);

        switch (activeKind) {
        case ActiveEncoderKind::Render: {
            if (@available(macOS 10.14, iOS 16.0, *)) {
                id<MTLRenderCommandEncoder> e      = (__bridge id<MTLRenderCommandEncoder>)activeEncoder;
                const MTLRenderStages       after  = StagesForRender(owned.srcStage);
                const MTLRenderStages       before = StagesForRender(owned.dstStage);
                [e memoryBarrierWithScope:scope afterStages:after beforeStages:before];
            } else {
                // Splitting requires attachment preservation and encoder state replay, which this recorder cannot provide.
                recordingError = {GpuErrorCode::UNSUPPORTED};
                LOG_E("AuroraMetal", "render encoder memory barriers require iOS 16 or macOS 10.14; submission will be rejected");
            }
            break;
        }
        case ActiveEncoderKind::Compute: {
            if (@available(macOS 10.14, iOS 12.0, *)) {
                id<MTLComputeCommandEncoder> e = (__bridge id<MTLComputeCommandEncoder>)activeEncoder;
                [e memoryBarrierWithScope:scope];
            } else {
                recordingError = {GpuErrorCode::UNSUPPORTED};
                LOG_E("AuroraMetal", "compute encoder memory barriers require iOS 12 or macOS 10.14; submission will be rejected");
            }
            break;
        }
        case ActiveEncoderKind::Blit:
            // Blit encoders rely on implicit between-encoder sync; no API.
            break;
        case ActiveEncoderKind::None: break;
        }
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

        // Flush pending barriers onto the new encoder.
        if (!pendingBarriers.empty() && encoder != nullptr) {
            std::vector<BarrierInfo> drained;
            drained.swap(pendingBarriers);
            for (const auto &b : drained) {
                PipelineBarrier(b);
            }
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

    std::unique_ptr<BlitEncoder> MetalCommandBuffer::CreateBlitEncoder()
    {
        return std::make_unique<MetalBlitEncoder>(device, this);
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

    void MetalCommandPool::Reset()
    {
        // MTLCommandBuffer cannot be reset, but MetalCommandBuffer::Begin()
        // re-creates the native handle, so wrapper objects are reusable.
        // Matches CommandPool::Reset semantics: every buffer allocated from
        // the pool returns to the reusable state.
        freeList = allocatedBuffers;
    }

    GpuOperationResult MetalCommandPool::TryReset() noexcept
    {
        Reset();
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
