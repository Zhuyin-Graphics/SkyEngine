#pragma once

#include <aurora/backend/IFrameContext.h>
#include <common/FrameContext.h>
#include <common/TimelineRegistry.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace sky::aurora {

    class Device;
    class Fence;
    class RenderWorkerPool;
    class RhiRenderBackendBase;
    class SwapChain;
    struct SubmitInfo;

    struct PendingSurfacePresentInfo {
        SurfaceHandle                 surface;
        uint64_t                      acquireSerial = 0;
        ImageHandle                   imageHandle;
        std::shared_ptr<SwapChainPtr> swapChainPin;
        bool                          presented = false;
        bool                          abandoned = false;
    };

    // Single-owner, lock-free frame execution base for Vulkan/DX12/Metal IFrameContext subclasses.
    class RhiFrameContextBase : public IFrameContext {
    public:
        struct ScratchSlice {
            BufferPtr buffer;
            uint64_t  offset = 0;
            uint64_t  size   = 0;
        };

        RhiFrameContextBase(RhiRenderBackendBase &backend, TimelineId timelineId) noexcept;
        ~RhiFrameContextBase() override;

        RhiFrameContextBase(const RhiFrameContextBase &)            = delete;
        RhiFrameContextBase &operator=(const RhiFrameContextBase &) = delete;

        bool InitBase(const FrameContextInit &init) noexcept;

        // IFrameContext: Per-slot lifecycle and persistent upload ring.
        BeginBackendSlotResult                       BeginSlot() noexcept override;
        std::variant<FrameError, BackendUploadSlice> AllocateFrameUpload(BackendFrameSlot slot, uint64_t size, uint64_t alignment = 256) noexcept override;

        // IFrameContext: Compile, encode, submit, and discard.
        FrameCompileResult   Compile(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph) noexcept override;
        FrameDispatchResult  Dispatch(std::unique_ptr<BackendCompiledFrame> &compiled, const RenderWorkerPool *workerPool = nullptr) noexcept override;
        FrameCollectResult   TryCollect(const EncodingTicket &ticket) noexcept override;
        FrameOperationResult Cancel(const EncodingTicket &ticket) noexcept override;
        FrameSubmitResult    Submit(std::unique_ptr<RecordedFrame>     &recorded,
                                    std::span<const SurfacePresentItem> presents  = {},
                                    std::span<const ReadbackRequest>    readbacks = {}) noexcept override;
        FrameOperationResult Discard(BackendFrameSlot slot) noexcept override;

        // IFrameContext: Completion polling, readbacks, and timeline queries.
        size_t                         PollCompleted(std::span<FrameCompletion> destination) noexcept override;
        std::vector<CompletedReadback> ConsumeReadbacks() noexcept override;
        TimelineId                     GetTimelineId() const noexcept override;
        uint64_t                       ExpectedValue(BackendFrameSlot slot) const noexcept override;
        uint64_t                       CompletedValue() const noexcept override;

        // IFrameContext: Stream-owned persistent resource boundary tracking.
        FrameOperationResult                                 TrackBuffer(BufferHandle handle, CopyBufferState initial) noexcept override;
        FrameOperationResult                                 TrackImage(ImageHandle handle, ImageBoundaryState initial) noexcept override;
        std::variant<FrameError, TrackedBufferStateSnapshot> GetBufferState(BufferHandle handle) const noexcept override;
        std::variant<FrameError, TrackedImageStateSnapshot>  GetImageState(ImageHandle handle) const noexcept override;
        FrameOperationResult                                 UntrackBuffer(BufferHandle handle) noexcept override;
        FrameOperationResult                                 UntrackImage(ImageHandle handle) noexcept override;

        // IFrameContext: Wakeup notify, GPU profiling, and stream-scoped teardown sync.
        void SetCompletionNotify(std::function<void()> callback) override;
        bool SetGpuProfilingEnabled(bool enabled) noexcept override;
        bool IsGpuProfilingEnabled() const noexcept override;
        void WaitIdle() noexcept override;

        // Plan/recording helpers exposed so legacy bridge and native subclasses share slot tracking.
        uint16_t                  GetContextTag() const noexcept;
        std::optional<FrameError> ValidateAllocationSlot(BackendFrameSlot slot) const noexcept;
        bool                      MatchesIssuedPlan(const std::unique_ptr<BackendCompiledFrame> &compiled) const noexcept;
        void                      ClearIssuedPlan(uint32_t slotIndex) noexcept;
        FrameOperationResult      ValidatePlan(const FramePlanLease &plan) const noexcept;
        FrameOperationResult      ValidateCancelTicket(const EncodingTicket &ticket) const noexcept;
        FrameDispatchResult       BeginEncoding(const FramePlanLease &plan) noexcept;
        CommandAllocationResult   AllocatePlanCommand(const FramePlanLease &plan, uint32_t ordinal) noexcept;
        FrameRecordResult         FinishPlanRecording(const FramePlanLease &plan, FrameRecordingInputs inputs) noexcept;
        void                      PublishEncoding(const EncodingTicket &ticket, FrameRecordResult result) noexcept;
        void                      PublishCancelledEncoding(const EncodingTicket &ticket) noexcept;
        FrameCollectResult        TryCollectPublishedEncode(const EncodingTicket &ticket) noexcept;
        FrameOperationResult      CancelPublishedEncode(const EncodingTicket &ticket) noexcept;
        std::variant<FrameError, ScratchSlice> AllocateScratchBuffer(BackendFrameSlot slot, uint64_t size, uint64_t alignment) noexcept;
        uint64_t                  GetScratchCursor(BackendFrameSlot slot) const noexcept;
        void                      RestoreScratchCursor(BackendFrameSlot slot, uint64_t cursor) noexcept;
        uint64_t                  GetScratchBudgetBytes() const noexcept;
        uint64_t                  GetUploadRingHighWaterBytes() const noexcept;
        void                      NotifyGpuTimelineCompleted(uint64_t completedValue) noexcept;
        void                      NotifyCompletionCallback() noexcept;
        std::function<void()>     GetCompletionNotifyCopy() const;

    protected:
        // Derived native frame context hooks (VulkanFrameContext / D3D12FrameContext / MetalFrameContext).
        virtual bool InitContext(const FrameContextInit &init) noexcept
        {
            (void)init;
            return true;
        }
        virtual void OnShutdownContext() noexcept
        {
        }
        virtual FrameOperationResult OnResetSlotResources(uint32_t slotIndex) noexcept
        {
            (void)slotIndex;
            return FrameOperationComplete{};
        }
        virtual void OnBeginCompileTransaction(BackendFrameSlot slot) noexcept
        {
            (void)slot;
        }
        virtual std::optional<FrameError> OnRollbackCompileTransaction(BackendFrameSlot slot) noexcept
        {
            (void)slot;
            return std::nullopt;
        }
        virtual BackendCompileResult OnCompileGraph(BackendFrameSlot                        slot,
                                                    std::shared_ptr<const FrozenFrameGraph> graph,
                                                    const ResolvedFrameGraphHandles        &resolved) = 0;
        virtual FrameDispatchResult  OnDispatchEncode(std::unique_ptr<BackendCompiledFrame> &compiled,
                                                      const RenderWorkerPool                *workerPool) noexcept = 0;
        virtual FrameCollectResult   OnPollEncode(const EncodingTicket &ticket) noexcept
        {
            return TryCollectPublishedEncode(ticket);
        }
        virtual FrameOperationResult OnCancelEncode(const EncodingTicket &ticket) noexcept
        {
            return CancelPublishedEncode(ticket);
        }
        virtual void OnBeforeQueueSubmit(uint32_t                             slotIndex,
                                         uint64_t                             timelineValue,
                                         SubmitInfo                          &submission,
                                         std::span<const SurfacePresentItem>  presents,
                                         std::span<SwapChain *const>          presentSwapChains,
                                         std::span<const uint64_t>            presentSerials,
                                         std::vector<CounterPtr<RefObject>>  &extraPins,
                                         std::vector<uint8_t>                &handledPresents) noexcept
        {
            (void)slotIndex;
            (void)timelineValue;
            (void)submission;
            (void)presents;
            (void)presentSwapChains;
            (void)presentSerials;
            (void)extraPins;
            (void)handledPresents;
        }
        virtual void OnQueueSubmitOutcome(uint32_t slotIndex, bool submitted) noexcept
        {
            (void)slotIndex;
            (void)submitted;
        }
        virtual void OnPostQueueSubmit(uint32_t slotIndex, uint64_t timelineValue, Fence *slotFence) noexcept
        {
            (void)slotIndex;
            (void)timelineValue;
            (void)slotFence;
        }
        virtual void OnSlotCompleted(uint32_t slotIndex, uint64_t timelineValue) noexcept
        {
            (void)slotIndex;
            (void)timelineValue;
        }
        virtual void OnWaitIdleContext() noexcept
        {
        }
        virtual bool OnSetGpuProfilingEnabled(bool enabled) noexcept
        {
            (void)enabled;
            return false;
        }
        virtual bool OnIsGpuProfilingEnabled() const noexcept
        {
            return false;
        }

        // Must be called at the start of derived destructors after draining active async encodes.
        void ShutdownContext() noexcept;

        RhiRenderBackendBase     &GetBackend() noexcept;
        const RhiRenderBackendBase &GetBackend() const noexcept;
        Device                   &GetDevice() noexcept;
        const Device             &GetDevice() const noexcept;
        const FrameContextInit   &GetInitInfo() const noexcept;
        uint32_t                  GetInflightFrames() const noexcept;
        uint32_t                  GetMaxRecordingsPerSlot() const noexcept;
        bool                      IsDeviceLost() const noexcept;
        void                      ObserveFailure(const FrameError &error) noexcept;

    private:
        friend class RhiRenderBackendBase;

        struct State;
        std::unique_ptr<State> state;
    };

} // namespace sky::aurora
