//
// Created on 2026/12/17.
//

#pragma once

#include <array>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <aurora/renderer/StagedPersistentBuffer.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>
#include <water/WaterRendering.h>

namespace sky::water {
    inline constexpr aurora::SceneExtensionTypeId WATER_FRAME_SNAPSHOT_TYPE =
        aurora::MakeSceneExtensionTypeId("sky::water::WaterFrameSnapshot");

    struct WaterEncodedDrawExtras {
        uint32_t                              flowResourceIndex = std::numeric_limits<uint32_t>::max();
        std::shared_ptr<const WaterMeshPatch> customMesh;
        uint64_t                              customMeshKey     = 0u;
    };

    struct WaterFrameSnapshot final : aurora::SceneExtensionSnapshot<WaterFrameSnapshot, WATER_FRAME_SNAPSHOT_TYPE> {
        WaterRenderFrame                    frame;
        std::vector<WaterEncodedDrawExtras> drawExtras;
    };

    // Per-instance payload bound on stream 1 (PER_INSTANCE, 32 bytes).
    struct alignas(16) WaterPatchInstance {
        Vector4 originAndScaleX{};
        Vector4 scaleZStitchSubdivFlag{};
    };
    static_assert(sizeof(WaterPatchInstance) == 32);
    static_assert(std::is_trivially_copyable_v<WaterPatchInstance>);

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeWaterFrame(const WaterRenderFrame &, aurora::ViewportId);
    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeWaterFrame(const WaterRenderFrame &, aurora::ViewportId, std::span<const WaterEncodedDrawExtras>);
    std::variant<aurora::RendererError, WaterRenderFrame>
    DecodeWaterRenderFrame(const aurora::FrameExtensionPayload &);

    struct WaterRenderAccess;

    class WaterRenderFeature final : public aurora::IRenderStageContributor {
    public:
        explicit WaterRenderFeature(aurora::ShaderResources resources = {}) : files(std::move(resources))
        {
        }

        Name GetName() const override
        {
            return Name("water.surface");
        }

        uint32_t GetOrder() const override
        {
            return 75u;
        }

        aurora::RenderStageMask GetStageMask() const override
        {
            return aurora::StageBit(aurora::RenderStage::SKY_AND_MEDIUM);
        }

        bool RequiresDepth() const override
        {
            return true;
        }

        bool RequiresSampledDepth() const override
        {
            return true;
        }

        bool SupportsReverseDepth() const override
        {
            return true;
        }

        aurora::SceneTemporalResponse GetTemporalResponse() const override
        {
            return aurora::SceneTemporalResponse::REACTIVE;
        }

        std::optional<aurora::RendererError> Validate(const aurora::FrameExtensionPayload &) const override;
        aurora::FrameOperationResult         OnPrepare(aurora::FrameFeaturePrepareContext &) override;
        aurora::FrameOperationResult         OnBuildStage(aurora::RenderStage                  stage,
                                                          aurora::FrameGraphBuildContext      &context,
                                                          const aurora::SceneStageViewContext &viewContext,
                                                          const aurora::FrameExtensionPayload &payload) override;
        void                                 OnFrameCommitted(uint64_t sequence) override;
        void                                 OnFrameDiscarded(uint64_t sequence) override;
        void                                 OnRetired() override;

    private:
        friend struct WaterRenderAccess;

        struct PersistentMeshGpu {
            aurora::StagedPersistentBuffer vb;
            aurora::StagedPersistentBuffer ib;
            uint32_t                       vertexCount = 0u;
            uint32_t                       indexCount  = 0u;
            uint64_t                       vertexBytes = 0u;
            uint64_t                       indexBytes  = 0u;
            aurora::IndexType              indexType   = aurora::IndexType::U16;
            uint64_t                       meshHash    = 0u;
            uint64_t                       lastUsedSeq = 0u;

            void OnFrameCommitted(uint64_t sequence) noexcept
            {
                vb.OnFrameCommitted(sequence);
                ib.OnFrameCommitted(sequence);
            }

            void OnFrameDiscarded(uint64_t sequence) noexcept
            {
                vb.OnFrameDiscarded(sequence);
                ib.OnFrameDiscarded(sequence);
            }

            void Reset() noexcept
            {
                vb.Reset();
                ib.Reset();
                vertexCount = 0u;
                indexCount  = 0u;
                vertexBytes = 0u;
                indexBytes  = 0u;
                indexType   = aurora::IndexType::U16;
                meshHash    = 0u;
                lastUsedSeq = 0u;
            }
        };

        enum class Program : uint32_t {
            FFT_INIT,
            FFT_HORIZ,
            FFT_VERT,
            FFT_MIP,
            HIZ_BASE,
            HIZ_MIP,
            MESHLET_INIT,
            MESHLET_CULL,
            SCENE_COPY,
            END
        };

        struct PersistentColor1x1 {
            aurora::FramePersistentImage image;
            bool                         supported     = true;
            uint64_t                     uploadedGraph = 0u;

