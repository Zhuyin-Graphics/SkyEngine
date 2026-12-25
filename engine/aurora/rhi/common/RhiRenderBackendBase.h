#pragma once

#include <aurora/backend/IRenderBackend.h>
#include <common/BackendSlotTable.h>
#include <common/FrameContext.h>
#include <common/FrameTransientPool.h>
#include <common/FrameUploadArena.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <variant>
#include <vector>

namespace sky::aurora {

    struct ResolvedBufferUpload {
        BufferPtr            buffer;
        uint64_t             dstOffset = 0;
        std::vector<uint8_t> data;
    };

    struct ResolvedImageUpload {
        ImagePtr             image;
        BackendImageDesc     desc;
        uint32_t             mipLevel         = 0;
        uint32_t             arrayLayer       = 0;
        Offset3D             imageOffset{};
        Extent3D             imageExtent{};
        uint32_t             rowPitch         = 0;
        std::vector<uint8_t> data;
        bool                 preserveContents = false;
    };

    struct ResolvedUploadBatch {
        std::vector<ResolvedBufferUpload> buffers;
        std::vector<ResolvedImageUpload>  images;
        QueueClass                        queue = QueueClass::TRANSFER;
    };

    // Shared GPU IRenderBackend implementation providing generational slot tables, paged upload
    // arenas, boundary state ledgers, surface presentation bookkeeping, and readback rings.
    class RhiRenderBackendBase : public IRenderBackend {
    public:
        explicit RhiRenderBackendBase(Device &device);
        ~RhiRenderBackendBase() override;

        RhiRenderBackendBase(const RhiRenderBackendBase &)            = delete;
        RhiRenderBackendBase &operator=(const RhiRenderBackendBase &) = delete;

        bool InitBase(const RenderBackendInit &init) noexcept;

        // IRenderBackend: Identity and capabilities.
        API                        GetAPI() const noexcept override;
        const AdapterInfo         &GetAdapterInfo() const noexcept override;
        const BackendCapabilities &GetCapabilities() const noexcept override;
        uint32_t                   GetDeviceEpoch() const noexcept override;
        PixelFormatFeatureFlags    GetFormatFeatureFlags(PixelFormat format) const noexcept override;

        // IRenderBackend: Resource lifecycle.
        std::variant<FrameError, BufferHandle> CreateBuffer(const BackendBufferDesc &desc) noexcept override;
        FrameOperationResult                   DestroyBuffer(BufferHandle handle) noexcept override;
        FrameOperationResult WriteHostBuffer(BufferHandle handle, uint64_t offset, std::span<const std::byte> data) noexcept override;

        std::variant<FrameError, ImageHandle> CreateImage(const BackendImageDesc &desc) noexcept override;
        FrameOperationResult                  DestroyImage(ImageHandle handle) noexcept override;

        std::variant<FrameError, SamplerHandle> CreateSampler(const BackendSamplerDesc &desc) noexcept override;
        FrameOperationResult                    DestroySampler(SamplerHandle handle) noexcept override;

        std::variant<FrameError, ShaderHandle> CreateShader(const BackendShaderDesc &desc) noexcept override;
        FrameOperationResult                   DestroyShader(ShaderHandle handle) noexcept override;

        // IRenderBackend: Pure-CPU metadata queries.
        std::optional<BackendBufferDesc>            GetBufferDesc(BufferHandle handle) const noexcept override;
        std::optional<BackendImageDesc>             GetImageDesc(ImageHandle handle) const noexcept override;
        std::optional<BackendSamplerDesc>           GetSamplerDesc(SamplerHandle handle) const noexcept override;
        std::shared_ptr<const ShaderReflection>     GetShaderReflection(ShaderHandle handle) const noexcept override;
        std::shared_ptr<const ShaderParameterTable> GetShaderParameterTable(ShaderHandle handle) const noexcept override;

        // IRenderBackend: Surface lifecycle.
        std::variant<FrameError, SurfaceHandle> CreateSurface(const BackendSurfaceDesc &desc) noexcept override;
        SurfaceQueryResult                      QuerySurface(SurfaceHandle handle) const noexcept override;
        SurfaceAcquireResult                    AcquireSurface(SurfaceHandle handle, uint64_t timeoutNs = 1000000) noexcept override;
        FrameOperationResult                    AbandonSurface(SurfaceHandle handle, uint64_t acquireSerial) noexcept override;
        FrameOperationResult                    ResizeSurface(SurfaceHandle handle, uint32_t width, uint32_t height) noexcept override;
        FrameOperationResult                    DestroySurface(SurfaceHandle handle) noexcept override;

