#pragma once

#include "MetalFrameCompiler.h"
#include <aurora/rhi/CommandBuffer.h>
#include <aurora/rhi/Semaphore.h>
#include <common/RhiFrameContextBase.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace sky::aurora {

    class MetalCommandBuffer;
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

    protected:
        bool                 InitContext(const FrameContextInit &init) noexcept override;
        void                 OnShutdownContext() noexcept override;
        FrameOperationResult OnResetSlotResources(uint32_t slotIndex) noexcept override;
        BackendCompileResult OnCompileGraph(BackendFrameSlot                        slot,
                                            std::shared_ptr<const FrozenFrameGraph> graph,
                                            const ResolvedFrameGraphHandles        &resolved,
                                            const FrameGraphAnalysis               &analysis) override;
        uint32_t             BufferReadbackCopyAlignment() const noexcept override
        {
            return 4u;
        }
        FrameOperationResult OnRecordReadbacks(uint32_t                              slotIndex,
                                               std::span<const PreparedReadbackCopy> copies,
                                               CommandBufferPtr                     &outCommandBuffer,
                                               std::vector<RefObject *>             &extraPins) noexcept override;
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

        struct EncodedPresent {
            MetalSwapChain *swapChain = nullptr;
            uint64_t        serial    = 0;
            void           *cmdHandle = nullptr;
        };

        struct HandlerGate {
            std::atomic<uint64_t> activeGeneration{0u};
        };

        struct SlotState {
            std::unique_ptr<CommandPool> commandPool;
            MetalCommandBuffer          *frameCommand    = nullptr;
            MetalCommandBuffer          *readbackCommand = nullptr;
            MetalFrameCompilerScratch    compilerScratch;
            std::vector<AttachedPresent> pendingAttachedPresents;
            std::vector<EncodedPresent>  encodedPresents;
            void                        *handlerAttachedCmd = nullptr;
            std::shared_ptr<HandlerGate> handlerGate;
            bool                         hadEmptyCommandBuffer = false;
        };

        MetalRenderBackend               &metalBackend;
        MetalDevice                      &metalDevice;
        SemaphorePtr                      graphicsTimelineSemaphore;
        std::shared_ptr<WakeupRelay>      wakeupRelay;
        std::shared_ptr<MetalEncoderPool> encoderPool;
        std::vector<SlotState>            slots;
    };

} // namespace sky::aurora
