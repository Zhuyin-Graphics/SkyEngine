//
// Created on 2026/12/22.
//

#pragma once

#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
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

    // Binary wire encoding/decoding for FrameExtensionPayload owned by VegetationRenderFeature.
    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeVegetationRenderPayload(const VegetationRenderSnapshot &snapshot, aurora::ViewportId output);

    // Zero-copy typed snapshot encoder used by live runtime render sources.
    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeVegetationRenderSnapshot(VegetationRenderSnapshot snapshot, aurora::ViewportId output);

    std::variant<aurora::RendererError, VegetationRenderSnapshot>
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

        void                         ResetDeviceResources();
        aurora::FrameOperationResult EnsureShaders(aurora::FrameFeaturePrepareContext &context, bool needGpuCull);
        aurora::FrameOperationResult EnsureTierMeshes(aurora::FrameFeaturePrepareContext &context);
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
        aurora::API             shaderBackend = aurora::API::DEFAULT;
        uint64_t                shaderEpoch   = 0u;
        aurora::ShaderPtr       foliageShader;
        aurora::ShaderPtr       depthShader;
        aurora::ShaderPtr       cullResetShader;
        aurora::ShaderPtr       cullPopulateShader;

        aurora::BufferPtr       nearVertexBuffer;
        aurora::BufferPtr       nearIndexBuffer;
        aurora::BufferPtr       farVertexBuffer;
        aurora::BufferPtr       farIndexBuffer;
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

        std::unordered_map<Uuid, WorldGpuState> worlds;
        VegetationRenderStats                   stats;
    };

    // Main-thread extension source bridging IVegetationRenderAdaptor cell/wind/interactor updates into Aurora FramePackets.
    class VegetationRenderSource final : public aurora::ISceneRenderExtensionSource {
    public:
        explicit VegetationRenderSource(aurora::RenderFeatureId featureId) : id(featureId) {}
        ~VegetationRenderSource() override = default;

        void OnCellLoaded(const Uuid &worldId, const VegetationRenderCell &cell);
        void OnCellUnloaded(const Uuid &worldId, int32_t cellX, int32_t cellY);
        void OnRenderConfigChanged(const Uuid &worldId, const VegetationWindConfig &wind, const VegetationRenderConfig &config);
        void OnInteractorsUpdated(const Uuid &worldId, const std::vector<VegetationInteractor> &interactors);
        void RemoveWorld(const Uuid &worldId);
        void RequestRetire();

        bool HasPendingSync() const;

        std::optional<aurora::RendererError> Append(aurora::FramePacket &packet, const aurora::SceneExtensionSourceContext &context) override;

        std::shared_ptr<VegetationRenderFeature> GetFeature() const
        {
            return feature;
        }

    private:
        using CellKey = std::pair<int32_t, int32_t>;
        struct WorldTrack {
            VegetationWindConfig                    wind;
            VegetationRenderConfig                  config;
            std::vector<VegetationInteractor>       interactors;
            uint64_t                                latestRevision  = 0u;
            uint64_t                                sentRevision    = 0u;
            uint64_t                                emittedRevision = 0u;
            bool                                    needsFullSync   = true;
            std::map<CellKey, VegetationRenderCell> resident;
            std::vector<CellKey>                    pendingAdded;
            std::vector<CellKey>                    pendingRemoved;
        };

        aurora::RenderFeatureId                  id;
        aurora::RenderFeatureId                  registeredScene;
        uint64_t                                 hostEpoch   = 0u;
        uint64_t                                 deviceEpoch = 0u;
        aurora::ShaderResources                  shaders;
        std::shared_ptr<VegetationRenderFeature> feature;
        std::unordered_map<Uuid, WorldTrack>     worlds;
    };

    // IVegetationRenderAdaptor implementation forwarding plain-data cell/config events into VegetationRenderSource.
    class AuroraSceneVegetationAdaptor final : public IVegetationRenderAdaptor {
    public:
        explicit AuroraSceneVegetationAdaptor(std::weak_ptr<VegetationRenderSource> inSource) : source(std::move(inSource)) {}
        ~AuroraSceneVegetationAdaptor() override;

        void OnWorldAttached(const Uuid &inWorldId) override;
        void OnWorldDetached() override;
        void OnCellLoaded(const VegetationRenderCell &cell) override;
        void OnCellUnloaded(int32_t cellX, int32_t cellY) override;
        void OnRenderConfigChanged(const VegetationWindConfig &wind, const VegetationRenderConfig &config) override;
        void OnInteractorsUpdated(const std::vector<VegetationInteractor> &interactors) override;

    private:
        std::weak_ptr<VegetationRenderSource> source;
        Uuid                                  worldId;
    };

    // Core factory seam implementation registered by Vegetation.AuroraRender with VegetationRenderFactory.
    class AuroraSceneVegetationRenderFactory final : public VegetationRenderFactory::Impl {
    public:
        explicit AuroraSceneVegetationRenderFactory(std::weak_ptr<VegetationRenderSource> inSource) : source(std::move(inSource)) {}
        ~AuroraSceneVegetationRenderFactory() override = default;

        std::shared_ptr<IVegetationRenderAdaptor> CreateAdaptor() override
        {
            return std::make_shared<AuroraSceneVegetationAdaptor>(source);
        }

    private:
        std::weak_ptr<VegetationRenderSource> source;
    };

} // namespace sky::vegetation
