//
// Created on 2026/12/21.
//

#pragma once

#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <terrain/TerrainRenderSink.h>
#include <terrain/adaptor/TerrainAtlasManager.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace sky::terrain {

    constexpr aurora::SceneExtensionTypeId TERRAIN_FRAME_SNAPSHOT_TYPE =
        aurora::MakeSceneExtensionTypeId("sky::terrain::TerrainFrameSnapshot");

    struct TerrainFrameSnapshot final : aurora::SceneExtensionSnapshot<TerrainFrameSnapshot, TERRAIN_FRAME_SNAPSHOT_TYPE> {
        TerrainRenderSnapshot data;
        bool                  unbindViewport = false;
    };

    struct TerrainRenderStats {
        uint32_t residentTileLods      = 0u;
        uint32_t lastCandidateBlocks   = 0u;
        uint32_t lastCpuVisibleBlocks  = 0u;
        uint32_t maxUploadsSingleFrame = 0u;
        uint32_t pendingAtlasUploads   = 0u;
        uint64_t gpuDrivenFrames       = 0u;
        uint64_t cpuFallbackFrames     = 0u;
        uint64_t atlasUploads          = 0u;
    };

    // Zero-copy typed snapshot encoder/decoder owned by TerrainRenderFeature.
    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeTerrainRenderSnapshot(TerrainRenderSnapshot snapshot, aurora::ViewportId output);

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeTerrainViewportUnbind(aurora::ViewportId output);

    std::variant<aurora::RendererError, const TerrainRenderSnapshot *>
    DecodeTerrainRenderPayload(const aurora::FrameExtensionPayload &payload);

    // Multi-stage terrain contributor owning per-LOD GPU atlases, clipmap culling, CSM shadow casting, and opaque pass.
    class TerrainRenderFeature final : public aurora::ISceneRenderExtension, public aurora::IRenderStageContributor {
    public:
        explicit TerrainRenderFeature(aurora::ShaderResources resources = {});
        ~TerrainRenderFeature() override;

        aurora::IRenderStageContributor *AsStageContributor() noexcept override
        {
            return this;
        }
        Name GetName() const override
        {
            return Name("terrain");
        }
        uint32_t GetOrder() const override
        {
            return 20u;
        }
        aurora::RenderStageMask GetStageMask() const override
        {
            return aurora::StageBit(aurora::RenderStage::PRE_VIEW_COMPUTE) | aurora::StageBit(aurora::RenderStage::SHADOW) |
                   aurora::StageBit(aurora::RenderStage::OPAQUE);
        }
        bool RequiresDepth() const override
        {
            return true;
        }
        bool RequiresSampledDepth() const override
        {
            return false;
        }
        bool SupportsReverseDepth() const override
        {
            return true;
        }
        aurora::SceneTemporalResponse GetTemporalResponse() const override
        {
            return aurora::SceneTemporalResponse::STABLE;
        }
        bool WantsBuildWithoutPayload(aurora::ViewportId output) const noexcept override;

        std::optional<aurora::RendererError> Validate(const aurora::FrameExtensionPayload &payload) const override;
        aurora::FrameOperationResult         Prepare(aurora::FrameFeaturePrepareContext &context) override;
        aurora::FrameOperationResult         OnPrepare(aurora::FrameFeaturePrepareContext &context) override;
        aurora::FrameOperationResult         Build(aurora::FrameGraphBuildContext        &context,
                                                   const aurora::SceneRenderStageContext &stage,
                                                   const aurora::FrameExtensionPayload   &payload) override;
        aurora::FrameOperationResult         OnBuildStage(aurora::RenderStage                  stage,
                                                          aurora::FrameGraphBuildContext      &context,
                                                          const aurora::SceneStageViewContext &viewStage,
                                                          const aurora::FrameExtensionPayload &payload) override;
        void                                 OnFrameCommitted(uint64_t sequence) override;
        void                                 OnFrameDiscarded(uint64_t sequence) override;
        void                                 OnViewDestroyed(aurora::ViewId view) override;
        void                                 OnSceneDestroyed(aurora::SceneId scene) override;
        void                                 OnRetired() override;

        TerrainRenderStats GetStats() const noexcept
        {
            return stats;
        }

    private:
        struct WorldGpuState {
            TerrainAtlasManager                    atlas;
            TerrainMeta                            meta;
            TerrainMaterialConfig                  material;
            uint64_t                               lastAppliedRevision  = 0u;
            uint32_t                               atlasLayers          = 0u;
            uint32_t                               atlasDim             = 0u;
            bool                                   atlasAllocated       = false;
            std::optional<uint64_t>                atlasClearedSeq;
            std::vector<TerrainPendingAtlasUpload> frameUploads;
            std::optional<uint64_t>                uploadsRecordedSeq;
            aurora::FramePersistentImage           heightAtlas;
            aurora::FramePersistentImage           splatAtlas;
            aurora::BufferHandle                   tileTableBuffer;
            uint64_t                               tileTableBufferBytes = 0u;
            uint32_t                               tileTableCapacity    = 0u;
            std::vector<Vector4>                   cachedTileTable;
            bool                                   tileTableDirty       = false;
            bool                                   tileTableCommitted   = false;
            std::optional<uint64_t>                tileTablePendingUploadSeq;
            aurora::BufferHandle                   blockVertexBuffer;
            aurora::BufferHandle                   blockIndexBuffer;
            uint64_t                               blockVertexBytes   = 0u;
            uint64_t                               blockIndexBytes    = 0u;
            uint32_t                               blockIndexCount    = 0u;
            uint32_t                               cachedBlockQuads   = 0u;
            bool                                   cachedBlockSkirts  = false;
            bool                                   blockMeshDirty     = true;
            bool                                   blockMeshCommitted = false;
            std::optional<uint64_t>                blockMeshPendingUploadSeq;
            std::vector<TerrainClipmapVertex>      cachedBlockVertices;
            std::vector<uint32_t>                  cachedBlockIndices;
        };

        struct ViewStageState;

        void DestroyBlockMeshBuffers(aurora::FrameFeaturePrepareContext &context, WorldGpuState &world);
        void DestroyWorldBuffers(aurora::FrameFeaturePrepareContext &context, WorldGpuState &world);
        aurora::FrameOperationResult EnsureShaders(aurora::FrameFeaturePrepareContext &context, bool needGpuCull);
        aurora::FrameOperationResult EnsureBlockMeshBuffers(aurora::FrameFeaturePrepareContext &context, WorldGpuState &world);
        aurora::FrameOperationResult EnsureTileTableBuffer(aurora::FrameFeaturePrepareContext &context, WorldGpuState &world);
        void ApplySnapshot(aurora::FrameFeaturePrepareContext &context, WorldGpuState &world, const TerrainRenderSnapshot &snapshot);
        std::variant<aurora::FrameError, std::shared_ptr<ViewStageState>>
        BuildPreViewCompute(aurora::FrameGraphBuildContext      &context,
                            const aurora::SceneStageViewContext &viewStage,
                            const aurora::FrameExtensionPayload &payload);
        aurora::FrameOperationResult BuildShadowStage(aurora::FrameGraphBuildContext      &context,
                                                      const aurora::SceneStageViewContext &viewStage);
        aurora::FrameOperationResult BuildOpaqueStage(aurora::FrameGraphBuildContext      &context,
                                                      const aurora::SceneStageViewContext &viewStage,
                                                      const aurora::FrameExtensionPayload &payload,
                                                      std::shared_ptr<const ViewStageState> precomputed);

        aurora::ShaderResources           files;
        aurora::ShaderHandle              clipmapShader;
        aurora::ShaderHandle              depthShader;
        aurora::ShaderHandle              cullResetShader;
        aurora::ShaderHandle              cullBlocksShader;
        aurora::SamplerHandle             splatSampler;

        using ViewportKey = std::pair<uint32_t, uint32_t>;
        using ViewKey     = std::pair<uint32_t, uint32_t>;
        using SceneKey    = std::pair<uint32_t, uint32_t>;
        struct ViewBinding {
            ViewportKey output;
            SceneKey    scene;
        };
        std::unordered_map<Uuid, WorldGpuState> worlds;
        std::map<ViewportKey, Uuid>             viewportWorlds;
        std::map<ViewportKey, Uuid>             retiredViewportWorlds;
        std::map<ViewKey, ViewBinding>          viewBindings;
        bool                                    hasObservedPreparedViews = false;
        TerrainRenderStats                      stats;
    };

} // namespace sky::terrain

#if defined(SKY_AURORA_WORLD_BRIDGE)
#include <terrain/adaptor/TerrainRenderSource.h>
#endif
