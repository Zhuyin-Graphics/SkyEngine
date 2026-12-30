#include "MetalFrameContext.h"

#include <MetalBuffer.h>
#include <MetalCommandPool.h>
#include <MetalDevice.h>
#include <MetalImage.h>
#include <MetalSwapChain.h>
#include <MetalSync.h>
#include <aurora/rhi/SubmitInfo.h>
#include <rdg/MetalRenderBackend.h>

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>

namespace sky::aurora {

    namespace {
        FrameError MakeError(FrameErrorCode code, const char *message = nullptr)
        {
            return FrameError{code, message ? message : std::string{}};
        }
    } // namespace

    // Delivers GPU completion callbacks strictly outside WakeupRelay::mutex and drains cleanly on teardown.
    struct MetalFrameContext::WakeupRelay {
        std::mutex              mutex;
        std::condition_variable drainCv;
        MetalFrameContext      *context  = nullptr;
        uint32_t                inFlight = 0u;
        bool                    detached = false;
        std::atomic_uint64_t    maxGpuCompleted{0u};

        void Detach() noexcept
        {
            std::unique_lock lock(mutex);
            detached = true;
            context  = nullptr;
            drainCv.wait(lock, [this]() { return inFlight == 0u; });
        }

        void RecordCompleted(uint64_t timelineValue, bool succeeded) noexcept
        {
            if (succeeded && timelineValue > 0u) {
                uint64_t cur = maxGpuCompleted.load(std::memory_order_acquire);
                while (timelineValue > cur &&
                       !maxGpuCompleted.compare_exchange_weak(cur, timelineValue, std::memory_order_acq_rel, std::memory_order_acquire)) {
                }
            }

            MetalFrameContext *ctx = nullptr;
            {
                std::lock_guard lock(mutex);
                if (detached || context == nullptr) {
                    return;
                }
                ctx = context;
                ++inFlight;
            }

            if (succeeded && timelineValue > 0u) {
                const uint64_t before = ctx->CompletedValue();
                ctx->NotifyGpuTimelineCompleted(timelineValue);
                if (ctx->CompletedValue() == before) {
                    ctx->NotifyCompletionCallback();
                }
            } else {
                ctx->NotifyCompletionCallback();
            }

            bool notifyDrain = false;
            {
                std::lock_guard lock(mutex);
                if (--inFlight == 0u && detached) {
                    notifyDrain = true;
                }
            }
            if (notifyDrain) {
                drainCv.notify_all();
            }
        }
    };

    MetalFrameContext::MetalFrameContext(MetalRenderBackend &backend, MetalDevice &device, TimelineId timelineId) noexcept
        : RhiFrameContextBase(backend, timelineId), metalBackend(backend), metalDevice(device)
    {
    }

    MetalFrameContext::~MetalFrameContext()
    {
        ShutdownContext();
    }

    bool MetalFrameContext::InitContext(const FrameContextInit &init) noexcept
    {
        @autoreleasepool {
            Semaphore::Descriptor semDesc{};
            semDesc.type              = SemaphoreType::TIMELINE;
            semDesc.initialValue      = 0u;
            graphicsTimelineSemaphore = SemaphorePtr(metalDevice.CreateSema(semDesc));
            if (!graphicsTimelineSemaphore) {
                return false;
            }

            slots.clear();
            slots.resize(init.inflightFrames);
            for (auto &slotState : slots) {
                slotState.commandPool.reset(metalDevice.CreateCommandPool(QueueType::GRAPHICS));
                if (!slotState.commandPool) {
                    slots.clear();
                    return false;
                }
                slotState.frameCommand    = static_cast<MetalCommandBuffer *>(slotState.commandPool->Allocate());
                slotState.readbackCommand = static_cast<MetalCommandBuffer *>(slotState.commandPool->Allocate());
                slotState.handlerGate     = std::make_shared<HandlerGate>();
                if (!slotState.frameCommand || !slotState.readbackCommand || !slotState.handlerGate) {
                    slots.clear();
                    return false;
                }
            }
            encoderPool          = std::make_shared<MetalEncoderPool>();
            wakeupRelay          = std::make_shared<WakeupRelay>();
            wakeupRelay->context = this;
            return true;
        }
    }

