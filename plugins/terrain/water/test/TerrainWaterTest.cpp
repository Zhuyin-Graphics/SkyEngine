//
// Created on 2026/12/23.
//

#include <core/async/Task.h>
#include <cstring>
#include <gtest/gtest.h>
#include <memory>
#include <terrain/TerrainSystem.h>
#include <terrain/water/TerrainWaterBedProvider.h>
#include <vector>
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
    // West side (x = 4): bed ≈ -6.5 m -> depth ≈ 6.5 m.
    ASSERT_FALSE(retainedSnap->SampleSurface({4.f, 0.f, 16.f}, sample));
    EXPECT_TRUE(sample.insideWaterBody);
    EXPECT_NEAR(sample.waterDepth, 6.5f, 0.25f);

    // East side (x = 28): bed ≈ +2.5 m -> dry land above sea level 0.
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

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
