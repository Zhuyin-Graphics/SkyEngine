#pragma once

#include <aurora/backend/BackendTypes.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace sky {
    class ThreadPool;
}

namespace sky::aurora {

    class FrozenFrameGraph;

    // Graph-driven hardware execution boundary; owns native GPU lifecycles and serial retirement.
    class IRenderBackend {
    public:
        virtual ~IRenderBackend() = default;

        // Identity and capabilities.
        virtual API                        GetAPI() const noexcept                                  = 0;
        virtual const AdapterInfo         &GetAdapterInfo() const noexcept                          = 0;
        virtual const BackendCapabilities &GetCapabilities() const noexcept                         = 0;
        virtual uint32_t                   GetDeviceEpoch() const noexcept                          = 0;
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

        // Pure-CPU metadata queries; return nullopt/nullptr for invalid, stale, or foreign-epoch handles.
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

        // Persistent resource boundary state tracking.
        virtual FrameOperationResult                                 TrackBuffer(BufferHandle handle, CopyBufferState initial) noexcept    = 0;
        virtual FrameOperationResult                                 TrackImage(ImageHandle handle, ImageBoundaryState initial) noexcept   = 0;
        virtual std::variant<FrameError, TrackedBufferStateSnapshot> GetBufferState(BufferHandle handle) const noexcept                    = 0;
        virtual std::variant<FrameError, TrackedImageStateSnapshot>  GetImageState(ImageHandle handle) const noexcept                      = 0;
        virtual FrameOperationResult                                 UntrackBuffer(BufferHandle handle) noexcept                           = 0;
        virtual FrameOperationResult                                 UntrackImage(ImageHandle handle) noexcept                             = 0;

        // Generational N-slot frame lifecycle and paged upload arena.
        virtual BeginBackendSlotResult                       BeginFrameSlot() noexcept                                                    = 0;
        virtual std::variant<FrameError, BackendUploadSlice> AllocateFrameUpload(BackendFrameSlot slot, uint64_t size, uint64_t alignment = 256) noexcept = 0;
        virtual FrameOperationResult                         DiscardFrameSlot(BackendFrameSlot slot) noexcept                             = 0;

        // Split compile / parallel encode / submit and convenience execution.
        virtual FrameCompileResult   CompileFrame(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph) noexcept = 0;
        virtual FrameDispatchResult  DispatchEncode(std::unique_ptr<BackendCompiledFrame> &compiled, ThreadPool *framePool = nullptr) noexcept = 0;
        virtual FrameCollectResult   TryCollectEncode(const EncodingTicket &ticket) noexcept                                     = 0;
        virtual FrameOperationResult CancelEncode(const EncodingTicket &ticket) noexcept                                         = 0;
        virtual FrameSubmitResult    SubmitFrame(std::unique_ptr<RecordedFrame>         &recorded,
                                                 std::span<const SurfacePresentItem>     presents  = {},
                                                 std::span<const ReadbackRequest>        readbacks = {}) noexcept                = 0;
        virtual std::variant<FrameError, uint64_t>
        ExecuteFrame(const std::shared_ptr<const FrozenFrameGraph> &graph, std::span<const ReadbackRequest> readbacks = {}) noexcept = 0;

        // Async uploads, completion polling, wakeup, and runtime switches.
        virtual std::variant<FrameError, uint64_t> SubmitUploadBatch(const StreamingUploadBatch &batch) noexcept = 0;
        virtual size_t                             PollCompletedFrames(std::span<FrameCompletion> destination) noexcept = 0;
        virtual uint64_t                           PollCompletedSerial() const noexcept                          = 0;
        virtual std::vector<CompletedReadback>     ConsumeCompletedReadbacks() noexcept                          = 0;
        virtual void                               SetWakeupCallback(std::function<void()> callback)             = 0;
        virtual bool                               SetGpuProfilingEnabled(bool enabled) noexcept                 = 0;
        virtual bool                               IsGpuProfilingEnabled() const noexcept                        = 0;
        virtual bool                               SetTransientAliasingMode(TransientAliasingMode mode) noexcept = 0;
        virtual TransientAliasingMode              GetTransientAliasingMode() const noexcept                     = 0;
        virtual void                               WaitIdle() noexcept                                           = 0;
    };

} // namespace sky::aurora