    void MetalFrameContext::OnShutdownContext() noexcept
    {
        if (wakeupRelay) {
            wakeupRelay->Detach();
        }
        for (auto &slotState : slots) {
            for (const auto &entry : slotState.pendingAttachedPresents) {
                if (entry.swapChain != nullptr) {
                    entry.swapChain->DetachPendingPresent(entry.serial);
                }
            }
            slotState.pendingAttachedPresents.clear();
            slotState.encodedPresents.clear();
            if (slotState.handlerGate) {
                slotState.handlerGate->activeGeneration.fetch_add(1u, std::memory_order_acq_rel);
            }
        }
        slots.clear();
        if (encoderPool) {
            encoderPool->Clear();
            encoderPool.reset();
        }
        graphicsTimelineSemaphore.Reset(nullptr);
    }

    FrameOperationResult MetalFrameContext::OnResetSlotResources(uint32_t slotIndex) noexcept
    {
        if (slotIndex < slots.size()) {
            auto &slotState = slots[slotIndex];
            if (slotState.frameCommand != nullptr) {
                slotState.frameCommand->ResetNativeHandle();
            }
            if (slotState.readbackCommand != nullptr) {
                slotState.readbackCommand->ResetNativeHandle();
            }
            if (slotState.handlerGate) {
                slotState.handlerGate->activeGeneration.fetch_add(1u, std::memory_order_acq_rel);
            }
            slotState.encodedPresents.clear();
            slotState.handlerAttachedCmd    = nullptr;
            slotState.hadEmptyCommandBuffer = false;
            slotState.pendingAttachedPresents.clear();
        }
        return FrameOperationComplete{};
    }

    BackendCompileResult MetalFrameContext::OnCompileGraph(BackendFrameSlot                        slot,
                                                           std::shared_ptr<const FrozenFrameGraph> graph,
                                                           const ResolvedFrameGraphHandles        &resolved,
                                                           const FrameGraphAnalysis               &analysis)
    {
        @autoreleasepool {
            const auto poolBefore = metalDevice.GetTransientPool().GetStats();
            const auto gfxBefore  = metalDevice.GetFramePipelineCache().GetStats();
            const auto cmpBefore  = metalDevice.GetFrameComputePipelineCache().GetStats();

            MetalFrameCompilerScratch *scratch = slot.slot < slots.size() ? &slots[slot.slot].compilerScratch : nullptr;
            MetalFrameCompiler         compiler(metalDevice);
            auto result = compiler.Compile(std::move(graph), resolved, analysis, &metalBackend.GetCapabilities(), encoderPool, scratch);
            if (auto *error = std::get_if<FrameError>(&result)) {
                return std::move(*error);
            }
            if (std::holds_alternative<FrameNoWork>(result)) {
                return FrameNoWork{};
            }

            const auto poolAfter   = metalDevice.GetTransientPool().GetStats();
            const auto gfxAfter    = metalDevice.GetFramePipelineCache().GetStats();
            const auto cmpAfter    = metalDevice.GetFrameComputePipelineCache().GetStats();
            const uint64_t created =
                (poolAfter.allocations >= poolBefore.allocations ? poolAfter.allocations - poolBefore.allocations : 0u) +
                (poolAfter.heapAllocations >= poolBefore.heapAllocations ? poolAfter.heapAllocations - poolBefore.heapAllocations : 0u) +
                (gfxAfter.misses >= gfxBefore.misses ? gfxAfter.misses - gfxBefore.misses : 0u) +
                (cmpAfter.misses >= cmpBefore.misses ? cmpAfter.misses - cmpBefore.misses : 0u);

            auto  plan                 = std::move(std::get<std::unique_ptr<MetalCompiledFrame>>(result));
            plan->nativeObjectsCreated = static_cast<uint32_t>(std::min<uint64_t>(created, UINT32_MAX));
            auto *raw                  = plan.get();
            return BackendCompilePlan{std::move(plan), raw->graph.get(), &raw->resources, raw->finalImageContents, &raw->reservation};
        }
    }

