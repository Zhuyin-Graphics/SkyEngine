#include <rdg/MetalRenderBackend.h>

#include "MetalFrameCompiler.h"
#include <MetalBuffer.h>
#include <MetalCommandPool.h>
#include <MetalDevice.h>
#include <MetalImage.h>
#include <MetalQueue.h>
#include <MetalSwapChain.h>
#include <MetalSync.h>
#include <aurora/rhi/SubmitInfo.h>
#include <common/BackendValidationUtils.h>

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <cstring>
#include <functional>
#include <limits>
#include <mutex>
#include <vector>

namespace sky::aurora {

    namespace {
        FrameError MakeError(FrameErrorCode code, const char *message = nullptr)
        {
            return FrameError{code, message ? message : std::string{}};
        }

        struct MetalUploadPins {
            std::vector<BufferPtr> buffers;
            std::vector<ImagePtr>  images;
        };
    } // namespace

    struct MetalRenderBackend::WakeupRelay {
        mutable std::mutex  mutex;
        MetalRenderBackend *backend = nullptr;

        void Detach() noexcept
        {
            std::lock_guard lock(mutex);
            backend = nullptr;
        }

        void NotifyWakeup() const noexcept
        {
            std::function<void()> cb;
            {
                std::lock_guard lock(mutex);
                if (backend != nullptr) {
                    cb = backend->GetWakeupCallback();
                }
            }
            if (cb) {
                cb();
            }
        }

        void NotifyUploadCompleted(uint64_t serial) const noexcept
        {
            std::function<void()> cb;
            {
                std::lock_guard lock(mutex);
                if (backend != nullptr) {
                    backend->AdvanceCompletedUploadSerial(serial);
                    cb = backend->GetWakeupCallback();
                }
            }
            if (cb) {
                cb();
            }
        }
    };

    MetalRenderBackend::MetalRenderBackend(MetalDevice &device)
        : RhiRenderBackendBase(device), metalDevice(device), wakeupRelay(std::make_shared<WakeupRelay>())
    {
        wakeupRelay->backend = this;
    }

    MetalRenderBackend::~MetalRenderBackend()
    {
        static_cast<Device &>(metalDevice).WaitIdle();
        if (wakeupRelay) {
            wakeupRelay->Detach();
        }
        ShutdownBase();
        uploadSemaphore.Reset(nullptr);
    }

    bool MetalRenderBackend::InitBackend(const RenderBackendInit &init)
    {
        (void)init;
        MutableAdapterInfo().name = GetDevice().GetDeviceInfo();

        Semaphore::Descriptor semDesc{};
        semDesc.type         = SemaphoreType::TIMELINE;
        semDesc.initialValue = 0u;
        uploadSemaphore      = SemaphorePtr(metalDevice.CreateSema(semDesc));
        return uploadSemaphore != nullptr;
    }

    BackendCompileResult MetalRenderBackend::CompileGraph(BackendFrameSlot                      slot,
                                                          std::shared_ptr<const FrozenFrameGraph> graph,
                                                          const ResolvedFrameGraphHandles      &resolved)
    {
        @autoreleasepool {
            MetalFrameCompiler compiler(metalDevice);
            auto               result = compiler.Compile(std::move(graph), static_cast<uint64_t>(slot.epoch), resolved);
            if (auto *error = std::get_if<FrameError>(&result)) {
                return *error;
            }
            if (std::holds_alternative<FrameNoWork>(result)) {
                return FrameNoWork{};
            }
            auto  plan = std::move(std::get<std::unique_ptr<MetalCompiledFrame>>(result));
            auto *raw  = plan.get();
            return BackendCompilePlan{std::move(plan), raw->graph.get(), &raw->resources, raw->finalImageContents, &raw->reservation};
        }
    }

