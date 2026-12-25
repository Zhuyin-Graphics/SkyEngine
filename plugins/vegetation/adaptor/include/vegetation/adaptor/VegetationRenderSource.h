//
// Created on 2026/12/25.
//

#pragma once

#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <vegetation/adaptor/VegetationRenderFeature.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sky::vegetation {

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
        using CellKey     = std::pair<int32_t, int32_t>;
        using ViewportKey = std::pair<uint32_t, uint32_t>;

        struct WorldTrack {
            VegetationWindConfig                    wind;
            VegetationRenderConfig                  config;
            std::vector<VegetationInteractor>       interactors;
            uint64_t                                latestRevision  = 0u;
            uint64_t                                sentRevision    = 0u;
            uint64_t                                emittedRevision    = 0u;
            bool                                    needsFullSync      = true;
            bool                                    pendingRemoveWorld = false;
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
        std::map<ViewportKey, Uuid>              boundViewports;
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
