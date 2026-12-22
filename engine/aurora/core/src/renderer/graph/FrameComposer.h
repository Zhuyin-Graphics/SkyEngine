//
// Created on 2026/10/17.
//

#pragma once

#include "graph/FrameGraphBuilder.h"
#include "graph/PreparedRaster.h"
#include <algorithm>
#include <array>
#include <aurora/renderer/IRenderFeature.h>
#include <cstring>
#include <list>
#include <optional>
#include <tuple>
#include <unordered_map>

namespace sky::aurora {
    class Device;
    class DeviceFrameContext;
    std::optional<FrameError>           ValidateFrameShader(const RenderTechniqueData &);
    std::variant<FrameError, ShaderPtr> CreateFrameShader(Device &, const RenderTechniqueData &);
    struct PendingImageStatistics {
        FrameImageStatistics statistics;
        BufferPtr            buffer;
    };

    class FrameSamplerCache {
    public:
        std::variant<FrameError, SamplerPtr> Acquire(Device &device, uint64_t deviceEpoch, const Sampler::Descriptor &desc);
        void                                 Clear() noexcept;

    private:
        struct Key {
            Filter    magFilter        = Filter::LINEAR;
            Filter    minFilter        = Filter::LINEAR;
            MipFilter mipmapMode       = MipFilter::LINEAR;
            WrapMode  addressModeU     = WrapMode::REPEAT;
            WrapMode  addressModeV     = WrapMode::REPEAT;
            WrapMode  addressModeW     = WrapMode::REPEAT;
            uint32_t  minLodBits       = 0;
            uint32_t  maxLodBits       = 0;
            uint32_t  maxAnisotropyBits = 0;
            bool      anisotropyEnable = false;
            bool      operator<(const Key &other) const noexcept;
        };
        using LruList = std::list<std::pair<Key, SamplerPtr>>;
        const Device                       *owner = nullptr;
        uint64_t                            epoch = 0;
        LruList                             lru;
        std::map<Key, LruList::iterator>    entries;
    };

    class FrameComposer final : public FrameGraphBuildContext {
    public:
        FrameComposer(Device &, DeviceFrameContext &, FrameGraphBuilder &, const FrameBuildInputs &, FrameSamplerCache * = nullptr);
        void                                        AddImage(RenderResourceKey, GraphImageHandle);
        std::optional<GraphImageHandle>             ResolveImage(const RenderResourceKey &) const override;
        void                                        AddOutput(FrameRenderTarget, bool sampleable);
        const FrameBuildInputs                     &GetInputs() const override;
        DeviceCapability                            GetDeviceCapability() const noexcept override;
        std::optional<Image::Descriptor>            GetImageDescriptor(GraphImageHandle) const noexcept override;
        bool                                        IsTransientImage(GraphImageHandle) const noexcept override;
        std::optional<FrameRenderTarget>            GetOutput(ViewportId) const override;
        std::optional<GraphImageHandle>             ResolveViewOutput(ViewOutputRef) const override;
        std::variant<FrameError, ShaderPtr>         CreateShader(const RenderTechniqueData &) override;
        std::variant<FrameError, SamplerPtr>        CreateSampler(const Sampler::Descriptor &) override;
        std::variant<FrameError, RasterBufferRange> Upload(std::span<const std::byte>, BufferUsageFlags, uint64_t alignment = 0) override;
        std::variant<FrameError, RasterUniformBinding>
            WriteUniform(uint32_t, uint32_t, std::span<const std::byte>, ShaderResourceType = ShaderResourceType::UNIFORM_BUFFER) override;
        std::variant<FrameError, FrameBindingGroupUse>
        MaterializeParameters(ShaderPtr, uint32_t, const ShaderParameterTransactionState &, RasterBindingDraft) override;
        std::variant<FrameError, FrameBindingGroupUse> InternBindingGroup(ShaderPtr, uint32_t, RasterBindingDraft) override;
        // The coordinator retains the catalog in the frozen graph; this view borrow ends before BuildFrame.
        void SetPreparedView(const PreparedViewData *, const PreparedRasterIndex *);
        std::variant<FrameError, std::vector<ResolvedRasterDraw>>
        ResolveDraws(Name, Rect2D, PreparedDrawList, const ShaderVariant *pipelineValues = nullptr) override;
        std::variant<FrameError, GraphBufferHandle>    CreateBuffer(const Buffer::Descriptor &) override;
        std::variant<FrameError, GraphBufferHandle>    ImportBuffer(BufferPtr, CopyBufferState, CopyBufferState, bool) override;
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
        struct ParameterGroupKey {
            ShaderPtr                                                  shader;
            uint32_t                                                   set = 0;
            std::map<uint32_t, std::map<std::string, ShaderDataValue>> fields;
            std::shared_ptr<const FrameBindingGroup>                   resources;
        };
        struct ParameterGroupLess {
            bool operator()(const ParameterGroupKey &, const ParameterGroupKey &) const;
        };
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
            static constexpr size_t    kInlineCapacity = 64;
            uint32_t                   set             = 0;
            uint32_t                   binding         = 0;
            ShaderResourceType         type            = ShaderResourceType::UNIFORM_BUFFER;
            uint64_t                   hash            = 0;
            uint32_t                   inlineSize      = 0;
            std::array<std::byte, kInlineCapacity> inlineBytes{};
            std::vector<std::byte>     heapBytes;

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
            const Buffer     *stagingRaw     = nullptr;
            uint64_t          capacity       = 0;
            uint64_t          gpuOffset      = 0;
            uint64_t          lastStagingEnd = 0;
        };
        Device                                                               &device;
        DeviceFrameContext                                                   &context;
        FrameGraphBuilder                                                    &builder;
        const FrameBuildInputs                                               &inputs;
        FrameSamplerCache                                                    *externalSamplers = nullptr;
        FrameSamplerCache                                                     localSamplers;
        std::vector<Output>                                                   outputs;
        std::unordered_map<RenderResourceKey, GraphImageHandle, RenderResourceKeyHash> images;
        std::optional<UploadPage>                                             activeUploadPage;
        const PreparedViewData                                               *view      = nullptr;
        const PreparedRasterIndex                                            *rasterIndex = nullptr;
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
        std::map<ParameterGroupKey, FrameBindingGroupUse, ParameterGroupLess> parameterGroups;
        std::unordered_map<std::shared_ptr<const FrameBindingGroup>,
                           std::shared_ptr<const FrameBindingGroup>,
                           InternedGroupHash,
                           InternedGroupEqual>
                                                                                                    internedGroups;
        std::unordered_map<UniformUploadKey, RasterUniformBinding, UniformUploadHash, UniformUploadEqual> uniformUploads;
        const Buffer                                                                               *lastUniformBufferRaw = nullptr;
        GraphBufferHandle                                                                           lastUniformBufferHandle{};
        std::vector<PendingImageStatistics>                                   imageStatistics;
        uint64_t                                                              statisticsBytes  = 0;
        uint32_t                                                              uploadPagesCount = 0;
        uint32_t                                                              uploadCopyCount  = 0;
        uint64_t                                                              uploadBytesTotal = 0;
    };
} // namespace sky::aurora
