#pragma once

#include <aurora/backend/BackendTypes.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <variant>
#include <vector>

namespace sky::aurora {

    class FrozenFrameGraph;

    // Graph-driven hardware execution boundary; owns native GPU lifecycles and serial retirement.
    class IRenderBackend {
    public:
        virtual ~IRenderBackend() = default;

        virtual API                     GetAPI() const noexcept                                    = 0;
        virtual const AdapterInfo      &GetAdapterInfo() const noexcept                            = 0;
        virtual const BackendCapabilities &GetCapabilities() const noexcept                        = 0;
        virtual uint32_t                GetDeviceEpoch() const noexcept                            = 0;
        virtual PixelFormatFeatureFlags GetFormatFeatureFlags(PixelFormat format) const noexcept   = 0;

        virtual std::variant<FrameError, BufferHandle>  CreateBuffer(const BackendBufferDesc &desc) noexcept   = 0;
        virtual FrameOperationResult                    DestroyBuffer(BufferHandle handle) noexcept            = 0;

        virtual std::variant<FrameError, ImageHandle>   CreateImage(const BackendImageDesc &desc) noexcept     = 0;
        virtual FrameOperationResult                    DestroyImage(ImageHandle handle) noexcept              = 0;

        virtual std::variant<FrameError, SamplerHandle> CreateSampler(const BackendSamplerDesc &desc) noexcept = 0;
        virtual FrameOperationResult                    DestroySampler(SamplerHandle handle) noexcept          = 0;

        virtual std::variant<FrameError, ShaderHandle>  CreateShader(const BackendShaderDesc &desc) noexcept   = 0;
        virtual FrameOperationResult                    DestroyShader(ShaderHandle handle) noexcept            = 0;

        virtual std::variant<FrameError, SurfaceHandle> CreateSurface(const BackendSurfaceDesc &desc) noexcept = 0;
        virtual FrameOperationResult                    ResizeSurface(SurfaceHandle handle, uint32_t width, uint32_t height) noexcept = 0;
        virtual FrameOperationResult                    DestroySurface(SurfaceHandle handle) noexcept          = 0;

        virtual std::variant<FrameError, BindlessHandle> RegisterBindlessImage(ImageHandle image, BindlessResourceKind kind) noexcept  = 0;
        virtual std::variant<FrameError, BindlessHandle> RegisterBindlessBuffer(BufferHandle buffer, BindlessResourceKind kind) noexcept = 0;
        virtual std::variant<FrameError, BindlessHandle> RegisterBindlessSampler(SamplerHandle sampler) noexcept                         = 0;
        virtual FrameOperationResult                     UnregisterBindless(BindlessHandle handle) noexcept                              = 0;

        virtual std::variant<FrameError, uint64_t> SubmitUploadBatch(const StreamingUploadBatch &batch) noexcept = 0;

        virtual std::variant<FrameError, uint64_t>
        ExecuteFrame(const std::shared_ptr<const FrozenFrameGraph> &graph, std::span<const ReadbackRequest> readbacks = {}) noexcept = 0;

        virtual uint64_t                       PollCompletedSerial() const noexcept                  = 0;
        virtual std::vector<CompletedReadback> ConsumeCompletedReadbacks() noexcept                  = 0;
        virtual void                           SetWakeupCallback(std::function<void()> callback)     = 0;
        virtual void                           WaitIdle() noexcept                                   = 0;
    };

} // namespace sky::aurora
