#pragma once

#include <aurora/backend/BindlessTypes.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rhi/Core.h>
#include <aurora/rhi/Image.h>
#include <aurora/rhi/Shader.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/rhi/ShaderParameters.h>
#include <aurora/rhi/ShaderReflection.h>
#include <aurora/rhi/SwapChain.h>

#include <array>
#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sky::aurora {

    // Generational and epoch-qualified value handle owned by an IRenderBackend instance.
    template <class Tag>
    struct BackendHandle {
        uint32_t index      = UINT32_MAX;
        uint32_t generation = 0;
        uint32_t epoch      = 0;

        constexpr bool IsValid() const noexcept
        {
            return index != UINT32_MAX && generation != 0 && epoch != 0;
        }

        bool operator==(const BackendHandle &) const  = default;
        auto operator<=>(const BackendHandle &) const = default;
    };

    template <class Tag>
    struct BackendHandleHash {
        size_t operator()(const BackendHandle<Tag> &h) const noexcept
        {
            uint64_t hash = 14695981039346656037ull;
            hash          = (hash ^ ((static_cast<uint64_t>(h.generation) << 32u) | h.index)) * 1099511628211ull;
            hash          = (hash ^ h.epoch) * 1099511628211ull;
            return static_cast<size_t>(hash);
        }
    };

    struct BufferHandleTag {};
    struct ImageHandleTag {};
    struct SamplerHandleTag {};
    struct ShaderHandleTag {};
    struct SurfaceHandleTag {};

    using BufferHandle  = BackendHandle<BufferHandleTag>;
    using ImageHandle   = BackendHandle<ImageHandleTag>;
    using SamplerHandle = BackendHandle<SamplerHandleTag>;
    using ShaderHandle  = BackendHandle<ShaderHandleTag>;
    using SurfaceHandle = BackendHandle<SurfaceHandleTag>;

    struct BackendUploadSlice {
        BufferHandle buffer;
        uint8_t     *cpuPtr = nullptr;
        uint64_t     offset = 0;
        uint64_t     size   = 0;
        uint64_t     pageId = 0;
    };

    enum class AdapterType : uint8_t {
        UNKNOWN = 0,
        DISCRETE,
        INTEGRATED,
        VIRTUAL,
        SOFTWARE,
        END,
    };

    struct AdapterInfo {
        uint32_t    index                = 0;
        uint32_t    vendorId             = 0;
        uint32_t    deviceId             = 0;
        AdapterType type                 = AdapterType::UNKNOWN;
        uint64_t    dedicatedVideoMemory = 0;
        std::string name;
    };

    enum class QueueClass : uint8_t {
        GRAPHICS = 0,
        ASYNC_COMPUTE,
        TRANSFER,
        END,
    };

    struct BackendCapabilities {
        uint32_t           maxThreads                        = 1;
        uint32_t           minUniformBufferOffsetAlignment   = 256;
        uint32_t           minStorageBufferOffsetAlignment   = 4;
        uint32_t           maxPushConstantBytes              = 128;
        uint32_t           maxTileColorBytesPerPixel         = 0;
        uint32_t           maxBindlessResources              = 0;
        uint32_t           maxBindlessSamplers               = 0;
        BindlessCapability bindless                          = BindlessCapability::NONE;
        bool               anisotropyEnable                  = false;
        bool               isUMA                             = false;
        bool               supportsTransientHeapAliasing     = false;
        bool               supportsMemoryless                = false;
        bool               supportsTileLocalRead             = false;
        bool               supportsDepthTileLocalRead        = false;
        bool               tileLocalReadRequiresAlignedSlots = false;
        bool               supportsAsyncCompute              = false;
        bool               supportsTransferQueue             = false;
        bool               supportsRayTracing                = false;
        bool               supportsMeshShaders               = false;
    };

    struct BackendBufferDesc {
        uint64_t         size      = 0;
        BufferUsageFlags usage;
        MemoryType       memory    = MemoryType::GPU_ONLY;
        const char      *debugName = nullptr;
    };

    struct BackendImageDesc {
        ImageType           imageType   = ImageType::IMAGE_2D;
        PixelFormat         format      = PixelFormat::UNDEFINED;
        Extent3D            extent{1, 1, 1};
        uint32_t            mipLevels   = 1;
        uint32_t            arrayLayers = 1;
        SampleCount         samples     = SampleCount::X1;
        ImageUsageFlags     usage;
        ImageViewUsageFlags viewUsage;
        MemoryType          memory      = MemoryType::GPU_ONLY;
        const char         *debugName   = nullptr;
    };

    struct BackendSamplerDesc {
        Filter    magFilter        = Filter::LINEAR;
        Filter    minFilter        = Filter::LINEAR;
        MipFilter mipmapMode       = MipFilter::LINEAR;
        WrapMode  addressModeU     = WrapMode::REPEAT;
        WrapMode  addressModeV     = WrapMode::REPEAT;
        WrapMode  addressModeW     = WrapMode::REPEAT;
        float     minLod           = 0.f;
        float     maxLod           = 1000.f;
        float     maxAnisotropy    = 1.f;
        bool      anisotropyEnable = false;

        bool operator==(const BackendSamplerDesc &) const = default;
    };

    struct BackendShaderDesc {
        std::vector<ShaderStageArtifactPtr> stages;
        ShaderReflection                    reflection;
        std::optional<ShaderSpecialization> specialization;
        std::vector<ShaderBindingPolicy>    bindingPolicies;
        std::vector<ShaderParameterAlias>   parameterAliases;
        const char                         *debugName = nullptr;
    };

    struct BackendSurfaceDesc {
        void       *windowHandle    = nullptr;
        uint32_t    width           = 0;
        uint32_t    height          = 0;
        PixelFormat preferredFormat = PixelFormat::BGRA8_UNORM;
        uint32_t    imageCount      = 3;
        bool        vsync           = true;
    };

    struct AcquiredSurfaceImage {
        uint64_t          acquireSerial = 0;
        ImageHandle       image;
        Image::Descriptor descriptor;
        Extent2D          extent{};
        PixelFormat       format    = PixelFormat::UNDEFINED;
        SurfaceTransform  transform = SurfaceTransform::IDENTITY;
        uint64_t          revision  = 0;
    };

    struct SurfaceAcquireResult : PresentationResult {
        AcquiredSurfaceImage acquired;
    };

    struct SurfacePresentItem {
        SurfaceHandle surface;
        uint64_t      acquireSerial = 0;
    };

    struct RenderBackendInit {
        uint32_t              inflightFrames           = 2;
        uint32_t              maxRecordingsPerSlot     = 256;
        uint32_t              resourceDescriptors      = 1024;
        uint32_t              samplerDescriptors       = 128;
        uint32_t              descriptorSets           = 256;
        uint32_t              renderTargets            = 256;
        uint64_t              uploadPageBytes          = 4ull * 1024 * 1024;
        uint64_t              maxUploadBytes           = 128ull * 1024 * 1024;
        uint32_t              trackedResources         = 2048;
        uint32_t              trackedImageSubresources = MAX_FRAME_IMAGE_SUBRESOURCES;
        bool                  gpuProfiling             = false;
        TransientAliasingMode transientAliasingMode    = TransientAliasingMode::HEAP;
    };

    struct TrackedBufferStateSnapshot {
        CopyBufferState accepted        = CopyBufferState::COMMON;
        CopyBufferState completed       = CopyBufferState::COMMON;
        uint64_t        acceptedSerial  = 0;
        uint64_t        completedSerial = 0;
    };

    struct TrackedImageStateSnapshot {
        ImageBoundaryState   accepted;
        ImageBoundaryState   completed;
        ImageContentSnapshot acceptedContents;
        ImageContentSnapshot completedContents;
        uint64_t             acceptedSerial  = 0;
        uint64_t             completedSerial = 0;
    };

    constexpr uint32_t BACKEND_MAX_PUSH_CONSTANT_BYTES = 128;

    struct PushConstantData {
        std::array<uint8_t, BACKEND_MAX_PUSH_CONSTANT_BYTES> bytes{};
        uint32_t                                             size = 0;
        ShaderStageFlags                                     stages;

        bool operator==(const PushConstantData &) const = default;
    };

    enum class ReadbackKind : uint8_t {
        BUFFER = 0,
        IMAGE,
        END,
    };

    struct ReadbackRequest {
        uint64_t      requestId = 0;
        ReadbackKind  kind      = ReadbackKind::BUFFER;
        BufferHandle  buffer;
        ImageHandle   image;
        uint64_t      offset = 0;
        uint64_t      size   = 0;
        ImageSubRange subRange{};
        Extent3D      extent{};
    };

    struct CompletedReadback {
        uint64_t             requestId       = 0;
        uint64_t             completedSerial = 0;
        bool                 succeeded       = true;
        FrameError           error;
        std::vector<uint8_t> payload;
    };

    struct BufferUploadSpan {
        BufferHandle         destination;
        uint64_t             dstOffset = 0;
        std::vector<uint8_t> data;
    };

    struct ImageUploadSpan {
        ImageHandle          destination;
        uint32_t             mipLevel         = 0;
        uint32_t             arrayLayer       = 0;
        Offset3D             imageOffset{};
        Extent3D             imageExtent{};
        uint32_t             rowPitch         = 0;
        std::vector<uint8_t> data;
        bool                 preserveContents = false;
    };

    struct StreamingUploadBatch {
        std::vector<BufferUploadSpan> buffers;
        std::vector<ImageUploadSpan>  images;
        QueueClass                    queue = QueueClass::TRANSFER;
    };

} // namespace sky::aurora
