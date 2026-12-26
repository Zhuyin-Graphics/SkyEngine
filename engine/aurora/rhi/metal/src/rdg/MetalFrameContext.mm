#include "MetalFrameContext.h"

#include <MetalCommandPool.h>
#include <MetalDevice.h>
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
            slotState.encodedPresentCmd = nullptr;
            slotState.encodedPresents.clear();
        }
        slots.clear();
        if (encoderPool) {
            encoderPool->Clear();
            encoderPool.reset();
        }
        graphicsTimelineSemaphore.Reset(nullptr);
    }

    std::variant<FrameError, BackendUploadSlice>
    MetalFrameContext::AllocateFrameUpload(BackendFrameSlot slot, uint64_t size, uint64_t alignment) noexcept
    {
        auto res = RhiFrameContextBase::AllocateFrameUpload(slot, size, alignment);
        if (const auto *slice = std::get_if<BackendUploadSlice>(&res)) {
            if (slot.slot < slots.size()) {
                auto &slotState = slots[slot.slot];
                slotState.uploadPayloadBytes += slice->size;
                slotState.uploadCopyBytes += slice->size;
                if (lastObservedUploadRingId != 0u && slice->pageId != lastObservedUploadRingId) {
                    ++slotState.nativeObjectsCreated;
                }
                lastObservedUploadRingId = slice->pageId;
            }
        }
        return res;
    }

    FrameOperationResult MetalFrameContext::OnResetSlotResources(uint32_t slotIndex) noexcept
    {
        if (slotIndex < slots.size()) {
            auto &slotState                 = slots[slotIndex];
            slotState.encodedPresentCmd     = nullptr;
            slotState.encodedPresents.clear();
            slotState.handlerAttachedCmd    = nullptr;
            slotState.hadEmptyCommandBuffer = false;
            slotState.uploadPayloadBytes    = 0u;
            slotState.uploadCopyBytes       = 0u;
            slotState.nativeObjectsCreated  = 0u;
            slotState.pendingAttachedPresents.clear();
        }
        return FrameOperationComplete{};
    }

    BackendCompileResult MetalFrameContext::OnCompileGraph(BackendFrameSlot                        slot,
                                                           std::shared_ptr<const FrozenFrameGraph> graph,
                                                           const ResolvedFrameGraphHandles        &resolved)
    {
        @autoreleasepool {
            const auto poolBefore = metalDevice.GetTransientPool().GetStats();
            const auto gfxBefore  = metalDevice.GetFramePipelineCache().GetStats();
            const auto cmpBefore  = metalDevice.GetFrameComputePipelineCache().GetStats();

            MetalFrameCompilerScratch *scratch = slot.slot < slots.size() ? &slots[slot.slot].compilerScratch : nullptr;
            MetalFrameCompiler         compiler(metalDevice);
            auto result = compiler.Compile(std::move(graph), resolved, &metalBackend.GetCapabilities(), encoderPool, scratch);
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

            auto allocation = AllocatePlanCommand(encoding->reservation, 0u);
            if (auto *error = std::get_if<FrameError>(&allocation)) {
                PublishEncoding(ticket, std::move(*error));
                return ticket;
            }
            auto *command = static_cast<MetalCommandBuffer *>(std::get<CommandBuffer *>(allocation));
            if (slotIdx < slots.size()) {
                slots[slotIdx].encodedPresentCmd  = nullptr;
                slots[slotIdx].encodedPresents.clear();
                slots[slotIdx].handlerAttachedCmd = nullptr;
            }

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

                uint32_t slotNativeCreated = 0u;
                if (slotIdx < slots.size()) {
                    const auto &slotState               = slots[slotIdx];
                    inputs.telemetry.uploadPayloadBytes = slotState.uploadPayloadBytes;
                    inputs.telemetry.uploadCopyBytes    = slotState.uploadCopyBytes;
                    inputs.telemetry.uploadBytes        = slotState.uploadPayloadBytes;
                    inputs.telemetry.uploadPages        = slotState.uploadPayloadBytes > 0u ? 1u : 0u;
                    slotNativeCreated                   = slotState.nativeObjectsCreated;
                }
                inputs.telemetry.nativeObjectsCreated = encoding->nativeObjectsCreated + slotNativeCreated;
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

            if (slotState != nullptr && slotState->encodedPresentCmd != nativeCmd) {
                slotState->encodedPresentCmd = nativeCmd;
                slotState->encodedPresents.clear();
            }
            for (size_t i = 0; i < presentSwapChains.size(); ++i) {
                if (presentSwapChains[i] != nullptr && presentSwapChains[i]->GetDevice() == &metalDevice) {
                    auto                 *mtlSc = static_cast<MetalSwapChain *>(presentSwapChains[i]);
                    const AttachedPresent key{mtlSc, presentSerials[i]};
                    const bool            alreadyEncoded =
                        slotState != nullptr &&
                        std::find(slotState->encodedPresents.begin(), slotState->encodedPresents.end(), key) != slotState->encodedPresents.end();
                    if (mtlSc->AttachPresentToCommandBuffer(presentSerials[i], nativeCmd, !alreadyEncoded)) {
                        handledPresents[i] = 1u;
                        if (slotState != nullptr) {
                            slotState->pendingAttachedPresents.push_back(key);
                            if (!alreadyEncoded) {
                                slotState->encodedPresents.push_back(key);
                            }
                        }
                    }
                }
            }

            if (slotState == nullptr || slotState->handlerAttachedCmd != nativeCmd) {
                id<MTLCommandBuffer>         cmd       = (__bridge id<MTLCommandBuffer>)nativeCmd;
                std::shared_ptr<WakeupRelay> relayCopy = wakeupRelay;
                [cmd addCompletedHandler:^(id<MTLCommandBuffer> completedCmd) {
                    if (!relayCopy) {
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
            slotState.encodedPresentCmd     = nullptr;
            slotState.encodedPresents.clear();
            slotState.handlerAttachedCmd    = nullptr;
            slotState.hadEmptyCommandBuffer = false;
            slotState.pendingAttachedPresents.clear();
        }
    }

} // namespace sky::aurora
