//
// Created on 2026/12/23.
//

#pragma once

#include <core/util/Uuid.h>
#include <memory>
#include <shared_mutex>
#include <water/WaterBedHeight.h>

namespace sky {
    class World;
} // namespace sky

namespace sky::terrain {
    class ITerrainSystem;
} // namespace sky::terrain

namespace sky::water {
    class IWaterSession;
} // namespace sky::water

namespace sky::terrain::water {
    // Thread-safe bed-height adapter; Detach() prevents retained snapshots from touching a destroyed TerrainSystem.
    class TerrainWaterBedProvider final : public sky::water::IWaterBedHeightProvider {
    public:
        explicit TerrainWaterBedProvider(const ITerrainSystem *inSystem);

        bool QueryBedHeight(const Vector3 &worldPos, float &outBedHeight) const override;
        void Detach();

    private:
        mutable std::shared_mutex mutex;
        const ITerrainSystem     *system = nullptr;
    };

    class TerrainWaterBridge {
    public:
        TerrainWaterBridge() = default;
        ~TerrainWaterBridge();

        TerrainWaterBridge(const TerrainWaterBridge &)            = delete;
        TerrainWaterBridge &operator=(const TerrainWaterBridge &) = delete;

        bool Setup(World &world, const ITerrainSystem *terrain);
        bool Setup(std::shared_ptr<sky::water::IWaterSession> session, const ITerrainSystem *terrain);
        // Caller must keep session alive until Teardown() or bridge destruction.
        bool Setup(sky::water::IWaterSession &session, const ITerrainSystem *terrain);
        void Teardown();

        std::shared_ptr<TerrainWaterBedProvider> GetProvider() const { return provider; }

    private:
        std::shared_ptr<TerrainWaterBedProvider> provider;
        Uuid                                     boundWorld;
        std::weak_ptr<sky::water::IWaterSession> boundSessionWeak;
        sky::water::IWaterSession               *boundSession = nullptr;
    };
} // namespace sky::terrain::water
