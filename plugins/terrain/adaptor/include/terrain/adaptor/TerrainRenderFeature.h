//
// Created on 2026/12/21.
//

#pragma once

#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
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
#include <variant>
#include <vector>

namespace sky::terrain {

    constexpr aurora::SceneExtensionTypeId TERRAIN_FRAME_SNAPSHOT_TYPE =
        aurora::MakeSceneExtensionTypeId("sky::terrain::TerrainFrameSnapshot");

    struct TerrainFrameSnapshot final : aurora::SceneExtensionSnapshot<TerrainFrameSnapshot, TERRAIN_FRAME_SNAPSHOT_TYPE> {
        TerrainRenderSnapshot data;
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

    // Binary wire encoding/decoding for FrameExtensionPayload owned by TerrainRenderFeature.
    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeTerrainRenderPayload(const TerrainRenderSnapshot &snapshot, aurora::ViewportId output);

    // Zero-copy typed snapshot encoder used by live runtime render sources.
    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeTerrainRenderSnapshot(TerrainRenderSnapshot snapshot, aurora::ViewportId output);

    std::variant<aurora::RendererError, TerrainRenderSnapshot>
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
        void                                 OnDeviceReset() override;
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
            aurora::BufferPtr                      tileTableBuffer;
            uint64_t                               tileTableBufferBytes = 0u;
            uint32_t                               tileTableCapacity    = 0u;
            std::vector<Vector4>                   cachedTileTable;
            bool                                   tileTableDirty       = false;
            bool                                   tileTableCommitted   = false;
            std::optional<uint64_t>                tileTablePendingUploadSeq;
        };

        struct ViewStageState;

        void ResetDeviceResources();
        aurora::FrameOperationResult EnsureShaders(aurora::FrameFeaturePrepareContext &context, bool needGpuCull);
        aurora::FrameOperationResult EnsureBlockMeshBuffers(aurora::FrameFeaturePrepareContext &context, uint32_t blockQuads, bool enableSkirts);
        aurora::FrameOperationResult EnsureTileTableBuffer(aurora::FrameFeaturePrepareContext &context, WorldGpuState &world);
        void                         ApplySnapshot(WorldGpuState &world, const TerrainRenderSnapshot &snapshot);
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
        aurora::API                       shaderBackend = aurora::API::DEFAULT;
        uint64_t                          shaderEpoch   = 0u;
        aurora::ShaderPtr                 clipmapShader;
        aurora::ShaderPtr                 depthShader;
        aurora::ShaderPtr                 cullResetShader;
        aurora::ShaderPtr                 cullBlocksShader;
        aurora::SamplerPtr                splatSampler;

        aurora::BufferPtr                 blockVertexBuffer;
        aurora::BufferPtr                 blockIndexBuffer;
        uint64_t                          blockVertexBytes   = 0u;
        uint64_t                          blockIndexBytes    = 0u;
        uint32_t                          blockIndexCount    = 0u;
        uint32_t                          cachedBlockQuads   = 0u;
        bool                              cachedBlockSkirts  = false;
        bool                              blockMeshDirty     = true;
        bool                              blockMeshCommitted = false;
        std::optional<uint64_t>           blockMeshPendingUploadSeq;
        std::vector<TerrainClipmapVertex> cachedBlockVertices;
        std::vector<uint32_t>             cachedBlockIndices;

        std::unordered_map<Uuid, WorldGpuState> worlds;
        TerrainRenderStats                      stats;
    };

    // Main-thread extension source bridging TerrainSystem plain-data snapshots into Aurora FramePackets.
    class TerrainRenderSource final : public aurora::ISceneRenderExtensionSource, public ITerrainRenderSink {
    public:
        explicit TerrainRenderSource(aurora::RenderFeatureId featureId) : id(featureId) {}
        ~TerrainRenderSource() override = default;

        void                                 Submit(std::shared_ptr<const TerrainRenderSnapshot> snapshot) override;
        void                                 RemoveWorld(const Uuid &worldId) override;
        void                                 RequestRetire();
        std::optional<aurora::RendererError> Append(aurora::FramePacket &packet, const aurora::SceneExtensionSourceContext &context) override;

        bool HasPendingSync() const;

        std::shared_ptr<TerrainRenderFeature> GetFeature() const
        {
            return feature;
        }

    private:
        struct TileLodKey {
            TerrainTileCoord coord;
            uint32_t         lod = 0u;
            bool             operator<(const TileLodKey &rhs) const
            {
                if (coord != rhs.coord) {
                    return coord < rhs.coord;
                }
                return lod < rhs.lod;
            }
        };

        struct WorldTrack {
            TerrainMeta                                    meta;
            TerrainMaterialConfig                          material;
            uint64_t                                       latestRevision  = 0u;
            uint64_t                                       sentRevision    = 0u;
            uint64_t                                       emittedRevision = 0u;
            bool                                           needsFullSync   = true;
            std::map<TileLodKey, TerrainRenderTileLodData> resident;
            std::vector<TileLodKey>                        pendingAdded;
            std::vector<TerrainTileLodRef>                 pendingRemoved;
        };

        aurora::RenderFeatureId               id;
        aurora::RenderFeatureId               registeredScene;
        uint64_t                              hostEpoch   = 0u;
        uint64_t                              deviceEpoch = 0u;
        aurora::ShaderResources               shaders;
        std::shared_ptr<TerrainRenderFeature> feature;
        std::unordered_map<Uuid, WorldTrack>  worlds;
    };

} // namespace sky::terrain
