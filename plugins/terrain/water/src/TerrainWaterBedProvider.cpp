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
        if (!terrain)
            return false;
        auto *waterProvider = Interface<sky::water::IWaterWorldProvider>::Get()->GetApi();
        if (!waterProvider)
            return false;
        auto       next    = std::make_shared<TerrainWaterBedProvider>(terrain);
        const Uuid worldId = world.GetRuntimeId();
        if (waterProvider->SetBedHeightProvider(worldId, next))
            return false;

        auto prev = std::move(provider);
        if (prev)
            prev->Detach();
        if (boundWorld && boundWorld != worldId)
            (void)waterProvider->ClearBedHeightProviderIfMatch(boundWorld, prev);
        if (const auto lockedSession = boundSessionWeak.lock())
            lockedSession->ClearBedHeightProviderIfMatch(prev);
        if (boundSession)
            boundSession->ClearBedHeightProviderIfMatch(prev);

        provider   = std::move(next);
        boundWorld = worldId;
        boundSessionWeak.reset();
        boundSession = nullptr;
        return true;
    }

    bool TerrainWaterBridge::Setup(std::shared_ptr<sky::water::IWaterSession> session, const ITerrainSystem *terrain)
    {
        if (!session || !terrain)
            return false;
        auto next = std::make_shared<TerrainWaterBedProvider>(terrain);
        session->SetBedHeightProvider(next);

        auto prev = std::move(provider);
        if (prev)
            prev->Detach();
        if (boundWorld) {
            if (auto *waterProvider = Interface<sky::water::IWaterWorldProvider>::Get()->GetApi())
                (void)waterProvider->ClearBedHeightProviderIfMatch(boundWorld, prev);
        }
        if (const auto lockedSession = boundSessionWeak.lock(); lockedSession && lockedSession != session)
            lockedSession->ClearBedHeightProviderIfMatch(prev);
        if (boundSession && boundSession != session.get())
            boundSession->ClearBedHeightProviderIfMatch(prev);

        provider         = std::move(next);
        boundWorld       = Uuid{};
        boundSessionWeak = std::move(session);
        boundSession     = nullptr;
        return true;
    }

    bool TerrainWaterBridge::Setup(sky::water::IWaterSession &session, const ITerrainSystem *terrain)
    {
        if (!terrain)
            return false;
        auto next = std::make_shared<TerrainWaterBedProvider>(terrain);
        session.SetBedHeightProvider(next);

        auto prev = std::move(provider);
        if (prev)
            prev->Detach();
        if (boundWorld) {
            if (auto *waterProvider = Interface<sky::water::IWaterWorldProvider>::Get()->GetApi())
                (void)waterProvider->ClearBedHeightProviderIfMatch(boundWorld, prev);
        }
        if (const auto lockedSession = boundSessionWeak.lock(); lockedSession && lockedSession.get() != &session)
            lockedSession->ClearBedHeightProviderIfMatch(prev);
        if (boundSession && boundSession != &session)
            boundSession->ClearBedHeightProviderIfMatch(prev);

        provider   = std::move(next);
        boundWorld = Uuid{};
        boundSessionWeak.reset();
        boundSession = &session;
        return true;
    }

    void TerrainWaterBridge::Teardown()
    {
        auto prev = std::move(provider);
        if (prev)
            prev->Detach();
        if (boundWorld) {
            if (auto *waterProvider = Interface<sky::water::IWaterWorldProvider>::Get()->GetApi())
                (void)waterProvider->ClearBedHeightProviderIfMatch(boundWorld, prev);
            boundWorld = Uuid{};
        }
        if (const auto lockedSession = boundSessionWeak.lock())
            lockedSession->ClearBedHeightProviderIfMatch(prev);
        boundSessionWeak.reset();
        if (boundSession) {
            boundSession->ClearBedHeightProviderIfMatch(prev);
            boundSession = nullptr;
        }
    }
} // namespace sky::terrain::water
