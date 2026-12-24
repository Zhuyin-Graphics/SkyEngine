//
// Created on 2026/12/23.
//

#include <core/async/Task.h>
#include <cstring>
#include <framework/interface/Interface.h>
#include <framework/world/World.h>
#include <gtest/gtest.h>
#include <memory>
#include <terrain/TerrainSystem.h>
#include <terrain/water/TerrainWaterBedProvider.h>
#include <vector>
#include <water/IWaterSession.h>
#include <water/WaterSession.h>
#include <water/body/OceanWaterBody.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/wave/GerstnerWaveSimulator.h>

using namespace sky;
using namespace sky::terrain;
using namespace sky::terrain::water;

namespace {
    TerrainAssetData MakeSlopedBeachTile()
    {
        TerrainAssetData data;
        data.meta.tileSize     = 8;
        data.meta.resolution   = 4.f; // 32 m x 32 m tile covering [0, 32] x [0, 32]
        data.meta.heightFormat = TerrainHeightFormat::R32_SFLOAT;
        data.meta.heightScale  = 1.f;
        data.meta.heightOffset = 0.f;
        data.meta.lodCount     = 1;

        const uint32_t     verts = data.meta.GetLodVertexSize(0); // 9
        std::vector<float> heights(static_cast<size_t>(verts) * verts, 0.f);
        for (uint32_t z = 0; z < verts; ++z) {
            for (uint32_t x = 0; x < verts; ++x) {
                // Slope linearly from y = -8 (x=0) to y = +4 (x=32).
                const float t = static_cast<float>(x) / static_cast<float>(verts - 1u);
                heights[static_cast<size_t>(z) * verts + x] = -8.f + 12.f * t;
            }
        }

        TerrainTilePayload tile;
        tile.coord = TerrainTileCoord{0, 0};
        TerrainLodPayload lod;
        lod.height.resize(heights.size() * sizeof(float));
        std::memcpy(lod.height.data(), heights.data(), lod.height.size());
        tile.lods.push_back(std::move(lod));
        data.tiles.push_back(std::move(tile));
        return data;
    }

    void SettleTerrain(TerrainSystem &system)
    {
        for (int i = 0; i < 64; ++i) {
            system.Tick(0.f);
            TaskExecutor::Get()->WaitForAll();
            system.Tick(0.f);
            if (system.GetPendingLoadCount() == 0 && system.GetLoadedTileCount() > 0)
                break;
        }
    }
} // namespace

TEST(TerrainWaterTest, SlopedBeachOverridesDepthExposesDryLandAndDetachesSafely)
{
    const auto beachData = MakeSlopedBeachTile();
    auto       terrain   = std::make_unique<TerrainSystem>();
    ASSERT_TRUE(terrain->Setup(beachData));
    terrain->SetStreamingEnabled(true);
    terrain->SetStreamingFocus(Vector3(16.f, 0.f, 16.f));
    terrain->SetStreamingRadii(32.f, 48.f);
    terrain->SetLoadBudget(4);
    SettleTerrain(*terrain);
    ASSERT_GT(terrain->GetLoadedTileCount(), 0u);

    sky::water::WaterConfig cfg;
    cfg.stepSeconds                     = 0.1;
    cfg.defaultOcean.seaLevel           = 0.f;
    cfg.defaultOcean.bedElevation       = -40.f;
    cfg.defaultOcean.fft.enabled        = false;
    cfg.defaultOcean.procedural.shoreline.enabled = false;
    cfg.defaultGerstner.waveCount       = 0;

    sky::water::WaterSession session;
    ASSERT_FALSE(session.Init(cfg, Uuid::Create(), 1));

    TerrainWaterBridge bridge;
    ASSERT_TRUE(bridge.Setup(session, terrain.get()));

    const auto retainedSnap = session.AcquireSnapshot();
    ASSERT_NE(retainedSnap, nullptr);

    sky::water::WaterSurfaceSample sample;
    // West side (x = 4): bed ~= -6.5 m -> depth ~= 6.5 m.
    ASSERT_FALSE(retainedSnap->SampleSurface({4.f, 0.f, 16.f}, sample));
    EXPECT_TRUE(sample.insideWaterBody);
    EXPECT_NEAR(sample.waterDepth, 6.5f, 0.25f);

    // East side (x = 28): bed ~= +2.5 m -> dry land above sea level 0.
    ASSERT_FALSE(retainedSnap->SampleSurface({28.f, 0.f, 16.f}, sample));
    EXPECT_FALSE(sample.insideWaterBody);
    EXPECT_FLOAT_EQ(sample.waterDepth, 0.f);

    // Outside terrain tile falls back to authored ocean bed depth (40 m).
    ASSERT_FALSE(retainedSnap->SampleSurface({128.f, 0.f, 128.f}, sample));
    EXPECT_TRUE(sample.insideWaterBody);
    EXPECT_NEAR(sample.waterDepth, 40.f, 1e-3f);

    // Detach and destroy TerrainSystem while retaining snapshot; queries must remain safe.
    bridge.Teardown();
    terrain.reset();

    ASSERT_FALSE(retainedSnap->SampleSurface({4.f, 0.f, 16.f}, sample));
    EXPECT_TRUE(sample.insideWaterBody);
    EXPECT_NEAR(sample.waterDepth, 40.f, 1e-3f);
}