    FrameOperationResult MetalFrameContext::OnRecordReadbacks(uint32_t                              slotIndex,
                                                              std::span<const PreparedReadbackCopy> copies,
                                                              CommandBufferPtr                     &outCommandBuffer,
                                                              std::vector<RefObject *>             &extraPins) noexcept
    {
        (void)extraPins;
        outCommandBuffer = nullptr;
        @autoreleasepool {
            if (copies.empty()) {
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal readback copy list is empty");
            }
            if (slotIndex >= slots.size() || slots[slotIndex].readbackCommand == nullptr) {
                return MakeError(FrameErrorCode::INVALID_STATE, "Metal readback command buffer unavailable");
            }
            for (const auto &copy : copies) {
                if (copy.dstStaging == nullptr || copy.dstStaging->GetDevice() != &metalDevice ||
                    static_cast<const MetalBuffer *>(copy.dstStaging)->GetNativeHandle() == nullptr) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal readback staging buffer is invalid or belongs to another device");
                }
                id<MTLBuffer> dstBuf = (__bridge id<MTLBuffer>)static_cast<const MetalBuffer *>(copy.dstStaging)->GetNativeHandle();
                if (copy.kind == ReadbackKind::BUFFER) {
                    if (copy.srcBuffer == nullptr || copy.srcBuffer->GetDevice() != &metalDevice ||
                        static_cast<const MetalBuffer *>(copy.srcBuffer)->GetNativeHandle() == nullptr) {
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal readback source buffer is invalid or belongs to another device");
                    }
                    id<MTLBuffer> srcBuf = (__bridge id<MTLBuffer>)static_cast<const MetalBuffer *>(copy.srcBuffer)->GetNativeHandle();
                    if ((copy.srcOffset % 4u) != 0u || (copy.dstOffset % 4u) != 0u || (copy.byteSize % 4u) != 0u ||
                        copy.srcOffset > static_cast<uint64_t>(srcBuf.length) ||
                        copy.byteSize > static_cast<uint64_t>(srcBuf.length) - copy.srcOffset ||
                        copy.dstOffset > static_cast<uint64_t>(dstBuf.length) ||
                        copy.byteSize > static_cast<uint64_t>(dstBuf.length) - copy.dstOffset) {
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT,
                                         "Metal buffer readback requires 4-byte aligned in-bounds source, destination, and size");
                    }
                } else if (copy.kind == ReadbackKind::IMAGE) {
                    if (copy.srcImage == nullptr || copy.srcImage->GetDevice() != &metalDevice ||
                        static_cast<const MetalImage *>(copy.srcImage)->GetNativeHandle() == nullptr ||
                        !copy.imageExtent.width || !copy.imageExtent.height || !copy.imageExtent.depth) {
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal readback source image is invalid or belongs to another device");
                    }
                } else {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid Metal readback copy kind");
                }
            }

