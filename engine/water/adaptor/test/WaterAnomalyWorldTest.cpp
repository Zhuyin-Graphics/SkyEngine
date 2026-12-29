//
// Created on 2026/12/22.
//

#include <cmath>
#include <framework/interface/Interface.h>
#include <framework/world/Actor.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/WorldDesc.h>
#include <gtest/gtest.h>
#include <water/IWaterSession.h>
#include <water/body/OceanAnomaly.h>
#include <water/body/OceanWaterBody.h>
#include <water/world/WaterBodyComponents.h>
#include <water/world/WaterSystem.h>

using namespace sky;
using namespace sky::water;

namespace {
    class WaterAnomalyWorldTest : public testing::Test {
    protected:
        void SetUp() override
        {
            std::string error;
            ASSERT_TRUE(RegisterWaterWorld(error)) << error;
        }

        void TearDown() override
        {
            UnregisterWaterWorld();
        }

        WorldPtr CreateWorldWithWater()
        {
            WorldPtr  world(World::CreateWorld());
            WorldDesc desc;
            desc.subSystems.push_back({Name("Water"), {}, true});
            EXPECT_TRUE(world->Build(desc)) << world->GetLastError();
            return world;
        }

        std::shared_ptr<IWaterSession> ResolveSession(const World &world)
        {
            const auto  result  = Interface<IWaterWorldProvider>::Get()->GetApi()->Resolve(world.GetRuntimeId());
            const auto *session = std::get_if<std::shared_ptr<IWaterSession>>(&result);
            EXPECT_NE(session, nullptr);
            return session ? *session : nullptr;
        }
    };
} // namespace

TEST_F(WaterAnomalyWorldTest, OceanCreateBodyForwardsActorWorldOffsetToAllAnomalyCenters)
{
    auto  world = CreateWorldWithWater();
    auto *actor = world->CreateActor("OceanWithAnomalies");
    auto *xform = actor->GetComponent<TransformComponent>();
    ASSERT_NE(xform, nullptr);
    xform->SetWorldTranslation({120.f, 5.f, -80.f});

    auto *ocean = actor->AddComponent<OceanWaterComponent>();
    ASSERT_NE(ocean, nullptr);

    OceanWaterComponentData data;
    data.params.infinite                       = false;
    data.params.boundsMin                      = {-200.f, -50.f, -200.f};
    data.params.boundsMax                      = {200.f, 50.f, 200.f};
    data.params.procedural.whirlpool.enabled   = true;
    data.params.procedural.whirlpool.centerXZ  = {5.f, -3.f};

    OceanWhirlpoolFeature wp;
    wp.enabled  = true;
    wp.mode     = WhirlpoolMode::POLAR_FUNNEL;
    wp.centerXZ = {10.f, 20.f};
    data.params.whirlpools = {wp};

    OceanBreakingWaveFeature bw;
    bw.enabled  = true;
    bw.mode     = BreakingWaveMode::PLUNGING_RIBBON;
    bw.centerXZ = {-15.f, 35.f};
    data.params.breakingWaves = {bw};

    ASSERT_TRUE(ocean->SetSettings(data));

    const auto body = ocean->CreateBody(Uuid::Create());
    ASSERT_NE(body, nullptr);
    const auto &created = static_cast<const OceanWaterBody &>(*body).GetParams();

    EXPECT_FLOAT_EQ(created.boundsMin.x, -80.f);
    EXPECT_FLOAT_EQ(created.boundsMax.x, 320.f);
    EXPECT_FLOAT_EQ(created.boundsMin.z, -280.f);
    EXPECT_FLOAT_EQ(created.boundsMax.z, 120.f);

    EXPECT_FLOAT_EQ(created.procedural.whirlpool.centerXZ.x, 125.f);
    EXPECT_FLOAT_EQ(created.procedural.whirlpool.centerXZ.y, -83.f);

    ASSERT_EQ(created.whirlpools.size(), 1u);
    EXPECT_FLOAT_EQ(created.whirlpools[0].centerXZ.x, 130.f);
    EXPECT_FLOAT_EQ(created.whirlpools[0].centerXZ.y, -60.f);

    ASSERT_EQ(created.breakingWaves.size(), 1u);
    EXPECT_FLOAT_EQ(created.breakingWaves[0].centerXZ.x, 105.f);
    EXPECT_FLOAT_EQ(created.breakingWaves[0].centerXZ.y, -45.f);
}

TEST_F(WaterAnomalyWorldTest, TranslatingOceanActorRefreshesLiveSessionAnomalySampling)
{
    auto  world = CreateWorldWithWater();
    auto *actor = world->CreateActor("LiveOcean");
    auto *xform = actor->GetComponent<TransformComponent>();
    ASSERT_NE(xform, nullptr);
    xform->SetWorldTranslation({0.f, 0.f, 0.f});

    auto *ocean = actor->AddComponent<OceanWaterComponent>();
    ASSERT_NE(ocean, nullptr);

    OceanWaterComponentData data;
    data.params.seaLevel                       = 0.f;
    data.params.fft.enabled                    = false;
    data.gerstner.waveCount                    = 0;
    data.params.procedural.shoreline.enabled   = false;
    OceanWhirlpoolFeature wp;
    wp.enabled         = true;
    wp.mode            = WhirlpoolMode::POLAR_FUNNEL;
    wp.centerXZ        = {0.f, 0.f};
    wp.outerRadius     = 30.f;
    wp.coreRadius      = 3.f;
    wp.seamRadiusRatio = 0.78f;
    wp.drawdownDepth   = 6.f;
    wp.tangentialSpeed = 8.f;
    data.params.whirlpools = {wp};
    ASSERT_TRUE(ocean->SetSettings(data));

    std::string attachErr;
    ASSERT_TRUE(ocean->TryAttachToWorld(attachErr)) << attachErr;

    const uint64_t revBefore = ocean->GetConfigRevision();
    world->StartSimulation();
    world->Tick(0.05f);

    const auto session = ResolveSession(*world);
    ASSERT_NE(session, nullptr);

    WaterSurfaceSample sample;
    ASSERT_FALSE(session->AcquireSnapshot()->SampleSurface({6.f, 0.f, 0.f}, sample).has_value());
    EXPECT_LT(sample.surfaceHeight, -1.f);
    EXPECT_GT(std::abs(sample.velocity.z), 0.5f);

    ASSERT_FALSE(session->AcquireSnapshot()->SampleSurface({206.f, 0.f, 100.f}, sample).has_value());
    EXPECT_NEAR(sample.surfaceHeight, 0.f, 1e-3f);

    // Translate ocean Actor; ITransformEvent bumps GetConfigRevision and PreTick refreshes live session.
    xform->SetWorldTranslation({200.f, 0.f, 100.f});
    EXPECT_NE(ocean->GetConfigRevision(), revBefore);

    world->Tick(0.05f);
    const auto updated = session->AcquireSnapshot();
    ASSERT_NE(updated, nullptr);

    ASSERT_FALSE(updated->SampleSurface({6.f, 0.f, 0.f}, sample).has_value());
    EXPECT_NEAR(sample.surfaceHeight, 0.f, 1e-3f);

    ASSERT_FALSE(updated->SampleSurface({206.f, 0.f, 100.f}, sample).has_value());
    EXPECT_LT(sample.surfaceHeight, -1.f);
    EXPECT_GT(std::abs(sample.velocity.z), 0.5f);
}