        // IRenderBackend: Unified bindless registration.
        std::variant<FrameError, BindlessHandle> RegisterBindlessImage(ImageHandle image, BindlessResourceKind kind) noexcept override;
        std::variant<FrameError, BindlessHandle>
        RegisterBindlessBuffer(BufferHandle buffer, BindlessResourceKind kind, uint64_t offset = 0, uint64_t range = 0) noexcept override;
        std::variant<FrameError, BindlessHandle> RegisterBindlessSampler(SamplerHandle sampler) noexcept override;
        FrameOperationResult                     UnregisterBindless(BindlessHandle handle) noexcept override;

        // IRenderBackend: Boundary state tracking.
        FrameOperationResult                                 TrackBuffer(BufferHandle handle, CopyBufferState initial) noexcept override;
        FrameOperationResult                                 TrackImage(ImageHandle handle, ImageBoundaryState initial) noexcept override;
        std::variant<FrameError, TrackedBufferStateSnapshot> GetBufferState(BufferHandle handle) const noexcept override;
        std::variant<FrameError, TrackedImageStateSnapshot>  GetImageState(ImageHandle handle) const noexcept override;
        FrameOperationResult                                 UntrackBuffer(BufferHandle handle) noexcept override;
        FrameOperationResult                                 UntrackImage(ImageHandle handle) noexcept override;

        // IRenderBackend: Generational N-slot frame lifecycle and upload sub-allocation.
        BeginBackendSlotResult                       BeginFrameSlot() noexcept override;
        std::variant<FrameError, BackendUploadSlice> AllocateFrameUpload(BackendFrameSlot slot, uint64_t size, uint64_t alignment = 256) noexcept override;
        FrameOperationResult                         DiscardFrameSlot(BackendFrameSlot slot) noexcept override;

        // IRenderBackend: Split compile / parallel encode / submit and convenience execution.
        FrameCompileResult   CompileFrame(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph) noexcept override;
        FrameDispatchResult  DispatchEncode(std::unique_ptr<BackendCompiledFrame> &compiled, ThreadPool *framePool = nullptr) noexcept override;
        FrameCollectResult   TryCollectEncode(const EncodingTicket &ticket) noexcept override;
        FrameOperationResult CancelEncode(const EncodingTicket &ticket) noexcept override;
        FrameSubmitResult    SubmitFrame(std::unique_ptr<RecordedFrame>     &recorded,
                                         std::span<const SurfacePresentItem> presents  = {},
                                         std::span<const ReadbackRequest>    readbacks = {}) noexcept override;
        std::variant<FrameError, uint64_t>
        ExecuteFrame(const std::shared_ptr<const FrozenFrameGraph> &graph, std::span<const ReadbackRequest> readbacks = {}) noexcept override;

        // IRenderBackend: Async uploads, polling, wakeup, runtime switches, and teardown sync.
        std::variant<FrameError, uint64_t> SubmitUploadBatch(const StreamingUploadBatch &batch) noexcept override;
        size_t                             PollCompletedFrames(std::span<FrameCompletion> destination) noexcept override;
        uint64_t                           PollCompletedSerial() const noexcept override;
        std::vector<CompletedReadback>     ConsumeCompletedReadbacks() noexcept override;
        void                               SetWakeupCallback(std::function<void()> callback) override;
        bool                               SetGpuProfilingEnabled(bool enabled) noexcept override;
        bool                               IsGpuProfilingEnabled() const noexcept override;
        bool                               SetTransientAliasingMode(TransientAliasingMode mode) noexcept override;
        TransientAliasingMode              GetTransientAliasingMode() const noexcept override;
        void                               WaitIdle() noexcept override;

        struct ScratchSlice {
            BufferPtr buffer;
            uint64_t  offset = 0;
            uint64_t  size   = 0;
        };