            MetalCommandBuffer *cmd               = slots[slotIndex].readbackCommand;
            void               *oldReadbackNative = cmd->GetNativeHandle();
            if (oldReadbackNative != nullptr) {
                auto &encoded = slots[slotIndex].encodedPresents;
                encoded.erase(std::remove_if(encoded.begin(), encoded.end(),
                                             [oldReadbackNative](const EncodedPresent &entry) { return entry.cmdHandle == oldReadbackNative; }),
                              encoded.end());
                if (slots[slotIndex].handlerAttachedCmd == oldReadbackNative) {
                    slots[slotIndex].handlerAttachedCmd = nullptr;
                }
            }
            cmd->Begin();
            id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)cmd->GetNativeHandle();
            if (cb == nil) {
                cmd->End();
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal readback command buffer creation failed");
            }

            if (!copies.empty()) {
                id<MTLBlitCommandEncoder> encoder = [cb blitCommandEncoder];
                if (encoder == nil) {
                    cmd->RecordError({GpuErrorCode::OUT_OF_MEMORY});
                    cmd->End();
                    return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal readback blit encoder creation failed");
                }
                cmd->NotifyEncoderBegin(MetalCommandBuffer::ActiveEncoderKind::Blit, (__bridge void *)encoder);

                for (const auto &copy : copies) {
                    id<MTLBuffer> dstBuf = (__bridge id<MTLBuffer>)static_cast<const MetalBuffer *>(copy.dstStaging)->GetNativeHandle();
                    if (copy.kind == ReadbackKind::BUFFER) {
                        if (copy.byteSize > 0u) {
                            id<MTLBuffer> srcBuf = (__bridge id<MTLBuffer>)static_cast<const MetalBuffer *>(copy.srcBuffer)->GetNativeHandle();
                            [encoder copyFromBuffer:srcBuf
                                       sourceOffset:static_cast<NSUInteger>(copy.srcOffset)
                                           toBuffer:dstBuf
                                  destinationOffset:static_cast<NSUInteger>(copy.dstOffset)
                                               size:static_cast<NSUInteger>(copy.byteSize)];
                        }
                    } else {
                        const auto          *metalImg = static_cast<const MetalImage *>(copy.srcImage);
                        id<MTLTexture>       srcTex   = (__bridge id<MTLTexture>)metalImg->GetNativeHandle();
                        const MTLTextureType texType  = srcTex.textureType;
                        const bool           is1D     = (texType == MTLTextureType1D || texType == MTLTextureType1DArray);
                        const NSUInteger     bytesPerRow   = is1D ? 0u : static_cast<NSUInteger>(copy.alignedRowBytes);
                        const NSUInteger     bytesPerImage = is1D ? 0u : static_cast<NSUInteger>(copy.alignedRowBytes * copy.rowCount);
                        const auto          &fmtInfo       = GetImageFormatInfo(copy.imageDesc.format);
                        const MTLBlitOption  options =
                            (fmtInfo.hasDepth && fmtInfo.hasStencil)
                                ? ((copy.imageAspect.TestBit(AspectFlagBit::STENCIL_BIT) &&
                                    !copy.imageAspect.TestBit(AspectFlagBit::DEPTH_BIT))
                                       ? MTLBlitOptionStencilFromDepthStencil
                                       : MTLBlitOptionDepthFromDepthStencil)
                                : MTLBlitOptionNone;
                        [encoder copyFromTexture:srcTex
                                     sourceSlice:static_cast<NSUInteger>(copy.arrayLayer)
                                     sourceLevel:static_cast<NSUInteger>(copy.mipLevel)
                                    sourceOrigin:MTLOriginMake(0, 0, 0)
                                      sourceSize:MTLSizeMake(static_cast<NSUInteger>(copy.imageExtent.width),
                                                             static_cast<NSUInteger>(copy.imageExtent.height),
                                                             static_cast<NSUInteger>(copy.imageExtent.depth))
                                        toBuffer:dstBuf
                               destinationOffset:static_cast<NSUInteger>(copy.dstOffset)
                          destinationBytesPerRow:bytesPerRow
                        destinationBytesPerImage:bytesPerImage
                                         options:options];
                    }
                }

                cmd->NotifyEncoderWillEnd();
                [encoder endEncoding];
                cmd->NotifyEncoderEnd();
            }

            cmd->End();
            if (const auto err = cmd->GetRecordingError(); err.code != GpuErrorCode::NONE) {
                return FrameError{FrameErrorCode::ENCODE_FAILED, "Metal readback recording failed", err};
            }
            outCommandBuffer = cmd;
            return FrameOperationComplete{};
        }
    }

    FrameDispatchResult MetalFrameContext::OnDispatchEncode(std::unique_ptr<BackendCompiledFrame> &compiled,
                                                            const RenderWorkerPool                *workerPool) noexcept
    {
        (void)workerPool;
        @autoreleasepool {
            if (!MatchesIssuedPlan(compiled)) {
                return MakeError(FrameErrorCode::WRONG_CONTEXT, "Compiled frame does not match active slot plan");
            }
            auto *plan = static_cast<MetalCompiledFrame *>(compiled.get());

            auto started = BeginEncoding(plan->reservation);
            if (auto *error = std::get_if<FrameError>(&started)) {
                return std::move(*error);
            }
            const auto                          ticket = std::get<EncodingTicket>(started);
            std::unique_ptr<MetalCompiledFrame> encoding(static_cast<MetalCompiledFrame *>(compiled.release()));
            const uint32_t                      slotIdx = encoding->reservation.identity.slot.slot;
            ClearIssuedPlan(slotIdx);

            if (slotIdx >= slots.size() || slots[slotIdx].frameCommand == nullptr) {
                PublishEncoding(ticket, MakeError(FrameErrorCode::INVALID_STATE, "Metal slot command buffer unavailable"));
                return ticket;
            }
            auto *command = slots[slotIdx].frameCommand;
            if (slots[slotIdx].handlerGate) {
                slots[slotIdx].handlerGate->activeGeneration.fetch_add(1u, std::memory_order_acq_rel);
            }
            slots[slotIdx].encodedPresents.clear();
            slots[slotIdx].handlerAttachedCmd = nullptr;

            command->Begin();
            auto encodeError = encoding->encoder->Encode(metalDevice, *command, metalBackend.IsBindlessEnabled(), metalBackend.IsResidencySetEnabled());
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
            inputs.commands.push_back(command);
            {
                const auto poolStats = metalDevice.GetTransientPool().GetStats();
                const auto gfxPso    = metalDevice.GetFramePipelineCache().GetStats();
                const auto cmpPso    = metalDevice.GetFrameComputePipelineCache().GetStats();
                PopulateCommonFrameGraphTelemetry(*encoding->graph, encoding->livePasses, encoding->resources, poolStats, inputs.telemetry);
                inputs.telemetry.barriers                = encoding->encoder->aliasFenceCount;
                inputs.telemetry.encodeWorkers           = 1u;
                inputs.telemetry.encodeTasks             = static_cast<uint32_t>(encoding->encoder->steps.size());
                inputs.telemetry.encodeBatches           = 1u;
                inputs.telemetry.psoHits                 = gfxPso.hits + cmpPso.hits;
                inputs.telemetry.psoMisses               = gfxPso.misses + cmpPso.misses;
                inputs.telemetry.mergedRenderPasses      = encoding->mergedRenderPasses;
                inputs.telemetry.mergedSubpasses         = encoding->mergedSubpasses;
                inputs.telemetry.memorylessImages        = encoding->memorylessImages;
                inputs.telemetry.memorylessSavedBytes    = encoding->memorylessSavedBytes;
                inputs.telemetry.elidedStoreOps          = encoding->elidedStoreOps;
                inputs.telemetry.ringHighWaterBytes      = GetUploadRingHighWaterBytes();
                inputs.telemetry.bindingGroupCacheHits   = encoding->bindingGroupCacheHits;
                inputs.telemetry.bindingGroupCacheMisses = encoding->bindingGroupCacheMisses;
                inputs.telemetry.nativeObjectsCreated    = encoding->nativeObjectsCreated;
            }

            inputs.receipt = {encoding->graph, std::move(encoding->livePasses)};
            inputs.payload =
                std::make_shared<MetalFrameGpuPayload>(std::move(encoding->resources), std::move(encoding->encoder), encoderPool);
            PublishEncoding(ticket, FinishPlanRecording(encoding->reservation, std::move(inputs)));
            return ticket;
        }
    }

    void MetalFrameContext::OnBeforeQueueSubmit(uint32_t                             slotIndex,
                                                uint64_t                             timelineValue,
                                                SubmitInfo                          &submission,
                                                std::span<const SurfacePresentItem>  presents,
                                                std::span<SwapChain *const>          presentSwapChains,
                                                std::span<const uint64_t>            presentSerials,
                                                std::vector<CounterPtr<RefObject>>  &extraPins,
                                                std::vector<uint8_t>                &handledPresents) noexcept
    {
        (void)presents;
        (void)extraPins;
        @autoreleasepool {
            // Only insert cross-queue upload wait when an incomplete upload ran on QueueType::TRANSFER.
            if (const uint64_t pendingCopyUpload = metalBackend.GetPendingCopyQueueUploadValue(); pendingCopyUpload > 0u) {
                if (Semaphore *uploadSem = metalBackend.GetUploadSemaphore()) {
                    submission.waitSemaphores.push_back(SemaphoreSubmitInfo{uploadSem, pendingCopyUpload, PipelineStageBit::TOP});
                }
            }
            if (graphicsTimelineSemaphore && timelineValue > 0u) {
                submission.signalSemaphores.push_back(
                    SemaphoreSubmitInfo{graphicsTimelineSemaphore.Get(), timelineValue, PipelineStageBit::BOTTOM});
            }

            SlotState *slotState = slotIndex < slots.size() ? &slots[slotIndex] : nullptr;
            if (slotState != nullptr) {
                slotState->pendingAttachedPresents.clear();
                slotState->hadEmptyCommandBuffer = submission.commandBuffers.empty();
            }
            if (submission.commandBuffers.empty()) {
                return;
            }

            auto *lastCmd   = static_cast<MetalCommandBuffer *>(submission.commandBuffers.back());
            void *nativeCmd = lastCmd != nullptr ? lastCmd->GetNativeHandle() : nullptr;
            if (nativeCmd == nullptr) {
                if (slotState != nullptr) {
                    slotState->hadEmptyCommandBuffer = true;
                }
                return;
            }

            auto isInSubmission = [&](void *handle) noexcept {
                if (handle == nullptr) {
                    return false;
                }
                for (CommandBuffer *cbPtr : submission.commandBuffers) {
                    if (cbPtr != nullptr && static_cast<MetalCommandBuffer *>(cbPtr)->GetNativeHandle() == handle) {
                        return true;
                    }
                }
                return false;
            };
            if (slotState != nullptr) {
                auto &encoded = slotState->encodedPresents;
                encoded.erase(std::remove_if(encoded.begin(), encoded.end(),
                                             [&](const EncodedPresent &entry) { return !isInSubmission(entry.cmdHandle); }),
                              encoded.end());
            }
            for (size_t i = 0; i < presentSwapChains.size(); ++i) {
                if (presentSwapChains[i] != nullptr && presentSwapChains[i]->GetDevice() == &metalDevice) {
                    auto                 *mtlSc = static_cast<MetalSwapChain *>(presentSwapChains[i]);
                    const AttachedPresent key{mtlSc, presentSerials[i]};
                    const bool            alreadyEncoded =
                        slotState != nullptr &&
                        std::any_of(slotState->encodedPresents.begin(), slotState->encodedPresents.end(),
                                    [&](const EncodedPresent &entry) { return entry.swapChain == mtlSc && entry.serial == presentSerials[i]; });
                    if (mtlSc->AttachPresentToCommandBuffer(presentSerials[i], nativeCmd, !alreadyEncoded)) {
                        handledPresents[i] = 1u;
                        if (slotState != nullptr) {
                            slotState->pendingAttachedPresents.push_back(key);
                            if (!alreadyEncoded) {
                                slotState->encodedPresents.push_back(EncodedPresent{mtlSc, presentSerials[i], nativeCmd});
                            }
                        }
                    }
                }
            }

            if (slotState == nullptr || slotState->handlerAttachedCmd != nativeCmd) {
                id<MTLCommandBuffer>         cmd       = (__bridge id<MTLCommandBuffer>)nativeCmd;
                std::shared_ptr<WakeupRelay> relayCopy = wakeupRelay;
                std::shared_ptr<HandlerGate> gateCopy  = slotState != nullptr ? slotState->handlerGate : nullptr;
                const uint64_t               gen =
                    gateCopy ? (gateCopy->activeGeneration.fetch_add(1u, std::memory_order_acq_rel) + 1u) : 0u;
                [cmd addCompletedHandler:^(id<MTLCommandBuffer> completedCmd) {
                    if (!relayCopy || (gateCopy && gateCopy->activeGeneration.load(std::memory_order_acquire) != gen)) {
                        return;
                    }
                    const bool succeeded = (completedCmd.status != MTLCommandBufferStatusError);
                    relayCopy->RecordCompleted(timelineValue, succeeded);
                }];
                if (slotState != nullptr) {
                    slotState->handlerAttachedCmd = nativeCmd;
                }
            }
        }
    }

    void MetalFrameContext::OnQueueSubmitOutcome(uint32_t slotIndex, bool submitted) noexcept
    {
        if (slotIndex >= slots.size()) {
            return;
        }
        auto &slotState = slots[slotIndex];
        if (!submitted) {
            for (const auto &entry : slotState.pendingAttachedPresents) {
                if (entry.swapChain != nullptr) {
                    entry.swapChain->DetachPendingPresent(entry.serial);
                }
            }
        }
        slotState.pendingAttachedPresents.clear();
    }

    void MetalFrameContext::OnPostQueueSubmit(uint32_t slotIndex, uint64_t timelineValue, Fence *slotFence) noexcept
    {
        (void)slotFence;
        @autoreleasepool {
            if (slotIndex < slots.size() && slots[slotIndex].hadEmptyCommandBuffer && graphicsTimelineSemaphore && timelineValue > 0u) {
                if (@available(macOS 10.14, iOS 12.0, *)) {
                    auto *mtlSema = static_cast<MetalSemaphore *>(graphicsTimelineSemaphore.Get());
                    if (void *evPtr = mtlSema->GetSharedEvent(); evPtr != nullptr) {
                        id<MTLSharedEvent>      event    = (__bridge id<MTLSharedEvent>)evPtr;
                        MTLSharedEventListener *listener = nil;
                        if (void *shared = metalDevice.GetSharedEventListener(); shared != nullptr) {
                            listener = (__bridge MTLSharedEventListener *)shared;
                        } else {
                            listener = [[MTLSharedEventListener alloc] init];
                        }
                        if (listener != nil) {
                            std::shared_ptr<WakeupRelay> relayCopy = wakeupRelay;
                            [event notifyListener:listener
                                          atValue:timelineValue
                                            block:^(id<MTLSharedEvent>, uint64_t) {
                                                if (relayCopy) {
                                                    relayCopy->RecordCompleted(timelineValue, true);
                                                }
                                            }];
                        }
                    }
                }
            }
        }
        // Close the race where addCompletedHandler fired before RhiFrameContextBase marked the ticket SUBMITTED.
        if (wakeupRelay && timelineValue > 0u) {
            const uint64_t completed = wakeupRelay->maxGpuCompleted.load(std::memory_order_acquire);
            if (completed >= timelineValue) {
                NotifyGpuTimelineCompleted(completed);
            }
        }
    }

    void MetalFrameContext::OnSlotCompleted(uint32_t slotIndex, uint64_t timelineValue) noexcept
    {
        (void)timelineValue;
        if (slotIndex < slots.size()) {
            auto &slotState                 = slots[slotIndex];
            if (slotState.handlerGate) {
                slotState.handlerGate->activeGeneration.fetch_add(1u, std::memory_order_acq_rel);
            }
            slotState.encodedPresents.clear();
            slotState.handlerAttachedCmd    = nullptr;
            slotState.hadEmptyCommandBuffer = false;
            slotState.pendingAttachedPresents.clear();
        }
    }

} // namespace sky::aurora