            void Reset() noexcept
            {
                image         = {};
                supported     = true;
                uploadedGraph = 0u;
            }
        };

        struct PersistentBufferSlot {
            aurora::StagedPersistentBuffer buffer;
            uint64_t                       lastUsedSeq = 0u;

            void OnFrameCommitted(uint64_t sequence) noexcept
            {
                buffer.OnFrameCommitted(sequence);
            }

            void OnFrameDiscarded(uint64_t sequence) noexcept
            {
                buffer.OnFrameDiscarded(sequence);
            }

            void Reset() noexcept
            {
                buffer.Reset();
                lastUsedSeq = 0u;
            }
        };

        struct OceanOctreeCacheKey {
            bool                  valid         = false;
            uint64_t              viewKey       = 0u;
            uint32_t              bodyIdx       = 0u;
            float                 centerOffsetX = 0.f;
            float                 centerOffsetZ = 0.f;
            float                 elevation     = 0.f;
            float                 extentX       = 0.f;
            float                 extentZ       = 0.f;
            uint32_t              lodLevels     = 0u;
            uint32_t              meshletSubdiv = 0u;
            float                 lodSplitRatio = 0.f;
            bool                  followCamera  = false;
            float                 cullVertPad   = 0.f;
            float                 projScaleY    = 0.f;
            Vector3               cameraPos{};
            std::array<float, 16> viewProj{};

            bool Matches(const OceanOctreeCacheKey &o) const noexcept
            {
                return valid && o.valid && viewKey == o.viewKey && bodyIdx == o.bodyIdx &&
                       centerOffsetX == o.centerOffsetX && centerOffsetZ == o.centerOffsetZ && elevation == o.elevation &&
                       extentX == o.extentX && extentZ == o.extentZ && lodLevels == o.lodLevels &&
                       meshletSubdiv == o.meshletSubdiv && lodSplitRatio == o.lodSplitRatio &&
                       followCamera == o.followCamera && cullVertPad == o.cullVertPad && projScaleY == o.projScaleY &&
                       cameraPos.x == o.cameraPos.x && cameraPos.y == o.cameraPos.y && cameraPos.z == o.cameraPos.z &&
                       viewProj == o.viewProj;
            }
        };

        struct OceanOctreeCacheEntry {
            OceanOctreeCacheKey             key{};
            std::vector<WaterPatchInstance> seeds;
            uint64_t                        seedHash    = 0u;
            uint64_t                        lastUsedSeq = 0u;
        };

        aurora::ShaderResources                                               files;
        std::array<aurora::ShaderHandle, static_cast<uint32_t>(Program::END)> shaders;
        std::array<aurora::ShaderHandle, 2>                                   depthShaders;
        std::array<std::array<aurora::RasterVertexAttribute, 4>, 2>           depthAttributesByVariant;
        std::array<aurora::ShaderHandle, 4>                                   surfaceShaders;
        std::array<aurora::ShaderHandle, 2>                                   reactiveShaders;
        aurora::SamplerHandle                                                 flowSampler;
        aurora::SamplerHandle                                                 sceneColorSampler;
        aurora::SamplerHandle                                                 depthSampler;
        aurora::API                                                           backend                    = aurora::API::DEFAULT;
        bool                                                                  preparedBackend            = false;
        bool                                                                  persistentBuffersSupported = true;
        bool                                                                  detailImageSupported       = true;
        aurora::FramePersistentImage                                          detailImage;
        uint64_t                                                              detailImageUploadedGraph   = 0u;
        aurora::FramePersistentImage                                          fftH0Image;
        bool                                                                  fftH0Supported             = true;
        OceanFftResolvedParams                                                fftH0Key{};
        std::optional<OceanFftResolvedParams>                                 pendingFftH0Key;
        std::optional<uint64_t>                                               pendingFftH0Seq;
        uint64_t                                                              pendingFftH0GraphId        = 0u;
        PersistentColor1x1                                                    flowFallback;
        PersistentColor1x1                                                    fftFallback;
        PersistentColor1x1                                                    sceneFallback;
        PersistentBufferSlot                                                  identityInstanceGpu;
        std::unordered_map<uint64_t, PersistentBufferSlot>                    oceanSeedGpuCache;
        std::unordered_map<uint64_t, PersistentBufferSlot>                    staticInstanceCache;
        std::unordered_map<uint64_t, OceanOctreeCacheEntry>                   oceanOctreeCache;
        std::unordered_map<uint32_t, PersistentMeshGpu>                       unitGridCache;
        std::unordered_map<uint64_t, PersistentMeshGpu>                       customMeshGpuCache;
        std::array<PersistentMeshGpu, 4>                                      polarFunnelGpu;
        std::array<PersistentMeshGpu, 4>                                      plungingRibbonGpu;
        uint64_t                                                              buildTick                  = 0u;
    };
} // namespace sky::water
