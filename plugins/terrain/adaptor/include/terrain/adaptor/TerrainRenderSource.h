//
// Created on 2026/12/25.
//

#pragma once

#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <terrain/adaptor/TerrainRenderFeature.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sky::terrain {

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
        using ViewportKey = std::pair<uint32_t, uint32_t>;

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
            uint64_t                                       emittedRevision    = 0u;
            bool                                           needsFullSync      = true;
            bool                                           pendingRemoveWorld = false;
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
        std::map<ViewportKey, Uuid>           boundViewports;
    };

} // namespace sky::terrain
