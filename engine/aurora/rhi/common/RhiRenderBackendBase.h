#pragma once

#include <aurora/backend/IRenderBackend.h>
#include <common/FrameContext.h>
#include <common/FrameTransientPool.h>
#include <common/PagedHandleTable.h>
#include <common/RhiFrameContextBase.h>
#include <common/TimelineRegistry.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace sky::aurora {

    class FrozenFrameGraph;

    std::optional<FrameError> ValidateRenderBackendInit(const RenderBackendInit &init) noexcept;
    std::optional<FrameError> ValidateFrameContextInit(const FrameContextInit &init) noexcept;

    struct ResolvedUploadCommand {
        UploadCommandKind kind             = UploadCommandKind::BUFFER;
        BufferPtr         stagingBuffer;
        uint64_t          stagingOffset    = 0;
        uint64_t          byteSize         = 0;
        BufferPtr         dstBuffer;
        uint64_t          dstOffset        = 0;
        ImagePtr          dstImage;
        BackendImageDesc  dstImageDesc;
        uint32_t          mipLevel         = 0;
        uint32_t          arrayLayer       = 0;
        Offset3D          imageOffset{};
        Extent3D          imageExtent{};
        uint32_t          rowPitch         = 0;
        bool              preserveContents = false;
    };

    // Thread-safe device-scope GPU IRenderBackend base with lock-free handle lookup, timelines, and upload ring.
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
        PixelFormatFeatureFlags    GetFormatFeatureFlags(PixelFormat format) const noexcept override;

        // IRenderBackend: Resource lifecycle (lock-free lookup, deferred RetireSet destruction).
        std::variant<FrameError, BufferHandle> CreateBuffer(const BackendBufferDesc &desc) noexcept override;
        FrameOperationResult                   DestroyBuffer(BufferHandle handle) noexcept override;
        FrameOperationResult WriteHostBuffer(BufferHandle handle, uint64_t offset, std::span<const std::byte> data) noexcept override;

        std::variant<FrameError, ImageHandle> CreateImage(const BackendImageDesc &desc) noexcept override;
        FrameOperationResult                  DestroyImage(ImageHandle handle) noexcept override;

        std::variant<FrameError, SamplerHandle> CreateSampler(const BackendSamplerDesc &desc) noexcept override;
        FrameOperationResult                    DestroySampler(SamplerHandle handle) noexcept override;

        std::variant<FrameError, ShaderHandle> CreateShader(const BackendShaderDesc &desc) noexcept override;
        FrameOperationResult                   DestroyShader(ShaderHandle handle) noexcept override;

        // IRenderBackend: Pure-CPU lock-free metadata queries.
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

        // IRenderBackend: Frame execution streams.
        std::variant<FrameError, std::unique_ptr<IFrameContext>> CreateFrameContext(const FrameContextInit &init = {}) noexcept override;

        // IRenderBackend: Device-level zero-copy upload ring.
        std::variant<FrameError, UploadStaging> AcquireUploadStaging(uint64_t size, uint64_t alignment = 256) noexcept override;
        FrameOperationResult                    ReleaseUploadStaging(uint64_t stagingToken) noexcept override;
        std::variant<FrameError, SyncPoint>
        SubmitUploads(std::span<const UploadCommand> commands, QueueClass preferredQueue = QueueClass::TRANSFER) noexcept override;
        UploadStatus                        QueryUpload(SyncPoint point) const noexcept override;
        TimelineId                          GetUploadTimelineId() const noexcept override;
        uint64_t                            AddUploadCompletionListener(std::function<void()> callback) override;
        void                                RemoveUploadCompletionListener(uint64_t listenerId) noexcept override;

        // IRenderBackend: Multi-timeline retirement and deferred resource reclamation.
        RetireSet CaptureRetireSet() const noexcept override;
        bool      IsRetired(const RetireSet &retireSet) const noexcept override;
        bool      IsPointCompleted(SyncPoint point) const noexcept override;
        void      EnqueueRetire(RetireSet retireSet, std::function<void()> releaser) override;
        size_t    ReclaimRetired() noexcept override;

        // IRenderBackend: Runtime switches and teardown sync.
        bool                  SetTransientAliasingMode(TransientAliasingMode mode) noexcept override;
        TransientAliasingMode GetTransientAliasingMode() const noexcept override;
        void                  WaitIdle() noexcept override;

        Device                  &GetDevice() noexcept;
        const Device            &GetDevice() const noexcept;
        const RenderBackendInit &GetInitInfo() const noexcept;
        TimelineRegistry        &GetTimelineRegistry() noexcept;
        const TimelineRegistry  &GetTimelineRegistry() const noexcept;
        bool                     IsInternalUploadPage(BufferHandle handle) const noexcept;

    protected:
        // Derived native backend hooks.
        virtual bool InitBackend(const RenderBackendInit &init)
        {
            (void)init;
            return true;
        }
        virtual std::variant<FrameError, std::unique_ptr<IFrameContext>>
        CreateNativeFrameContext(const FrameContextInit &init, TimelineId timelineId) noexcept = 0;
        virtual FrameOperationResult SubmitNativeUploads(std::span<const ResolvedUploadCommand> commands,
                                                         const UploadRoutingDecision           &routing,
                                                         uint64_t                               uploadValue) noexcept = 0;
        virtual void                 OnWaitIdle() noexcept
        {
        }
        virtual FrameOperationResult OnBeginRetireBindless(BindlessHandle handle) noexcept
        {
            (void)handle;
            return FrameError{FrameErrorCode::UNSUPPORTED, "Bindless unregistration is unsupported on this backend"};
        }
        virtual void OnFinishRetireBindless(BindlessHandle handle) noexcept
        {
            (void)handle;
        }
        virtual bool                  SetBackendTransientAliasingMode(TransientAliasingMode mode) noexcept;
        virtual TransientAliasingMode GetBackendTransientAliasingMode() const noexcept;

        // Must be called at the start of derived destructors after draining active async work.
        void ShutdownBase() noexcept;

        // Device-scope helpers for derived backends.
        AdapterInfo         &MutableAdapterInfo() noexcept;
        BackendCapabilities &MutableCapabilities() noexcept;
        bool                 IsDeviceLostFlag() const noexcept;
        void                 ObserveFailure(const FrameError &error) noexcept;
        void                 NotifyUploadCompleted(uint64_t uploadValue, bool failed = false) noexcept;

        // Acyclic submit lock DAG: uploadSubmitMutex -> (copyQueueMutex | graphicsQueueMutex) -> qfotListMutex.
        std::mutex &GetUploadSubmitMutex() noexcept;
        std::mutex &GetGraphicsQueueMutex() noexcept;
        std::mutex &GetCopyQueueMutex() noexcept;

    private:
        friend class RhiFrameContextBase;

        // Internal device-handle services consumed by RhiFrameContextBase.
        std::optional<FrameError> ResolveGraphHandles(const FrozenFrameGraph    &graph,
                                                      const FrameGraphAnalysis  &analysis,
                                                      TimelineId                 contextTimeline,
                                                      ResolvedFrameGraphHandles &outResolved) noexcept;
        std::variant<FrameError, BufferHandle>
        RegisterInternalUploadBuffer(const BackendBufferDesc &desc, BufferPtr native, uint8_t *persistentMapped) noexcept;
        void                      UnregisterInternalUploadBuffer(BufferHandle handle) noexcept;
        std::optional<FrameError> LookupBufferForReadback(BufferHandle handle, BackendBufferDesc &outDesc, BufferPtr &outNative) const noexcept;
        std::optional<FrameError> LookupImageForReadback(ImageHandle handle, BackendImageDesc &outDesc, FrameImageBacking &outBacking) const noexcept;
        std::optional<FrameError> ValidateAndCollectPresents(const FrozenFrameGraph                 *graph,
                                                             std::span<const SurfacePresentItem>     presents,
                                                             TimelineId                              contextTimeline,
                                                             std::vector<SwapChain *>               &outSwapChains,
                                                             std::vector<uint64_t>                  &outSerials,
                                                             std::vector<PendingSurfacePresentInfo> &outPending,
                                                             std::vector<SemaphoreSubmitInfo>       &outWaits,
                                                             std::vector<SemaphoreSubmitInfo>       &outSignals) noexcept;
        void                      MarkPresentsSubmitted(std::span<const PendingSurfacePresentInfo> presents,
                                                        std::span<const uint8_t>                   handledPresents) noexcept;
        void                      MarkPresentPresented(SurfaceHandle surface, uint64_t acquireSerial) noexcept;
        void                      RetireSurfaceAcquire(SurfaceHandle surface, uint64_t acquireSerial, ImageHandle imageHandle) noexcept;
        void                      ReleaseFrameContext(TimelineId timelineId) noexcept;
        void                      MarkDeviceLost() noexcept;

        struct State;
        std::unique_ptr<State> state;
    };

} // namespace sky::aurora