    protected:
        // Derived backend hooks.
        virtual bool InitBackend(const RenderBackendInit &init)
        {
            (void)init;
            return true;
        }
        virtual FrameOperationResult ResetSlotResources(uint32_t slotIndex) noexcept
        {
            (void)slotIndex;
            return FrameOperationComplete{};
        }
        virtual void BeginCompileTransaction(BackendFrameSlot slot) noexcept
        {
            (void)slot;
        }
        virtual std::optional<FrameError> RollbackCompileTransaction(BackendFrameSlot slot) noexcept
        {
            (void)slot;
            return std::nullopt;
        }
        virtual BackendCompileResult
        CompileGraph(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph, const ResolvedFrameGraphHandles &resolved)
        {
            (void)slot;
            (void)graph;
            (void)resolved;
            return FrameError{FrameErrorCode::UNSUPPORTED, "Backend did not implement CompileGraph"};
        }
        virtual FrameDispatchResult DispatchBackendEncode(std::unique_ptr<BackendCompiledFrame> &compiled, ThreadPool *framePool) noexcept
        {
            (void)compiled;
            (void)framePool;
            return FrameError{FrameErrorCode::UNSUPPORTED, "Backend did not implement DispatchBackendEncode"};
        }
        virtual FrameCollectResult PollBackendEncode(const EncodingTicket &ticket) noexcept
        {
            return TryCollectPublishedEncode(ticket);
        }
        virtual FrameOperationResult CancelBackendEncode(const EncodingTicket &ticket) noexcept
        {
            return CancelPublishedEncode(ticket);
        }
        virtual FrameOperationResult
        SubmitNativeUploadBatch(const ResolvedUploadBatch &batch, uint64_t uploadSerial) noexcept;
        virtual void OnBeforeQueueSubmit(SubmitInfo                           &submission,
                                         std::span<const SurfacePresentItem>   presents,
                                         std::span<SwapChain *const>           presentSwapChains,
                                         std::span<const uint64_t>             presentSerials,
                                         std::vector<CounterPtr<RefObject>>   &extraPins,
                                         std::vector<uint8_t>                 &handledPresents) noexcept
        {
            (void)submission;
            (void)presents;
            (void)presentSwapChains;
            (void)presentSerials;
            (void)extraPins;
            (void)handledPresents;
        }
        virtual void OnQueueSubmitOutcome(bool submitted) noexcept
        {
            (void)submitted;
        }
        virtual void OnPostQueueSubmit(uint32_t slotIndex, uint64_t serial, Fence *slotFence) noexcept
        {
            (void)slotIndex;
            (void)serial;
            (void)slotFence;
        }
        virtual void OnWaitIdle() noexcept
        {
        }
        virtual bool SetBackendGpuProfilingEnabled(bool enabled) noexcept
        {
            (void)enabled;
            return false;
        }
        virtual bool IsBackendGpuProfilingEnabled() const noexcept
        {
            return false;
        }
        virtual bool SetBackendTransientAliasingMode(TransientAliasingMode mode) noexcept;
        virtual TransientAliasingMode GetBackendTransientAliasingMode() const noexcept;

        // Must be called at the start of derived destructors after cancelling active async encodes.
        void ShutdownBase() noexcept;

        Device                  &GetDevice() noexcept;
        const Device            &GetDevice() const noexcept;
        const RenderBackendInit &GetInitInfo() const noexcept;
        uint32_t                 GetInflightFrames() const noexcept;
        uint32_t                 GetMaxRecordingsPerSlot() const noexcept;
        AdapterInfo             &MutableAdapterInfo() noexcept;
        BackendCapabilities     &MutableCapabilities() noexcept;
        bool                     IsDeviceLostFlag() const noexcept;
        void                     ObserveFailure(const FrameError &error) noexcept;
        void                     NotifyWakeup() noexcept;
        std::function<void()>    GetWakeupCallback() const;
        void                     AdvanceCompletedUploadSerial(uint64_t serial) noexcept;
        void                     OnUploadSerialCompleted(uint64_t serial) noexcept;
        uint64_t                 AllocateSubmissionSerial() noexcept;

        // Plan / encoding / command allocation helpers for derived GPU backends.
        std::optional<FrameError> ValidateAllocationSlot(BackendFrameSlot slot) const noexcept;
        bool                      MatchesIssuedPlan(const std::unique_ptr<BackendCompiledFrame> &compiled) const noexcept;
        void                    ClearIssuedPlan(uint32_t slotIndex) noexcept;
        FrameOperationResult    ValidatePlan(const FramePlanLease &plan) const noexcept;
        FrameOperationResult    ValidateCancelTicket(const EncodingTicket &ticket) const noexcept;
        FrameDispatchResult     BeginEncoding(const FramePlanLease &plan) noexcept;
        CommandAllocationResult AllocatePlanCommand(const FramePlanLease &plan, uint32_t ordinal) noexcept;
        FrameRecordResult       FinishPlanRecording(const FramePlanLease &plan, FrameRecordingInputs inputs) noexcept;
        void                    PublishEncoding(const EncodingTicket &ticket, FrameRecordResult result) noexcept;
        void                    PublishCancelledEncoding(const EncodingTicket &ticket) noexcept;
        FrameCollectResult      TryCollectPublishedEncode(const EncodingTicket &ticket) noexcept;
        FrameOperationResult    CancelPublishedEncode(const EncodingTicket &ticket) noexcept;

        // Per-slot GPU-only scratch buffer helper (used by DX12 copy-alignment fallback).
        std::variant<FrameError, ScratchSlice> AllocateScratchBuffer(BackendFrameSlot slot, uint64_t size, uint64_t alignment) noexcept;
        uint64_t                               GetScratchCursor(BackendFrameSlot slot) const noexcept;
        void                                   RestoreScratchCursor(BackendFrameSlot slot, uint64_t cursor) noexcept;
        uint64_t                               GetScratchBudgetBytes() const noexcept;

    private:
        struct State;
        std::unique_ptr<State> state;
    };

} // namespace sky::aurora
