//
// Created on 2026/12/22.
//

#pragma once

#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <vegetation/VegetationRenderAdaptor.h>
#include <vegetation/adaptor/VegetationCellManager.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace sky::vegetation {

    struct VegetationRenderSnapshot {
        Uuid                                     worldId;
        uint64_t                                 revision    = 0u;
        float                                    timeSeconds = 0.f;
        bool                                     resetAll    = false;
        VegetationWindConfig                     wind;
        VegetationRenderConfig                   config;
        std::vector<VegetationInteractor>        interactors;
        std::vector<VegetationRenderCell>        addedOrUpdated;
        std::vector<std::pair<int32_t, int32_t>> removed;
    };

    constexpr aurora::SceneExtensionTypeId VEGETATION_FRAME_SNAPSHOT_TYPE =
        aurora::MakeSceneExtensionTypeId("sky::vegetation::VegetationFrameSnapshot");

    struct VegetationFrameSnapshot final : aurora::SceneExtensionSnapshot<VegetationFrameSnapshot, VEGETATION_FRAME_SNAPSHOT_TYPE> {
        VegetationRenderSnapshot data;
        bool                     unbindViewport = false;
    };

    struct VegetationRenderStats {
        uint32_t residentCells          = 0u;
        uint32_t residentInstances      = 0u;
        uint32_t lastVisibleCells       = 0u;
        uint32_t lastCulledCells        = 0u;
        uint32_t lastSkippedEmptyCells  = 0u;
        uint32_t lastCandidateInstances = 0u;
        uint32_t lastCpuNearInstances   = 0u;
        uint32_t lastCpuFarInstances    = 0u;
        uint64_t gpuDrivenFrames        = 0u;
        uint64_t cpuFallbackFrames      = 0u;
    };

    // Zero-copy typed snapshot encoder/decoder owned by VegetationRenderFeature.
    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeVegetationRenderSnapshot(VegetationRenderSnapshot snapshot, aurora::ViewportId output);

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeVegetationViewportUnbind(aurora::ViewportId output);

    std::variant<aurora::RendererError, const VegetationRenderSnapshot *>
    DecodeVegetationRenderPayload(const aurora::FrameExtensionPayload &payload);

    // Multi-stage vegetation contributor owning tier meshes, GPU/CPU culling, near-tier CSM shadows, and foliage pass.
    class VegetationRenderFeature final : public aurora::ISceneRenderExtension, public aurora::IRenderStageContributor {
    public:
        explicit VegetationRenderFeature(aurora::ShaderResources resources = {});
        ~VegetationRenderFeature() override;

        aurora::IRenderStageContributor *AsStageContributor() noexcept override
        {
            return this;
        }
        Name GetName() const override
        {
            return Name("vegetation");
        }
        uint32_t GetOrder() const override
        {
            return 25u; // After TerrainRenderFeature (20u) so foliage composites over terrain depth.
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

        VegetationRenderStats GetStats() const noexcept
        {
            return stats;
        }

    private:
        struct WorldGpuState {
            VegetationCellManager             cells;
            VegetationWindConfig              wind;
            VegetationRenderConfig            config;
            std::vector<VegetationInteractor> interactors;
            uint64_t                          lastAppliedRevision = 0u;
        };

        struct ViewStageState;

        void                         DestroyTierMeshes(aurora::FrameFeaturePrepareContext &context);
        aurora::FrameOperationResult EnsureShaders(aurora::FrameFeaturePrepareContext &context, bool needGpuCull);
        aurora::FrameOperationResult EnsureTierMeshes(aurora::FrameFeaturePrepareContext &context);
        aurora::FrameOperationResult UploadTierMeshesIfDirty(aurora::FrameGraphBuildContext &context,
                                                             aurora::GraphBufferHandle       nearVbHandle,
                                                             aurora::GraphBufferHandle       nearIbHandle,
                                                             aurora::GraphBufferHandle       farVbHandle,
                                                             aurora::GraphBufferHandle       farIbHandle,
                                                             uint64_t                        frameSeq);
        void                         ApplySnapshot(WorldGpuState &world, const VegetationRenderSnapshot &snapshot);
        std::variant<aurora::FrameError, std::shared_ptr<ViewStageState>>
        BuildPreViewCompute(aurora::FrameGraphBuildContext      &context,
                            const aurora::SceneStageViewContext &viewStage,
                            const aurora::FrameExtensionPayload &payload);
        aurora::FrameOperationResult BuildShadowStage(aurora::FrameGraphBuildContext      &context,
                                                      const aurora::SceneStageViewContext &viewStage,
                                                      const aurora::FrameExtensionPayload &payload);
        aurora::FrameOperationResult BuildOpaqueStage(aurora::FrameGraphBuildContext        &context,
                                                      const aurora::SceneStageViewContext   &viewStage,
                                                      const aurora::FrameExtensionPayload   &payload,
                                                      std::shared_ptr<const ViewStageState>  precomputed);

        aurora::ShaderResources files;
        bool                    gpuCullUnavailable = false;
        aurora::ShaderHandle    foliageShader;
        aurora::ShaderHandle    depthShader;
        aurora::ShaderHandle    cullResetShader;
        aurora::ShaderHandle    cullPopulateShader;

        aurora::BufferHandle    nearVertexBuffer;
        aurora::BufferHandle    nearIndexBuffer;
        aurora::BufferHandle    farVertexBuffer;
        aurora::BufferHandle    farIndexBuffer;
        uint64_t                nearVertexBytes = 0u;
        uint64_t                nearIndexBytes  = 0u;
        uint32_t                nearIndexCount  = 0u;
        uint64_t                farVertexBytes  = 0u;
        uint64_t                farIndexBytes   = 0u;
        uint32_t                farIndexCount   = 0u;
        bool                    meshesDirty     = true;
        bool                    meshesCommitted = false;
        std::optional<uint64_t> meshesPendingUploadSeq;
        VegetationMeshData      cachedNearMesh;
        VegetationMeshData      cachedFarMesh;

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
        VegetationRenderStats                   stats;
    };

} // namespace sky::vegetation

#if defined(SKY_AURORA_WORLD_BRIDGE)
#include <vegetation/adaptor/VegetationRenderSource.h>
#endif
