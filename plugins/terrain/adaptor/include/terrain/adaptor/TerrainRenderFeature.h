//
// Created on 2026/12/21.
//

#pragma once

#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <aurora/renderer/StagedPersistentBuffer.h>
#include <aurora/renderer/ViewportWorldBindingTracker.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <terrain/TerrainRenderSink.h>
#include <terrain/adaptor/TerrainAtlasManager.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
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
    class TerrainRenderFeature final : public aurora::IRenderStageContributor {
    public:
        explicit TerrainRenderFeature(aurora::ShaderResources resources = {});
        ~TerrainRenderFeature() override;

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
        aurora::FrameOperationResult         OnPrepare(aurora::FrameFeaturePrepareContext &context) override;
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
            uint64_t                               lastAppliedRevision = 0u;
            uint32_t                               atlasLayers         = 0u;
            uint32_t                               atlasDim            = 0u;
            bool                                   atlasAllocated      = false;
            std::optional<uint64_t>                atlasClearedSeq;
            std::vector<TerrainPendingAtlasUpload> frameUploads;
            std::optional<uint64_t>                uploadsRecordedSeq;
            aurora::FramePersistentImage           heightAtlas;
            aurora::FramePersistentImage           splatAtlas;
            aurora::StagedPersistentBuffer         tileTableBuffer;
            uint32_t                               tileTableCapacity   = 0u;
            std::vector<Vector4>                   cachedTileTable;
            aurora::StagedPersistentBuffer         blockVertexBuffer;
            aurora::StagedPersistentBuffer         blockIndexBuffer;
            uint32_t                               blockIndexCount     = 0u;
            uint32_t                               cachedBlockQuads    = 0u;
            bool                                   cachedBlockSkirts   = false;
            std::vector<TerrainClipmapVertex>      cachedBlockVertices;
            std::vector<uint32_t>                  cachedBlockIndices;
        };

        struct ViewStageState;

        void                         ResetWorldBuffers(WorldGpuState &world);
        aurora::FrameOperationResult EnsureShaders(aurora::FrameFeaturePrepareContext &context, bool needGpuCull);
        void                         PrepareBlockMeshData(WorldGpuState &world);
        void                         PrepareTileTableData(WorldGpuState &world);
        void                         ApplySnapshot(WorldGpuState &world, const TerrainRenderSnapshot &snapshot);
        std::variant<aurora::FrameError, std::shared_ptr<ViewStageState>>
        BuildPreViewCompute(aurora::FrameGraphBuildContext      &context,
                            const aurora::SceneStageViewContext &viewStage,
                            const aurora::FrameExtensionPayload &payload);
        aurora::FrameOperationResult BuildShadowStage(aurora::FrameGraphBuildContext      &context,
                                                      const aurora::SceneStageViewContext &viewStage);
        aurora::FrameOperationResult BuildOpaqueStage(aurora::FrameGraphBuildContext        &context,
                                                      const aurora::SceneStageViewContext   &viewStage,
                                                      const aurora::FrameExtensionPayload   &payload,
                                                      std::shared_ptr<const ViewStageState>  precomputed);

        aurora::ShaderResources                 files;
        aurora::ShaderHandle                    clipmapShader;
        aurora::ShaderHandle                    depthShader;
        aurora::ShaderHandle                    cullResetShader;
        aurora::ShaderHandle                    cullBlocksShader;
        aurora::SamplerHandle                   splatSampler;
        std::unordered_map<Uuid, WorldGpuState> worlds;
        aurora::ViewportWorldBindingTracker     viewportTracker;
        TerrainRenderStats                      stats;
    };

} // namespace sky::terrain