    FrameDispatchResult MetalRenderBackend::DispatchBackendEncode(std::unique_ptr<BackendCompiledFrame> &compiled, ThreadPool *framePool) noexcept
    {
        (void)framePool;
        @autoreleasepool {
            if (!MatchesIssuedPlan(compiled)) {
                return MakeError(FrameErrorCode::WRONG_CONTEXT, "Compiled frame does not match active slot plan");
            }
            auto *plan = static_cast<MetalCompiledFrame *>(compiled.get());

            auto started = BeginEncoding(plan->reservation);
            if (auto *error = std::get_if<FrameError>(&started)) {
                return *error;
            }
            const auto                          ticket = std::get<EncodingTicket>(started);
            std::unique_ptr<MetalCompiledFrame> encoding(static_cast<MetalCompiledFrame *>(compiled.release()));
            ClearIssuedPlan(encoding->reservation.identity.slot.slot);

            auto allocation = AllocatePlanCommand(encoding->reservation, 0u);
            if (auto *error = std::get_if<FrameError>(&allocation)) {
                PublishEncoding(ticket, *error);
                return ticket;
            }
            auto *command = static_cast<MetalCommandBuffer *>(std::get<CommandBuffer *>(allocation));
            command->Begin();
            auto encodeError = encoding->encoder->Encode(metalDevice, *command);
            command->End();
            if (const auto error = command->GetRecordingError();
                error.code != GpuErrorCode::NONE && (!encodeError || error.code == GpuErrorCode::DEVICE_LOST)) {
                encodeError = FrameError{FrameErrorCode::ENCODE_FAILED, "Metal native recording failed", error};
            }
            if (encodeError) {
                PublishEncoding(ticket, std::move(*encodeError));
                return ticket;
            }

            FrameRecordingInputs inputs;
            {
                const auto poolStats = metalDevice.GetTransientPool().GetStats();
                const auto gfxPso    = metalDevice.GetFramePipelineCache().GetStats();
                const auto cmpPso    = metalDevice.GetFrameComputePipelineCache().GetStats();
                PopulateCommonFrameGraphTelemetry(*encoding->graph, encoding->livePasses, encoding->resources, poolStats, inputs.telemetry);
                inputs.telemetry.barriers             = encoding->encoder->aliasFenceCount;
                inputs.telemetry.encodeWorkers        = 1u;
                inputs.telemetry.encodeTasks          = static_cast<uint32_t>(encoding->encoder->steps.size());
                inputs.telemetry.encodeBatches        = 1u;
                inputs.telemetry.psoHits              = gfxPso.hits + cmpPso.hits;
                inputs.telemetry.psoMisses            = gfxPso.misses + cmpPso.misses;
                inputs.telemetry.mergedRenderPasses   = encoding->mergedRenderPasses;
                inputs.telemetry.mergedSubpasses      = encoding->mergedSubpasses;
                inputs.telemetry.memorylessImages     = encoding->memorylessImages;
                inputs.telemetry.memorylessSavedBytes = encoding->memorylessSavedBytes;
                inputs.telemetry.elidedStoreOps       = encoding->elidedStoreOps;
            }
            inputs.receipt = {encoding->graph, encoding->livePasses};
            inputs.payload = std::make_shared<FrameGpuPayload<MetalFrameEncoder>>(
                FrameGpuPayload<MetalFrameEncoder>{std::move(encoding->resources), std::move(encoding->encoder)});
            PublishEncoding(ticket, FinishPlanRecording(encoding->reservation, std::move(inputs)));
            return ticket;
        }
    }

