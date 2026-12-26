#pragma once

#include <aurora/backend/BackendTypes.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <variant>

namespace sky::aurora {

    class IFrameContext;

    // Thread-safe device-scope GPU execution boundary owning native resources, uploads, and timelines.
    class IRenderBackend {
    public:
        virtual ~IRenderBackend() = default;

        // Identity and capabilities.
        virtual API                        GetAPI() const noexcept                                  = 0;
        virtual const AdapterInfo         &GetAdapterInfo() const noexcept                          = 0;
        virtual const BackendCapabilities &GetCapabilities() const noexcept                         = 0;
        virtual PixelFormatFeatureFlags    GetFormatFeatureFlags(PixelFormat format) const noexcept = 0;

        // Resource lifecycle.
        virtual std::variant<FrameError, BufferHandle> CreateBuffer(const BackendBufferDesc &desc) noexcept = 0;
        virtual FrameOperationResult                   DestroyBuffer(BufferHandle handle) noexcept          = 0;
        virtual FrameOperationResult WriteHostBuffer(BufferHandle handle, uint64_t offset, std::span<const std::byte> data) noexcept = 0;

        virtual std::variant<FrameError, ImageHandle> CreateImage(const BackendImageDesc &desc) noexcept = 0;
        virtual FrameOperationResult                  DestroyImage(ImageHandle handle) noexcept          = 0;

        virtual std::variant<FrameError, SamplerHandle> CreateSampler(const BackendSamplerDesc &desc) noexcept = 0;
        virtual FrameOperationResult                    DestroySampler(SamplerHandle handle) noexcept          = 0;

        virtual std::variant<FrameError, ShaderHandle> CreateShader(const BackendShaderDesc &desc) noexcept = 0;
        virtual FrameOperationResult                   DestroyShader(ShaderHandle handle) noexcept          = 0;

        // Pure-CPU metadata queries; return nullopt/nullptr for invalid or stale handles.
        virtual std::optional<BackendBufferDesc>            GetBufferDesc(BufferHandle handle) const noexcept            = 0;
        virtual std::optional<BackendImageDesc>             GetImageDesc(ImageHandle handle) const noexcept              = 0;
        virtual std::optional<BackendSamplerDesc>           GetSamplerDesc(SamplerHandle handle) const noexcept          = 0;
        virtual std::shared_ptr<const ShaderReflection>     GetShaderReflection(ShaderHandle handle) const noexcept      = 0;
        virtual std::shared_ptr<const ShaderParameterTable> GetShaderParameterTable(ShaderHandle handle) const noexcept  = 0;

        // Surface lifecycle and presentation.
        virtual std::variant<FrameError, SurfaceHandle> CreateSurface(const BackendSurfaceDesc &desc) noexcept                      = 0;
        virtual SurfaceQueryResult                      QuerySurface(SurfaceHandle handle) const noexcept                           = 0;
        virtual SurfaceAcquireResult                    AcquireSurface(SurfaceHandle handle, uint64_t timeoutNs = 1000000) noexcept = 0;
        virtual FrameOperationResult                    AbandonSurface(SurfaceHandle handle, uint64_t acquireSerial) noexcept       = 0;
        virtual FrameOperationResult                    ResizeSurface(SurfaceHandle handle, uint32_t width, uint32_t height) noexcept = 0;
        virtual FrameOperationResult                    DestroySurface(SurfaceHandle handle) noexcept                               = 0;

        // Unified generational bindless registration.
        virtual std::variant<FrameError, BindlessHandle> RegisterBindlessImage(ImageHandle image, BindlessResourceKind kind) noexcept = 0;
        virtual std::variant<FrameError, BindlessHandle>
        RegisterBindlessBuffer(BufferHandle buffer, BindlessResourceKind kind, uint64_t offset = 0, uint64_t range = 0) noexcept = 0;
        virtual std::variant<FrameError, BindlessHandle> RegisterBindlessSampler(SamplerHandle sampler) noexcept                 = 0;
        virtual FrameOperationResult                     UnregisterBindless(BindlessHandle handle) noexcept                      = 0;

        // Frame execution streams.
        virtual std::variant<FrameError, std::unique_ptr<IFrameContext>> CreateFrameContext(const FrameContextInit &init = {}) noexcept = 0;

        // Device-level zero-copy upload ring.
        virtual std::variant<FrameError, UploadStaging> AcquireUploadStaging(uint64_t size, uint64_t alignment = 256) noexcept = 0;
        virtual FrameOperationResult                    ReleaseUploadStaging(uint64_t stagingToken) noexcept                   = 0;
        virtual std::variant<FrameError, SyncPoint>
        SubmitUploads(std::span<const UploadCommand> commands, QueueClass preferredQueue = QueueClass::TRANSFER) noexcept       = 0;
        virtual UploadStatus                        QueryUpload(SyncPoint point) const noexcept                                 = 0;
        virtual TimelineId                          GetUploadTimelineId() const noexcept                                        = 0;
        virtual uint64_t                            AddUploadCompletionListener(std::function<void()> callback)                 = 0;
        virtual void                                RemoveUploadCompletionListener(uint64_t listenerId) noexcept                = 0;

        // Multi-timeline retirement and deferred resource reclamation.
        virtual RetireSet CaptureRetireSet() const noexcept                                    = 0;
        virtual bool      IsRetired(const RetireSet &retireSet) const noexcept                 = 0;
        virtual bool      IsPointCompleted(SyncPoint point) const noexcept                     = 0;
        virtual void      EnqueueRetire(RetireSet retireSet, std::function<void()> releaser)   = 0;
        virtual size_t    ReclaimRetired() noexcept                                            = 0;

        // Device-level runtime switches and teardown sync.
        virtual bool                  SetTransientAliasingMode(TransientAliasingMode mode) noexcept = 0;
        virtual TransientAliasingMode GetTransientAliasingMode() const noexcept                     = 0;
        virtual void                  WaitIdle() noexcept                                           = 0;
    };

} // namespace sky::aurora
