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
#include <core/template/SmallVector.h>

#include <array>
#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sky::aurora {

    // Generational value handle owned by an IRenderBackend instance.
    template <class Tag>
    struct BackendHandle {
        uint32_t index      = UINT32_MAX;
        uint32_t generation = 0;

        constexpr bool IsValid() const noexcept
        {
            return index != UINT32_MAX && generation != 0;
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

    using TimelineId                             = uint16_t;
    constexpr TimelineId INVALID_TIMELINE_ID     = UINT16_MAX;

    struct SyncPoint {
        TimelineId timeline = INVALID_TIMELINE_ID;
        uint64_t   value    = 0;

        constexpr bool IsValid() const noexcept
        {
            return timeline != INVALID_TIMELINE_ID && value != 0;
        }

        bool operator==(const SyncPoint &) const = default;
    };

    struct RetireSet {
        SmallVector<SyncPoint, 4> points;

        RetireSet()                                = default;
        RetireSet(RetireSet &&) noexcept           = default;
        RetireSet &operator=(RetireSet &&) noexcept = default;
        RetireSet(const RetireSet &other)
        {
            points.reserve(other.points.size());
            for (const auto &point : other.points) {
                points.push_back(point);
            }
        }
        RetireSet &operator=(const RetireSet &other)
        {
            if (this != &other) {
                points.clear();
                points.reserve(other.points.size());
                for (const auto &point : other.points) {
                    points.push_back(point);
                }
            }
            return *this;
        }

        bool Empty() const noexcept
        {
            return points.empty();
        }
    };

    struct ResourceLastUse {
        SmallVector<SyncPoint, 4> points;

        ResourceLastUse()                                      = default;
        ResourceLastUse(ResourceLastUse &&) noexcept           = default;
        ResourceLastUse &operator=(ResourceLastUse &&) noexcept = default;
        ResourceLastUse(const ResourceLastUse &other)
        {
            points.reserve(other.points.size());
            for (const auto &point : other.points) {
                points.push_back(point);
            }
        }
        ResourceLastUse &operator=(const ResourceLastUse &other)
        {
            if (this != &other) {
                points.clear();
                points.reserve(other.points.size());
                for (const auto &point : other.points) {
                    points.push_back(point);
                }
            }
            return *this;
        }

        void Record(TimelineId timeline, uint64_t value) noexcept
        {
            if (timeline == INVALID_TIMELINE_ID || value == 0) {
                return;
            }
            for (auto &point : points) {
                if (point.timeline == timeline) {
                    if (value > point.value) {
                        point.value = value;
                    }
                    return;
                }
            }
            points.push_back(SyncPoint{timeline, value});
        }

        bool Empty() const noexcept
        {
            return points.empty();
        }

        void Clear() noexcept
        {
            points.clear();
        }

        RetireSet ToRetireSet() const
        {
            RetireSet result;
            result.points.reserve(points.size());
            for (const auto &point : points) {
                result.points.push_back(point);
            }
            return result;
        }
    };

    enum class UploadStatus : uint8_t {
        PENDING = 0,
        COMPLETE,
        FAILED,
        END,
    };

    constexpr bool IsValidUploadStatus(UploadStatus status) noexcept
    {
        return status < UploadStatus::END;
    }

    enum class UploadQueuePolicy : uint8_t {
        AUTO = 0,
        PREFER_COPY,
        FORCE_GRAPHICS,
        END,
    };

    constexpr bool IsValidUploadQueuePolicy(UploadQueuePolicy policy) noexcept
    {
        return policy < UploadQueuePolicy::END;
    }

    enum class DepthResolveModeFlagBit : uint8_t {
        NONE        = 0,
        SAMPLE_ZERO = 1u << 0,
        MINIMUM     = 1u << 1,
        MAXIMUM     = 1u << 2,
    };

    struct UploadStaging {
        uint64_t token     = 0;
        uint8_t *cpuPtr    = nullptr;
        uint64_t size      = 0;
        uint64_t alignment = 1;

        constexpr bool IsValid() const noexcept
        {
            return token != 0 && cpuPtr != nullptr && size != 0;
        }
    };

    enum class UploadCommandKind : uint8_t {
        BUFFER = 0,
        IMAGE,
        END,
    };

    constexpr bool IsValidUploadCommandKind(UploadCommandKind kind) noexcept
    {
        return kind < UploadCommandKind::END;
    }

    struct UploadCommand {
        UploadCommandKind kind             = UploadCommandKind::BUFFER;
        uint64_t          stagingToken     = 0;
        uint64_t          stagingOffset    = 0;
        uint64_t          byteSize         = 0;
        BufferHandle      dstBuffer;
        uint64_t          dstOffset        = 0;
        ImageHandle       dstImage;
        uint32_t          mipLevel         = 0;
        uint32_t          arrayLayer       = 0;
        Offset3D          imageOffset{};
        Extent3D          imageExtent{};
        uint32_t          rowPitch         = 0;
        bool              preserveContents = false;
    };

    struct FrameContextInit {
        uint32_t inflightFrames               = 2;
        uint32_t maxRecordingsPerSlot         = 256;
        uint32_t transientResourceDescriptors = 1024;
        uint32_t transientSamplerDescriptors  = 128;
        uint32_t descriptorSets               = 256;
        uint32_t renderTargets                = 256;
        uint64_t uploadRingBytes              = 8ull * 1024 * 1024;
        uint64_t maxUploadBytes               = 128ull * 1024 * 1024;
        uint64_t readbackRingBytes            = 4ull * 1024 * 1024;
        uint32_t trackedResources             = 2048;
        uint32_t trackedImageSubresources     = MAX_FRAME_IMAGE_SUBRESOURCES;
        bool     gpuProfiling                 = false;
    };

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
        bool               supportsDepthStencilResolve       = false;
        uint8_t            supportedDepthResolveModeMask     = 0;
        bool               supportsResidencySet              = false;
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
        bool                  gpuProfiling                      = false;
        TransientAliasingMode transientAliasingMode             = TransientAliasingMode::HEAP;
        uint32_t              maxFrameContexts                  = 4;
        UploadQueuePolicy     uploadQueuePolicy                 = UploadQueuePolicy::AUTO;
        uint64_t              deviceUploadRingBytes             = 16ull * 1024 * 1024;
        uint32_t              persistentBindingGroupDescriptors = 8192;
        uint32_t              persistentSamplerTableDescriptors = 512;
        bool                  forceDisableBindless              = false;
        bool                  forceDisableDepthStencilResolve   = false;
        bool                  forceDisableResidencySet          = false;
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

} // namespace sky::aurora
