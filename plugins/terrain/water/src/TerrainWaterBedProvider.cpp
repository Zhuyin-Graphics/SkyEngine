//
// Created on 2026/12/23.
//

#include <terrain/water/TerrainWaterBedProvider.h>

#include <cmath>
#include <framework/interface/Interface.h>
#include <framework/world/World.h>
#include <mutex>
#include <terrain/TerrainQuery.h>
#include <terrain/TerrainSystemInterface.h>
#include <water/IWaterSession.h>

namespace sky::terrain::water {
    TerrainWaterBedProvider::TerrainWaterBedProvider(const ITerrainSystem *inSystem) : system(inSystem)
    {
    }

    bool TerrainWaterBedProvider::QueryBedHeight(const Vector3 &worldPos, float &outBedHeight) const
    {
        std::shared_lock<std::shared_mutex> lock(mutex);
        if (!system)
            return false;
        float height = 0.f;
        if (!system->GetField().QueryHeight(worldPos, height) || !std::isfinite(height))
            return false;
        outBedHeight = height;
        return true;
    }

    void TerrainWaterBedProvider::Detach()
    {
        std::unique_lock<std::shared_mutex> lock(mutex);
        system = nullptr;
    }

    TerrainWaterBridge::~TerrainWaterBridge()
    {
        Teardown();
    }

    bool TerrainWaterBridge::Setup(World &world, const ITerrainSystem *terrain)
    {
        Teardown();
        if (!terrain)
            return false;
        auto *waterProvider = Interface<sky::water::IWaterWorldProvider>::Get()->GetApi();
        if (!waterProvider)
            return false;
        auto next = std::make_shared<TerrainWaterBedProvider>(terrain);
        const Uuid worldId = world.GetRuntimeId();
        if (waterProvider->SetBedHeightProvider(worldId, next))
            return false;
        provider   = std::move(next);
        boundWorld = worldId;
        return true;
    }

    bool TerrainWaterBridge::Setup(sky::water::IWaterSession &session, const ITerrainSystem *terrain)
    {
        Teardown();
        if (!terrain)
            return false;
        auto next = std::make_shared<TerrainWaterBedProvider>(terrain);
        session.SetBedHeightProvider(next);
        provider     = std::move(next);
        boundSession = &session;
        return true;
    }

    void TerrainWaterBridge::Teardown()
    {
        if (provider) {
            provider->Detach();
            provider.reset();
        }
        if (boundWorld) {
            if (auto *waterProvider = Interface<sky::water::IWaterWorldProvider>::Get()->GetApi())
                (void)waterProvider->SetBedHeightProvider(boundWorld, nullptr);
            boundWorld = Uuid{};
        }
        if (boundSession) {
            boundSession->SetBedHeightProvider(nullptr);
            boundSession = nullptr;
        }
    }
} // namespace sky::terrain::water
