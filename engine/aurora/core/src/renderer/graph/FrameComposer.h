//
// Created on 2026/10/17.
//

#pragma once

#include "BackendHandleOwner.h"
#include "graph/FrameGraphBuilder.h"
#include <algorithm>
#include <array>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/renderer/IRenderFeature.h>
#include <cstring>
#include <list>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace sky::aurora {
    class RenderResourceManager;
    class SerialRetirementQueue;
    std::optional<FrameError>              ValidateFrameShader(const RenderTechniqueData &);
    std::variant<FrameError, ShaderHandle> CreateFrameShader(IRenderBackend &, const RenderTechniqueData &);

    // Tracks feature- and extension-owned persistent shaders/buffers for automatic retirement on unload/shutdown.
    class FeatureResourceTracker final {
    public:
        static uint64_t PackOwner(RenderFeatureId id) noexcept
        {
            return (static_cast<uint64_t>(id.generation) << 32u) | static_cast<uint64_t>(id.index);
        }

        void SetActiveOwner(RenderFeatureId id) noexcept
        {
            activeOwner = PackOwner(id);
        }

        void TrackShader(ShaderHandle handle)
        {
            if (handle.IsValid()) {
                shaderOwners[handle] = activeOwner;
            }
        }

        void TrackBuffer(BufferHandle handle)
        {
            if (handle.IsValid()) {
                bufferOwners[handle] = activeOwner;
            }
        }

        bool UntrackShader(ShaderHandle handle) noexcept
        {
            return shaderOwners.erase(handle) > 0u;
        }

        bool UntrackBuffer(BufferHandle handle) noexcept
        {
            return bufferOwners.erase(handle) > 0u;
        }

        void TakeOwnerResources(RenderFeatureId ownerId, std::vector<ShaderHandle> &outShaders, std::vector<BufferHandle> &outBuffers)
        {
            const uint64_t key = PackOwner(ownerId);
            for (auto it = shaderOwners.begin(); it != shaderOwners.end();) {
                if (it->second == key) {
                    outShaders.push_back(it->first);
                    it = shaderOwners.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto it = bufferOwners.begin(); it != bufferOwners.end();) {
                if (it->second == key) {
                    outBuffers.push_back(it->first);
                    it = bufferOwners.erase(it);
                } else {
                    ++it;
                }
            }
        }

        void TakeAllResources(std::vector<ShaderHandle> &outShaders, std::vector<BufferHandle> &outBuffers)
        {
            outShaders.reserve(outShaders.size() + shaderOwners.size());
            for (const auto &[handle, owner] : shaderOwners) {
                outShaders.push_back(handle);
            }
            shaderOwners.clear();
            outBuffers.reserve(outBuffers.size() + bufferOwners.size());
            for (const auto &[handle, owner] : bufferOwners) {
                outBuffers.push_back(handle);
            }
            bufferOwners.clear();
        }

    private:
        uint64_t                                                                       activeOwner = 0u;
        std::unordered_map<ShaderHandle, uint64_t, BackendHandleHash<ShaderHandleTag>> shaderOwners;
        std::unordered_map<BufferHandle, uint64_t, BackendHandleHash<BufferHandleTag>> bufferOwners;
    };

    struct PendingImageStatistics {
        FrameImageStatistics        statistics;
        BufferHandle                buffer;
        uint64_t                    bytes      = 0;
        uint64_t                    readbackId = 0;
        std::shared_ptr<const void> owner;
    };

    class FrameSamplerCache {
    public:
        FrameSamplerCache() = default;
        ~FrameSamplerCache()
        {
            Clear();
        }
        FrameSamplerCache(const FrameSamplerCache &)            = delete;
        FrameSamplerCache &operator=(const FrameSamplerCache &) = delete;

        std::variant<FrameError, SamplerHandle> Acquire(IRenderBackend &backend, const Sampler::Descriptor &desc);
        void                                    Clear() noexcept;

    private:
        struct Key {
            Filter    magFilter         = Filter::LINEAR;
            Filter    minFilter         = Filter::LINEAR;
            MipFilter mipmapMode        = MipFilter::LINEAR;
            WrapMode  addressModeU      = WrapMode::REPEAT;
            WrapMode  addressModeV      = WrapMode::REPEAT;
            WrapMode  addressModeW      = WrapMode::REPEAT;
            uint32_t  minLodBits        = 0;
            uint32_t  maxLodBits        = 0;
            uint32_t  maxAnisotropyBits = 0;
            bool      anisotropyEnable  = false;
            bool      operator<(const Key &other) const noexcept;
        };
        using LruList = std::list<std::pair<Key, SamplerHandle>>;
        IRenderBackend                      *owner = nullptr;
        uint32_t                             epoch = 0;
        LruList                              lru;
        std::map<Key, LruList::iterator>     entries;
    };

    class FrameComposer final : public FrameGraphBuildContext {
    public:
        FrameComposer(IRenderBackend                        &backend,
                      FrameGraphBuilder                     &builder,
                      const FrameBuildInputs                &inputs,
                      FrameSamplerCache                     *samplers          = nullptr,
                      std::shared_ptr<BackendLifetimeAnchor> anchor            = nullptr,
                      RenderResourceManager                 *resourceManager   = nullptr,
                      FeatureResourceTracker                *featureResources  = nullptr,
                      SerialRetirementQueue                 *retirementQueue   = nullptr,
                      uint64_t                               retireAfterSerial = 0u,
                      bool                                   frameInFlight     = false);
        void                                        SetResourceManager(RenderResourceManager *manager) noexcept
        {
            resources = manager;
        }
        void                                        SetActiveFeatureOwner(RenderFeatureId ownerId) noexcept
        {
            if (featureResources != nullptr) {
                featureResources->SetActiveOwner(ownerId);
            }
        }
        void                                        AddImage(RenderResourceKey, GraphImageHandle);
        std::optional<GraphImageHandle>             ResolveImage(const RenderResourceKey &) const override;
        void                                        AddOutput(FrameRenderTarget, bool sampleable);
        const FrameBuildInputs                     &GetInputs() const override;
        BackendCapabilities                         GetBackendCapabilities() const noexcept override;
        std::optional<Image::Descriptor>            GetImageDescriptor(GraphImageHandle) const noexcept override;
        bool                                        IsTransientImage(GraphImageHandle) const noexcept override;
        std::optional<FrameRenderTarget>            GetOutput(ViewportId) const override;
        std::optional<GraphImageHandle>             ResolveViewOutput(ViewOutputRef) const override;
        std::variant<FrameError, ShaderHandle>      CreateShader(const RenderTechniqueData &) override;
        FrameOperationResult                        DestroyShader(ShaderHandle) override;
        std::shared_ptr<const ShaderReflection>     GetShaderReflection(ShaderHandle) const noexcept override;
        std::shared_ptr<const ShaderParameterTable> GetShaderParameterTable(ShaderHandle) const noexcept override;
        std::variant<FrameError, SamplerHandle>     CreateSampler(const Sampler::Descriptor &) override;
        std::optional<BackendSamplerDesc>           GetSamplerDesc(SamplerHandle) const noexcept override;
        std::variant<FrameError, RasterBufferRange> Upload(std::span<const std::byte>, BufferUsageFlags, uint64_t alignment = 0) override;
        std::variant<FrameError, RasterUniformBinding>
        WriteUniform(uint32_t, uint32_t, std::span<const std::byte>, ShaderResourceType = ShaderResourceType::UNIFORM_BUFFER) override;
        std::variant<FrameError, FrameBindingGroupUse>
        MaterializeParameters(ShaderHandle, uint32_t, const ShaderParameterTransactionState &, RasterBindingDraft) override;
        std::variant<FrameError, FrameBindingGroupUse> InternBindingGroup(ShaderHandle, uint32_t, RasterBindingDraft) override;
        uint64_t                                       GetGraphId() const noexcept override;
        uint32_t                                       GetDeviceEpoch() const noexcept override;
        std::optional<uint16_t>                        ResolveMeshVertexMask(MeshResHandle, bool instanced = false) const noexcept override;
        std::variant<FrameError, ResolvedMaterialBinding>
        ResolveMaterialBinding(MaterialInstanceResHandle, Name tag, uint16_t vertexMask, bool skinned, const ShaderVariant *pipelineValues = nullptr) override;
        std::variant<FrameError, ResolvedMeshDraw>
        ResolveMeshDraw(MeshResHandle, uint32_t lodIndex, uint32_t subMeshIndex, ShaderHandle shader, uint32_t instanceCount = 1u) override;
        std::variant<FrameError, GraphBufferHandle>    CreateBuffer(const Buffer::Descriptor &) override;
        std::variant<FrameError, GraphBufferHandle>    ImportBuffer(BufferHandle, CopyBufferState, CopyBufferState, bool) override;
        std::variant<FrameError, GraphImageHandle>     CreateImage(const Image::Descriptor &) override;
        std::variant<FrameError, FramePersistentImage> CreatePersistentImage(const Image::Descriptor &) override;
        std::variant<FrameError, FrameImportedImage>
        ImportPersistentImage(const FramePersistentImage &, ImageLayout finalLayout = ImageLayout::SHADER_READ_ONLY) override;
        FrameOperationResult                           Copy(BufferCopyPass) override;
        FrameOperationResult                           Copy(BufferImageCopyPass) override;
        FrameOperationResult                           Raster(FrameRasterPass) override;
        FrameOperationResult                           Compute(FrameComputePass) override;
        FrameOperationResult                           Custom(FrameCustomPass) override;
        FrameOperationResult                           ClearImage(ClearImagePass) override;
        FrameOperationResult                           Export(GraphBufferExport) override;
        FrameOperationResult                           Export(GraphImageHandle) override;
        FrameOperationResult                           CollectImageStatistics(FrameImageStatisticsRequest) override;
        struct UploadTelemetry {
            uint32_t pages      = 0;
            uint32_t copyPasses = 0;
            uint64_t bytes      = 0;
        };
        std::vector<PendingImageStatistics>            TakeImageStatistics();
        UploadTelemetry                                GetUploadTelemetry() const noexcept
        {
            return {uploadPagesCount, uploadCopyCount, uploadBytesTotal};
        }

    private:
        std::optional<FrameError>                   RegisterShaderMeta(ShaderHandle handle);
        std::optional<FrameError>                   RegisterSamplerMeta(SamplerHandle handle);
        std::optional<FrameError>                   RegisterGroupsMeta(const FrameBindingGroups &groups);
        std::variant<FrameError, GraphBufferHandle> ImportCachedBuffer(BufferHandle handle, CopyBufferState initial, CopyBufferState final);
        std::variant<FrameError, GraphImageHandle>  ImportCachedSampledImage(ImageHandle handle, const Image::Descriptor &desc) const;
        struct UniformUploadView {
            uint32_t                   set = 0, binding = 0;
            ShaderResourceType         type = ShaderResourceType::UNIFORM_BUFFER;
            std::span<const std::byte> bytes;
            uint64_t                   hash = 0;
            static uint64_t            ComputeHash(uint32_t set, uint32_t binding, ShaderResourceType type, std::span<const std::byte> bytes) noexcept
            {
                uint64_t h = 14695981039346656037ull;
                h          = (h ^ ((uint64_t(set) << 32) | (uint64_t(binding) << 8) | uint64_t(type))) * 1099511628211ull;
                h          = (h ^ bytes.size()) * 1099511628211ull;
                const uint8_t *p = reinterpret_cast<const uint8_t *>(bytes.data());
                size_t         i = 0;
                for (; i + 8 <= bytes.size(); i += 8) {
                    uint64_t word = 0;
                    std::memcpy(&word, p + i, 8);
                    h = (h ^ word) * 1099511628211ull;
                }
                for (; i < bytes.size(); ++i)
                    h = (h ^ p[i]) * 1099511628211ull;
                return h;
            }
            UniformUploadView View() const noexcept
            {
                return *this;
            }
        };
        struct UniformUploadKey {
            static constexpr size_t                kInlineCapacity = 64;
            uint32_t                               set             = 0;
            uint32_t                               binding         = 0;
            ShaderResourceType                     type            = ShaderResourceType::UNIFORM_BUFFER;
            uint64_t                               hash            = 0;
            uint32_t                               inlineSize      = 0;
            std::array<std::byte, kInlineCapacity> inlineBytes{};
            std::vector<std::byte>                 heapBytes;

            UniformUploadKey(uint32_t s, uint32_t b, ShaderResourceType t, std::span<const std::byte> src, uint64_t h)
                : set(s), binding(b), type(t), hash(h)
            {
                if (src.size() <= kInlineCapacity) {
                    inlineSize = static_cast<uint32_t>(src.size());
                    if (!src.empty())
                        std::memcpy(inlineBytes.data(), src.data(), src.size());
                } else {
                    heapBytes.assign(src.begin(), src.end());
                }
            }
            UniformUploadView View() const noexcept
            {
                const std::span<const std::byte> span =
                    heapBytes.empty() ? std::span<const std::byte>(inlineBytes.data(), inlineSize) : std::span<const std::byte>(heapBytes);
                return {set, binding, type, span, hash};
            }
        };
        struct UniformUploadHash {
            using is_transparent = void;
            template <class T>
            size_t operator()(const T &v) const noexcept
            {
                return static_cast<size_t>(v.View().hash);
            }
        };
        struct UniformUploadEqual {
            using is_transparent = void;
            template <class A, class B>
            bool operator()(const A &left, const B &right) const noexcept
            {
                const auto a = left.View(), b = right.View();
                if (a.hash != b.hash || a.set != b.set || a.binding != b.binding || a.type != b.type || a.bytes.size() != b.bytes.size())
                    return false;
                return a.bytes.empty() || std::memcmp(a.bytes.data(), b.bytes.data(), a.bytes.size()) == 0;
            }
        };
        struct Output {
            FrameRenderTarget target;
            bool              sampleable = false;
        };
        struct RenderResourceKeyHash {
            size_t operator()(const RenderResourceKey &key) const noexcept
            {
                uint64_t h = key.product.word[0] ^ (key.product.word[1] * 0x9e3779b97f4a7c15ull);
                h ^= key.revision + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
                h ^= key.usageVariant + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
                h ^= key.deviceEpoch + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
                return static_cast<size_t>(h);
            }
        };
        struct UploadPage {
            GraphBufferHandle gpuBuffer;
            GraphBufferHandle stagingBuffer;
            BufferHandle      stagingHandle;
            uint64_t          capacity       = 0;
            uint64_t          gpuOffset      = 0;
            uint64_t          lastStagingEnd = 0;
        };
        IRenderBackend                                                                  &backend;
        FrameGraphBuilder                                                               &builder;
        const FrameBuildInputs                                                          &inputs;
        FrameSamplerCache                                                               *externalSamplers = nullptr;
        FrameSamplerCache                                                                localSamplers;
        std::shared_ptr<BackendLifetimeAnchor>                                           anchor;
        std::vector<Output>                                                              outputs;
        std::unordered_map<RenderResourceKey, GraphImageHandle, RenderResourceKeyHash>   images;
        std::map<std::tuple<Uuid, uint64_t, uint64_t>, std::pair<uint64_t, GraphImageHandle>> latestImages;
        std::optional<UploadPage> activeUploadPage;
        RenderResourceManager    *resources          = nullptr;
        FeatureResourceTracker   *featureResources   = nullptr;
        SerialRetirementQueue    *retirementQueue    = nullptr;
        uint64_t                  retireAfterSerial  = 0u;
        bool                      frameInFlight      = false;
        mutable std::unordered_map<BufferHandle, GraphBufferHandle, BackendHandleHash<BufferHandleTag>> importedBuffers;
        mutable std::unordered_map<ImageHandle, GraphImageHandle, BackendHandleHash<ImageHandleTag>>    importedImages;
        struct InternedGroupHash {
            size_t operator()(const std::shared_ptr<const FrameBindingGroup> &g) const noexcept
            {
                return FrameBindingGroupHash{}(g.get());
            }
        };
        struct InternedGroupEqual {
            bool operator()(const std::shared_ptr<const FrameBindingGroup> &a, const std::shared_ptr<const FrameBindingGroup> &b) const noexcept
            {
                return FrameBindingGroupEqual{}(a.get(), b.get());
            }
        };
        std::unordered_map<std::shared_ptr<const FrameBindingGroup>,
                           std::shared_ptr<const FrameBindingGroup>,
                           InternedGroupHash,
                           InternedGroupEqual>
            internedGroups;
        std::unordered_map<UniformUploadKey, RasterUniformBinding, UniformUploadHash, UniformUploadEqual> uniformUploads;
        BufferHandle                                                                                      lastUniformBuffer;
        GraphBufferHandle                                                                                 lastUniformBufferHandle{};
        std::vector<PendingImageStatistics>                                                               imageStatistics;
        uint64_t                                                                                          statisticsBytes  = 0;
        uint32_t                                                                                          uploadPagesCount = 0;
        uint32_t                                                                                          uploadCopyCount  = 0;
        uint64_t                                                                                          uploadBytesTotal = 0;
    };
} // namespace sky::aurora
