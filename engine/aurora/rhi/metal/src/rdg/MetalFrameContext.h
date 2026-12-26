#pragma once

#include "MetalFrameCompiler.h"
#include <aurora/rhi/Semaphore.h>
#include <common/RhiFrameContextBase.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace sky::aurora {

    class MetalDevice;
    class MetalRenderBackend;
    class MetalSwapChain;

    // Single-owner Metal frame stream owning its own MTLSharedEvent timeline,
    // lock-free completion wakeup relay, present rollback state, and reusable encoder scratch.
    class MetalFrameContext final : public RhiFrameContextBase {
    public:
        MetalFrameContext(MetalRenderBackend &backend, MetalDevice &device, TimelineId timelineId) noexcept;
        ~MetalFrameContext() override;

        MetalFrameContext(const MetalFrameContext &)            = delete;
        MetalFrameContext &operator=(const MetalFrameContext &) = delete;

        std::variant<FrameError, BackendUploadSlice>
        AllocateFrameUpload(BackendFrameSlot slot, uint64_t size, uint64_t alignment = 256) noexcept override;

    protected:
        bool                 InitContext(const FrameContextInit &init) noexcept override;
        void                 OnShutdownContext() noexcept override;
        FrameOperationResult OnResetSlotResources(uint32_t slotIndex) noexcept override;
        BackendCompileResult OnCompileGraph(BackendFrameSlot                        slot,
                                            std::shared_ptr<const FrozenFrameGraph> graph,
                                            const ResolvedFrameGraphHandles        &resolved) override;
        FrameDispatchResult  OnDispatchEncode(std::unique_ptr<BackendCompiledFrame> &compiled,
                                              const RenderWorkerPool                *workerPool) noexcept override;
        void                 OnBeforeQueueSubmit(uint32_t                             slotIndex,
                                                 uint64_t                             timelineValue,
                                                 SubmitInfo                          &submission,
                                                 std::span<const SurfacePresentItem>  presents,
                                                 std::span<SwapChain *const>          presentSwapChains,
                                                 std::span<const uint64_t>            presentSerials,
                                                 std::vector<CounterPtr<RefObject>>  &extraPins,
                                                 std::vector<uint8_t>                &handledPresents) noexcept override;
        void                 OnQueueSubmitOutcome(uint32_t slotIndex, bool submitted) noexcept override;
        void                 OnPostQueueSubmit(uint32_t slotIndex, uint64_t timelineValue, Fence *slotFence) noexcept override;
        void                 OnSlotCompleted(uint32_t slotIndex, uint64_t timelineValue) noexcept override;

    private:
        struct WakeupRelay;

        struct AttachedPresent {
            MetalSwapChain *swapChain = nullptr;
            uint64_t        serial    = 0;

            bool operator==(const AttachedPresent &) const = default;
        };

        struct SlotState {
            MetalFrameCompilerScratch    compilerScratch;
            std::vector<AttachedPresent> pendingAttachedPresents;
            void                        *encodedPresentCmd = nullptr;
            std::vector<AttachedPresent> encodedPresents;
            void                        *handlerAttachedCmd    = nullptr;
            bool                         hadEmptyCommandBuffer = false;
            uint64_t                     uploadPayloadBytes    = 0;
            uint64_t                     uploadCopyBytes       = 0;
            uint32_t                     nativeObjectsCreated  = 0;
        };

        MetalRenderBackend                &metalBackend;
        MetalDevice                       &metalDevice;
        SemaphorePtr                       graphicsTimelineSemaphore;
        std::shared_ptr<WakeupRelay>       wakeupRelay;
        std::shared_ptr<MetalEncoderPool>  encoderPool;
        std::vector<SlotState>             slots;
        uint64_t                           lastObservedUploadRingId = 0;
    };

} // namespace sky::aurora