TEST(TerrainWaterTest, OwnershipCheckedTeardownAndFailedSetupPreserveActiveBinding)
{
    auto makeFlatTile = [](float height) {
        TerrainAssetData data;
        data.meta.tileSize     = 8;
        data.meta.resolution   = 4.f;
        data.meta.heightFormat = TerrainHeightFormat::R32_SFLOAT;
        data.meta.heightScale  = 1.f;
        data.meta.heightOffset = 0.f;
        data.meta.lodCount     = 1;

        const uint32_t     verts = data.meta.GetLodVertexSize(0);
        std::vector<float> heights(static_cast<size_t>(verts) * verts, height);
        TerrainTilePayload tile;
        tile.coord = TerrainTileCoord{0, 0};
        TerrainLodPayload lod;
        lod.height.resize(heights.size() * sizeof(float));
        std::memcpy(lod.height.data(), heights.data(), lod.height.size());
        tile.lods.push_back(std::move(lod));
        data.tiles.push_back(std::move(tile));
        return data;
    };

    const auto makeReadyTerrain = [&](const TerrainAssetData &data) {
        auto terrain = std::make_unique<TerrainSystem>();
        if (!terrain->Setup(data))
            return std::unique_ptr<TerrainSystem>{};
        terrain->SetStreamingEnabled(true);
        terrain->SetStreamingFocus(Vector3(16.f, 0.f, 16.f));
        terrain->SetStreamingRadii(32.f, 48.f);
        terrain->SetLoadBudget(4);
        SettleTerrain(*terrain);
        return terrain;
    };

    const auto dataA    = makeFlatTile(-6.f);
    const auto dataB    = makeFlatTile(-11.f);
    auto       terrainA = makeReadyTerrain(dataA);
    auto       terrainB = makeReadyTerrain(dataB);
    ASSERT_NE(terrainA, nullptr);
    ASSERT_NE(terrainB, nullptr);
    ASSERT_GT(terrainA->GetLoadedTileCount(), 0u);
    ASSERT_GT(terrainB->GetLoadedTileCount(), 0u);

    // Session binding: stale bridgeA.Teardown() and failed bridgeB.Setup(session, nullptr) preserve bridgeB.
    {
        sky::water::WaterConfig cfg;
        cfg.stepSeconds                               = 0.1;
        cfg.defaultOcean.seaLevel                     = 0.f;
        cfg.defaultOcean.bedElevation                 = -40.f;
        cfg.defaultOcean.fft.enabled                  = false;
        cfg.defaultOcean.procedural.shoreline.enabled = false;
        cfg.defaultGerstner.waveCount                 = 0;

        sky::water::WaterSession session;
        ASSERT_FALSE(session.Init(cfg, Uuid::Create(), 1));

        TerrainWaterBridge bridgeA;
        TerrainWaterBridge bridgeB;
        ASSERT_TRUE(bridgeA.Setup(session, terrainA.get()));
        ASSERT_TRUE(bridgeB.Setup(session, terrainB.get()));

        bridgeA.Teardown();
        sky::water::WaterSurfaceSample sample;
        ASSERT_FALSE(session.AcquireSnapshot()->SampleSurface({16.f, 0.f, 16.f}, sample));
        EXPECT_NEAR(sample.waterDepth, 11.f, 0.25f);

        EXPECT_FALSE(bridgeB.Setup(session, nullptr));
        EXPECT_NE(bridgeB.GetProvider(), nullptr);
        ASSERT_FALSE(session.AcquireSnapshot()->SampleSurface({16.f, 0.f, 16.f}, sample));
        EXPECT_NEAR(sample.waterDepth, 11.f, 0.25f);

        bridgeB.Teardown();
        ASSERT_FALSE(session.AcquireSnapshot()->SampleSurface({16.f, 0.f, 16.f}, sample));
        EXPECT_NEAR(sample.waterDepth, 40.f, 1e-3f);
    }

    // World binding: stale bridgeA.Teardown() and failed bridgeB.Setup(world, nullptr) preserve bridgeB.
    {
        class FakeWorldProvider final : public sky::water::IWaterWorldProvider {
        public:
            sky::water::WaterResult<std::shared_ptr<sky::water::IWaterSession>> Resolve(const Uuid &) override
            {
                return sky::water::WaterError{sky::water::WaterErrorCode::NOT_READY, "unused"};
            }
            sky::water::WaterStatus BuildAuthoredRenderFrame(const Uuid &,
                                                             double,
                                                             const Vector3 *,
                                                             sky::water::WaterRenderFrame &) const override
            {
                return sky::water::WaterError{sky::water::WaterErrorCode::NOT_READY, "unused"};
            }
            sky::water::WaterStatus QueryWeatherBinding(const Uuid &, sky::water::WaterWeatherBinding &) const override
            {
                return sky::water::WaterError{sky::water::WaterErrorCode::NOT_READY, "unused"};
            }
            sky::water::WaterStatus SetBedHeightProvider(const Uuid                                               &worldId,
                                                         std::shared_ptr<const sky::water::IWaterBedHeightProvider> inProvider) override
            {
                if (worldId != expectedWorld)
                    return sky::water::WaterError{sky::water::WaterErrorCode::INVALID_ARGUMENT, "unexpected world"};
                active = std::move(inProvider);
                return {};
            }
            Uuid                                                       expectedWorld;
            std::shared_ptr<const sky::water::IWaterBedHeightProvider> active;
        };

        WorldPtr world(World::CreateWorld());
        ASSERT_NE(world, nullptr);

        FakeWorldProvider fakeProvider;
        fakeProvider.expectedWorld = world->GetRuntimeId();
        auto *iface                = Interface<sky::water::IWaterWorldProvider>::Get();
        auto *prev                 = iface->GetApi();
        iface->Register(fakeProvider);
        struct ProviderGuard {
            Interface<sky::water::IWaterWorldProvider> *ifacePtr = nullptr;
            sky::water::IWaterWorldProvider            *prevApi  = nullptr;
            ~ProviderGuard()
            {
                if (prevApi)
                    ifacePtr->Register(*prevApi);
                else
                    ifacePtr->UnRegister();
            }
        } guard{iface, prev};

        TerrainWaterBridge bridgeA;
        TerrainWaterBridge bridgeB;
        ASSERT_TRUE(bridgeA.Setup(*world, terrainA.get()));
        ASSERT_EQ(fakeProvider.active.get(), bridgeA.GetProvider().get());
        ASSERT_TRUE(bridgeB.Setup(*world, terrainB.get()));
        ASSERT_EQ(fakeProvider.active.get(), bridgeB.GetProvider().get());

        bridgeA.Teardown();
        EXPECT_EQ(fakeProvider.active.get(), bridgeB.GetProvider().get());

        EXPECT_FALSE(bridgeB.Setup(*world, nullptr));
        EXPECT_NE(bridgeB.GetProvider(), nullptr);
        EXPECT_EQ(fakeProvider.active.get(), bridgeB.GetProvider().get());

        bridgeB.Teardown();
        fakeProvider.active.reset();
    }
}