    FrameOperationResult MetalRenderBackend::SubmitNativeUploadBatch(const ResolvedUploadBatch &batch, uint64_t uploadSerial) noexcept
    {
        if (batch.buffers.empty() && batch.images.empty()) {
            OnUploadSerialCompleted(uploadSerial);
            return FrameOperationComplete{};
        }
        @autoreleasepool {
            id<MTLDevice> nativeDevice = (__bridge id<MTLDevice>)metalDevice.GetNativeDevice();
            const bool    anyPreserve =
                std::any_of(batch.images.begin(), batch.images.end(), [](const auto &img) { return img.preserveContents; });
            Queue *targetQueue = metalDevice.GetQueue((anyPreserve || batch.queue == QueueClass::GRAPHICS) ? QueueType::GRAPHICS : QueueType::TRANSFER);
            if (targetQueue == nullptr) {
                targetQueue = metalDevice.GetQueue(QueueType::GRAPHICS);
            }
            if (nativeDevice == nil || targetQueue == nullptr) {
                return MakeError(FrameErrorCode::INVALID_STATE, "Metal upload device or command queue unavailable");
            }
            id<MTLCommandQueue> mtlQueue = (__bridge id<MTLCommandQueue>)static_cast<MetalQueue *>(targetQueue)->GetNativeHandle();
            if (mtlQueue == nil) {
                return MakeError(FrameErrorCode::INVALID_STATE, "Metal upload native command queue unavailable");
            }

            std::vector<uint64_t> bufStagingOffsets;
            std::vector<uint64_t> imgStagingOffsets;
            bufStagingOffsets.reserve(batch.buffers.size());
            imgStagingOffsets.reserve(batch.images.size());

            uint64_t totalBytes = 0u;
            for (const auto &buf : batch.buffers) {
                if (!buf.buffer || buf.buffer->GetDevice() != &metalDevice) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal buffer upload target belongs to another device");
                }
                const uint64_t aligned = AlignUpU64(totalBytes, 256u);
                if (aligned == std::numeric_limits<uint64_t>::max() || buf.data.size() > std::numeric_limits<uint64_t>::max() - aligned) {
                    return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal upload staging size overflow");
                }
                bufStagingOffsets.push_back(aligned);
                totalBytes = aligned + buf.data.size();
            }
            for (const auto &img : batch.images) {
                if (!img.image || img.image->GetDevice() != &metalDevice) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal image upload target belongs to another device");
                }
                if (img.imageOffset.x < 0 || img.imageOffset.y < 0 || img.imageOffset.z < 0 ||
                    !img.imageExtent.width || !img.imageExtent.height || !img.imageExtent.depth) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid Metal image upload offset or extent");
                }
                const auto &fmtInfo = GetImageFormatInfo(img.desc.format);
                if (!fmtInfo.blockSize) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal image upload format has zero block size");
                }
                const uint32_t blockW    = std::max(1u, fmtInfo.blockWidth);
                const uint32_t blockH    = std::max(1u, fmtInfo.blockHeight);
                const uint64_t tightRow  = static_cast<uint64_t>((img.imageExtent.width + blockW - 1u) / blockW) * fmtInfo.blockSize;
                const uint64_t rows      = (img.imageExtent.height + blockH - 1u) / blockH;
                const uint64_t depth     = img.imageExtent.depth;
                const uint64_t totalRows = rows * depth;
                if (tightRow > 0u && totalRows > std::numeric_limits<uint64_t>::max() / tightRow) {
                    return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal upload staging size overflow");
                }
                const uint64_t packedSz = tightRow * totalRows;
                const uint64_t srcPitch = img.rowPitch != 0u ? uint64_t(img.rowPitch) : tightRow;
                if (img.rowPitch != 0u && img.rowPitch < tightRow) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal image upload rowPitch is smaller than tight row bytes");
                }
                if (totalRows > 1u && srcPitch > (std::numeric_limits<uint64_t>::max() - tightRow) / (totalRows - 1u)) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal image upload strided size overflows");
                }
                const uint64_t neededBytes = totalRows > 0u ? ((totalRows - 1u) * srcPitch + tightRow) : 0u;
                if (img.data.size() < packedSz || img.data.size() < neededBytes) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal image upload payload is smaller than required image extent");
                }
                const uint64_t aligned = AlignUpU64(totalBytes, 256u);
                if (aligned == std::numeric_limits<uint64_t>::max() || packedSz > std::numeric_limits<uint64_t>::max() - aligned) {
                    return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal upload staging size overflow");
                }
                imgStagingOffsets.push_back(aligned);
                totalBytes = aligned + packedSz;
            }

            if (totalBytes == 0u) {
                if (!batch.images.empty()) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal image upload requires nonzero staging size");
                }
                OnUploadSerialCompleted(uploadSerial);
                return FrameOperationComplete{};
            }
            id<MTLBuffer> staging = [nativeDevice newBufferWithLength:static_cast<NSUInteger>(totalBytes) options:MTLResourceStorageModeShared];
            if (staging == nil) {
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal upload staging buffer allocation failed");
            }
            auto *mapped = static_cast<uint8_t *>([staging contents]);
            if (mapped == nullptr) {
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal upload staging buffer is not CPU accessible");
            }

            auto pins = std::make_shared<MetalUploadPins>();
            pins->buffers.reserve(batch.buffers.size());
            pins->images.reserve(batch.images.size());
            for (size_t i = 0; i < batch.buffers.size(); ++i) {
                if (!batch.buffers[i].data.empty()) {
                    std::memcpy(mapped + bufStagingOffsets[i], batch.buffers[i].data.data(), batch.buffers[i].data.size());
                }
                pins->buffers.push_back(batch.buffers[i].buffer);
            }
            for (size_t i = 0; i < batch.images.size(); ++i) {
                const auto &img = batch.images[i];
                if (!img.data.empty()) {
                    const auto    &fmtInfo  = GetImageFormatInfo(img.desc.format);
                    const uint32_t blockW   = std::max(1u, fmtInfo.blockWidth);
                    const uint32_t blockH   = std::max(1u, fmtInfo.blockHeight);
                    const uint64_t tightRow = static_cast<uint64_t>((img.imageExtent.width + blockW - 1u) / blockW) * fmtInfo.blockSize;
                    const uint64_t rows     = (img.imageExtent.height + blockH - 1u) / blockH;
                    const uint32_t depth    = std::max(1u, img.imageExtent.depth);
                    const uint64_t srcPitch = img.rowPitch != 0u ? img.rowPitch : tightRow;
                    for (uint32_t z = 0; z < depth; ++z) {
                        for (uint64_t r = 0; r < rows; ++r) {
                            const uint64_t srcOff = (z * rows + r) * srcPitch;
                            const uint64_t dstOff = imgStagingOffsets[i] + (z * rows + r) * tightRow;
                            if (srcOff < img.data.size()) {
                                const uint64_t copyLen = std::min<uint64_t>(tightRow, img.data.size() - srcOff);
                                std::memcpy(mapped + dstOff, img.data.data() + srcOff, static_cast<size_t>(copyLen));
                            }
                        }
                    }
                }
                pins->images.push_back(img.image);
            }

            std::lock_guard uploadLock(uploadMutex);
            const uint64_t  prevEvent = lastSubmittedUpload.load(std::memory_order_acquire);
            const uint64_t  nextEvent = prevEvent + 1u;

            id<MTLCommandBuffer> cmd = [mtlQueue commandBuffer];
            if (cmd == nil) {
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal upload command buffer creation failed");
            }
            if (prevEvent > 0u && uploadSemaphore) {
                auto *mtlSema = static_cast<MetalSemaphore *>(uploadSemaphore.Get());
                if (mtlSema->GetSharedEvent() != nullptr) {
                    [cmd encodeWaitForEvent:(__bridge id<MTLSharedEvent>)mtlSema->GetSharedEvent() value:prevEvent];
                }
            }
            id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
            if (blit == nil) {
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal upload blit encoder creation failed");
            }
            for (size_t i = 0; i < batch.buffers.size(); ++i) {
                const auto &buf = batch.buffers[i];
                if (buf.data.empty()) {
                    continue;
                }
                id<MTLBuffer> dstBuf = (__bridge id<MTLBuffer>)static_cast<MetalBuffer *>(buf.buffer.Get())->GetNativeHandle();
                if (dstBuf == nil) {
                    [blit endEncoding];
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal buffer upload target has no native buffer");
                }
                [blit copyFromBuffer:staging
                        sourceOffset:static_cast<NSUInteger>(bufStagingOffsets[i])
                            toBuffer:dstBuf
                   destinationOffset:static_cast<NSUInteger>(buf.dstOffset)
                                size:static_cast<NSUInteger>(buf.data.size())];
            }
            for (size_t i = 0; i < batch.images.size(); ++i) {
                const auto &img = batch.images[i];
                if (img.data.empty()) {
                    continue;
                }
                id<MTLTexture> dstTex = (__bridge id<MTLTexture>)static_cast<MetalImage *>(img.image.Get())->GetNativeHandle();
                if (dstTex == nil) {
                    [blit endEncoding];
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal image upload target has no native texture");
                }
                const auto    &fmtInfo       = GetImageFormatInfo(img.desc.format);
                const uint32_t blockW        = std::max(1u, fmtInfo.blockWidth);
                const uint32_t blockH        = std::max(1u, fmtInfo.blockHeight);
                const uint32_t blocksX       = (img.imageExtent.width + blockW - 1u) / blockW;
                const uint32_t blocksY       = (img.imageExtent.height + blockH - 1u) / blockH;
                const uint32_t bytesPerRow   = blocksX * fmtInfo.blockSize;
                const uint64_t bytesPerImage = static_cast<uint64_t>(bytesPerRow) * blocksY;
                const uint32_t depth         = std::max(1u, img.imageExtent.depth);
                [blit copyFromBuffer:staging
                        sourceOffset:static_cast<NSUInteger>(imgStagingOffsets[i])
                   sourceBytesPerRow:static_cast<NSUInteger>(bytesPerRow)
                 sourceBytesPerImage:static_cast<NSUInteger>(bytesPerImage)
                          sourceSize:MTLSizeMake(static_cast<NSUInteger>(img.imageExtent.width),
                                                 static_cast<NSUInteger>(img.imageExtent.height),
                                                 static_cast<NSUInteger>(depth))
                           toTexture:dstTex
                    destinationSlice:static_cast<NSUInteger>(img.arrayLayer)
                    destinationLevel:static_cast<NSUInteger>(img.mipLevel)
                   destinationOrigin:MTLOriginMake(static_cast<NSUInteger>(img.imageOffset.x),
                                                   static_cast<NSUInteger>(img.imageOffset.y),
                                                   static_cast<NSUInteger>(img.imageOffset.z))];
            }
            [blit endEncoding];

            if (uploadSemaphore) {
                auto *mtlSema = static_cast<MetalSemaphore *>(uploadSemaphore.Get());
                if (mtlSema->GetSharedEvent() != nullptr) {
                    [cmd encodeSignalEvent:(__bridge id<MTLSharedEvent>)mtlSema->GetSharedEvent() value:nextEvent];
                }
            }

            std::shared_ptr<WakeupRelay> relayCopy = wakeupRelay;
            [cmd addCompletedHandler:^(id<MTLCommandBuffer> completedCmd) {
                (void)staging;
                (void)pins;
                if (!relayCopy) {
                    return;
                }
                if (completedCmd.status != MTLCommandBufferStatusError) {
                    relayCopy->NotifyUploadCompleted(uploadSerial);
                } else {
                    relayCopy->NotifyWakeup();
                }
            }];

            [cmd commit];
            if (cmd.status == MTLCommandBufferStatusError) {
                return FrameError{FrameErrorCode::SUBMIT_REJECTED, "Metal upload command buffer failed",
                                  GpuError{GpuErrorCode::NATIVE_ERROR, cmd.error ? cmd.error.code : 0}};
            }

            lastSubmittedUpload.store(nextEvent, std::memory_order_release);
            uint64_t prevSerial = maxSubmittedUploadSerial.load(std::memory_order_acquire);
            while (prevSerial < uploadSerial &&
                   !maxSubmittedUploadSerial.compare_exchange_weak(prevSerial, uploadSerial, std::memory_order_acq_rel,
                                                                   std::memory_order_acquire)) {
            }
            return FrameOperationComplete{};
        }
    }

    void MetalRenderBackend::OnBeforeQueueSubmit(SubmitInfo                         &submission,
                                                 std::span<const SurfacePresentItem> presents,
                                                 std::span<SwapChain *const>         presentSwapChains,
                                                 std::span<const uint64_t>           presentSerials,
                                                 std::vector<CounterPtr<RefObject>> &extraPins,
                                                 std::vector<uint8_t>               &handledPresents) noexcept
    {
        (void)presents;
        (void)extraPins;
        @autoreleasepool {
            const uint64_t pendingUpload = lastSubmittedUpload.load(std::memory_order_acquire);
            if (pendingUpload > 0u && uploadSemaphore) {
                submission.waitSemaphores.push_back(SemaphoreSubmitInfo{uploadSemaphore.Get(), pendingUpload, PipelineStageBit::TOP});
            }
            if (submission.commandBuffers.empty()) {
                return;
            }
            auto *lastCmd   = static_cast<MetalCommandBuffer *>(submission.commandBuffers.back());
            void *nativeCmd = lastCmd != nullptr ? lastCmd->GetNativeHandle() : nullptr;
            if (nativeCmd == nullptr) {
                return;
            }
            for (size_t i = 0; i < presentSwapChains.size(); ++i) {
                if (presentSwapChains[i] != nullptr && presentSwapChains[i]->GetDevice() == &metalDevice) {
                    if (static_cast<MetalSwapChain *>(presentSwapChains[i])->AttachPresentToCommandBuffer(presentSerials[i], nativeCmd)) {
                        handledPresents[i] = 1u;
                    }
                }
            }
            id<MTLCommandBuffer>         cmd       = (__bridge id<MTLCommandBuffer>)nativeCmd;
            std::shared_ptr<WakeupRelay> relayCopy = wakeupRelay;
            [cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
                if (relayCopy) {
                    relayCopy->NotifyWakeup();
                }
            }];
        }
    }

    void MetalRenderBackend::OnWaitIdle() noexcept
    {
        if (Queue *transfer = metalDevice.GetQueue(QueueType::TRANSFER)) {
            transfer->WaitIdle();
        }
        if (Queue *graphics = metalDevice.GetQueue(QueueType::GRAPHICS)) {
            graphics->WaitIdle();
        }
        const uint64_t completedUpload = maxSubmittedUploadSerial.load(std::memory_order_acquire);
        if (completedUpload > 0u) {
            OnUploadSerialCompleted(completedUpload);
        }
    }

} // namespace sky::aurora