TEST(TerrainWaterTest, SharedPtrSessionSetupSurvivesSessionDestruction)
{
    const auto makeFlatTile = [](float height) {
        TerrainAssetData data;
        data.meta.tileSize     = 8;
        data.meta.resolution   = 4.f;
        data.meta.heightFormat = TerrainHeightFormat::R32_SFLOAT;
        data.meta.heightScale  = 1.f;
        data.meta.heightOffset = 0.f;
        data.meta.lodCount     = 1;

        const uint32_t     verts = data.meta.GetLodVertexSize(0);
        std::vector<float> heights(static_cast<size_t>(verts) * verts, height);
        TerrainTilePayload tile;
        tile.coord = TerrainTileCoord{0, 0};
        TerrainLodPayload lod;
        lod.height.resize(heights.size() * sizeof(float));
        std::memcpy(lod.height.data(), heights.data(), lod.height.size());
        tile.lods.push_back(std::move(lod));
        data.tiles.push_back(std::move(tile));
        return data;
    };

    const auto makeReadyTerrain = [&](const TerrainAssetData &data) {
        auto terrain = std::make_unique<TerrainSystem>();
        if (!terrain->Setup(data))
            return std::unique_ptr<TerrainSystem>{};
        terrain->SetStreamingEnabled(true);
        terrain->SetStreamingFocus(Vector3(16.f, 0.f, 16.f));
        terrain->SetStreamingRadii(32.f, 48.f);
        terrain->SetLoadBudget(4);
        SettleTerrain(*terrain);
        return terrain;
    };

    const auto makeConfig = []() {
        sky::water::WaterConfig cfg;
        cfg.stepSeconds                               = 0.1;
        cfg.defaultOcean.seaLevel                     = 0.f;
        cfg.defaultOcean.bedElevation                 = -40.f;
        cfg.defaultOcean.fft.enabled                  = false;
        cfg.defaultOcean.procedural.shoreline.enabled = false;
        cfg.defaultGerstner.waveCount                 = 0;
        return cfg;
    };

    const auto dataA    = makeFlatTile(-6.f);
    const auto dataB    = makeFlatTile(-11.f);
    const auto terrainA = makeReadyTerrain(dataA);
    const auto terrainB = makeReadyTerrain(dataB);
    ASSERT_NE(terrainA, nullptr);
    ASSERT_NE(terrainB, nullptr);
    ASSERT_GT(terrainA->GetLoadedTileCount(), 0u);
    ASSERT_GT(terrainB->GetLoadedTileCount(), 0u);

    // Explicit Teardown after session destruction must not touch freed session memory.
    {
        auto session = std::make_shared<sky::water::WaterSession>();
        ASSERT_FALSE(session->Init(makeConfig(), Uuid::Create(), 1));

        TerrainWaterBridge bridge;
        ASSERT_TRUE(bridge.Setup(session, terrainA.get()));

        sky::water::WaterSurfaceSample sample;
        const auto                     snap = session->AcquireSnapshot();
        ASSERT_NE(snap, nullptr);
        ASSERT_FALSE(snap->SampleSurface({16.f, 0.f, 16.f}, sample));
        EXPECT_TRUE(sample.insideWaterBody);
        EXPECT_NEAR(sample.waterDepth, 6.f, 0.25f);

        session.reset();
        ASSERT_FALSE(snap->SampleSurface({16.f, 0.f, 16.f}, sample));
        EXPECT_NEAR(sample.waterDepth, 6.f, 0.25f);

        bridge.Teardown();
        EXPECT_EQ(bridge.GetProvider(), nullptr);
        ASSERT_FALSE(snap->SampleSurface({16.f, 0.f, 16.f}, sample));
        EXPECT_NEAR(sample.waterDepth, 40.f, 1e-3f);
    }

    // Bridge destructor after session destruction must also exit cleanly.
    {
        auto session = std::make_shared<sky::water::WaterSession>();
        ASSERT_FALSE(session->Init(makeConfig(), Uuid::Create(), 1));

        TerrainWaterBridge bridge;
        ASSERT_TRUE(bridge.Setup(session, terrainA.get()));
        session.reset();
    }

    // Ownership-checked Teardown between two bridges bound via shared_ptr<IWaterSession>.
    {
        auto concreteSession = std::make_shared<sky::water::WaterSession>();
        ASSERT_FALSE(concreteSession->Init(makeConfig(), Uuid::Create(), 1));
        const std::shared_ptr<sky::water::IWaterSession> session = concreteSession;

        TerrainWaterBridge bridgeA;
        TerrainWaterBridge bridgeB;
        ASSERT_TRUE(bridgeA.Setup(session, terrainA.get()));
        ASSERT_TRUE(bridgeB.Setup(session, terrainB.get()));

        bridgeA.Teardown();
        sky::water::WaterSurfaceSample sample;
        ASSERT_FALSE(session->AcquireSnapshot()->SampleSurface({16.f, 0.f, 16.f}, sample));
        EXPECT_NEAR(sample.waterDepth, 11.f, 0.25f);

        EXPECT_FALSE(bridgeB.Setup(session, nullptr));
        EXPECT_NE(bridgeB.GetProvider(), nullptr);
        ASSERT_FALSE(session->AcquireSnapshot()->SampleSurface({16.f, 0.f, 16.f}, sample));
        EXPECT_NEAR(sample.waterDepth, 11.f, 0.25f);

        bridgeB.Teardown();
        EXPECT_EQ(bridgeB.GetProvider(), nullptr);
        ASSERT_FALSE(session->AcquireSnapshot()->SampleSurface({16.f, 0.f, 16.f}, sample));
        EXPECT_NEAR(sample.waterDepth, 40.f, 1e-3f);
    }
}

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
