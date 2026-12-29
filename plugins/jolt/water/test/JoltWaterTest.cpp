//
// Created on 2026/12/23.
//

#include "JoltBackend.h"
#include <cmath>
#include <content/assets/ContentReflection.h>
#include <framework/interface/Interface.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/Actor.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>
#include <framework/world/WorldDesc.h>
#include <gtest/gtest.h>
#include <jolt/PhysicsMetadata.h>
#include <jolt/PhysicsSystem.h>
#include <jolt/components/PhysicsBodyComponent.h>
#include <jolt/water/JoltWaterBodyResolver.h>
#include <physics/PhysicsBackendRegistry.h>
#include <water/IWaterSession.h>
#include <water/assets/WaterArchive.h>
#include <water/world/WaterBodyComponents.h>
#include <water/world/WaterBuoyancyComponent.h>
#include <water/world/WaterSystem.h>
#ifdef JOLT_WATER_TEST_SHOWCASE
    #include <aurora/adaptor/AuroraReflection.h>
    #include <aurora/adaptor/assets/AuroraAssetReflection.h>
    #include <aurora/adaptor/components/CameraComponent.h>
    #include <aurora/adaptor/components/DirectLightComponent.h>
    #include <aurora/adaptor/components/EnvironmentComponent.h>
    #include <aurora/adaptor/components/StaticMeshComponent.h>
    #include <content/editor/WorldDocument.h>
    #include <editor/core/command/CommandService.h>
    #include <cstdlib>
    #include <filesystem>
    #include <framework/world/WorldSubSystemRegistry.h>
    #include <jolt/PhysicsSubSystemConfig.h>
    #include <weather/adaptor/EnvironmentComponent.h>
    #include <weather/assets/WeatherArchive.h>
    #include <weather/world/WeatherSystem.h>
#endif

using namespace sky;

TEST(JoltWaterTest, DynamicCrateFloatsDampsVelocityAndEmitsWakeDisturbances)
{
    WorldPtr world(World::CreateWorld());
    bool     registeredBackend = false;
    bool     registeredWater   = false;
    bool     registeredBridge  = false;
    struct CleanupGuard {
        WorldPtr &worldRef;
        bool     &backend;
        bool     &water;
        bool     &bridge;
        ~CleanupGuard()
        {
            worldRef = nullptr;
            if (bridge)
                phy::UnregisterJoltWaterBridge();
            if (water)
                water::UnregisterWaterWorld();
            if (backend)
                phy::PhysicsBackendRegistry::Get().Unregister();
        }
    } guard{world, registeredBackend, registeredWater, registeredBridge};

    ASSERT_TRUE(phy::PhysicsBackendRegistry::Get().Register(std::make_unique<phy::JoltBackend>()));
    registeredBackend = true;
    std::string error;
    ASSERT_TRUE(water::RegisterWaterWorld(error)) << error;
    registeredWater = true;
    ASSERT_TRUE(phy::RegisterJoltWaterBridge());
    registeredBridge = true;

    WorldDesc desc;
    desc.subSystems.push_back({Name("Water"), {}, true});
    ASSERT_TRUE(world->Build(desc)) << world->GetLastError();

    auto *physSystem = phy::AttachPhysicsSystem(*world);
    ASSERT_NE(physSystem, nullptr);
    ASSERT_NE(physSystem->GetWorld(), nullptr);

    const auto oceanActor = world->CreateActor("CalmOcean");
    auto      *ocean      = oceanActor->AddComponent<water::OceanWaterComponent>();
    water::OceanWaterComponentData oceanData;
    oceanData.params.seaLevel                = 0.f;
    oceanData.params.fft.enabled             = false;
    oceanData.params.procedural.shoreline.enabled = false;
    oceanData.gerstner.waveCount             = 0;
    oceanData.enableWaveParticles            = true;
    ASSERT_TRUE(ocean->SetSettings(oceanData));
    ASSERT_TRUE(ocean->TryAttachToWorld(error)) << error;

    const auto crateActor = world->CreateActor("FloatingCrate");
    auto      *xform      = crateActor->GetComponent<TransformComponent>();
    ASSERT_NE(xform, nullptr);
    xform->SetWorldTranslation({0.f, 1.5f, 0.f});

    auto *body = crateActor->AddComponent<phy::PhysicsBodyComponent>();
    ASSERT_TRUE(body->SetKind(phy::BodyKind::Dynamic));
    ASSERT_TRUE(body->SetMass(100.f));
    phy::ShapeDesc box;
    box.type        = phy::ShapeType::Box;
    box.halfExt = {0.5f, 0.5f, 0.5f};
    ASSERT_TRUE(body->SetShape(box));
    ASSERT_TRUE(static_cast<ComponentBase *>(body)->TryAttachToWorld(error)) << error;
    ASSERT_TRUE(phy::IsValid(body->GetObjectId()));

    // No manual BindPhysicsBody: relies on JoltWaterBodyResolver registered via Interface.
    auto *buoy = crateActor->AddComponent<water::WaterBuoyancyComponent>();
    water::WaterBuoyancyComponentData buoyData;
    buoyData.buoyancy.linearDrag = 2.0f;
    buoyData.buoyancy.angularDrag = 1.5f;
    buoyData.wake.minRelativeSpeed = 0.5f;
    ASSERT_TRUE(buoy->SetSettings(buoyData));
    ASSERT_TRUE(buoy->TryAttachToWorld(error)) << error;

    ASSERT_TRUE(physSystem->GetWorld()->SetBodyVelocity(body->GetObjectId(), {3.f, 0.f, 0.f}, {0.f, 0.5f, 0.f}));

    world->StartSimulation();
    bool sawWakeWave = false;
    for (int i = 0; i < 180; ++i) {
        world->Tick(1.f / 60.f);
        if (!sawWakeWave && buoy->GetWakeEmitterState().emittedCount > 0u) {
            const auto res = Interface<water::IWaterWorldProvider>::Get()->GetApi()->Resolve(world->GetRuntimeId());
            if (const auto *sess = std::get_if<std::shared_ptr<water::IWaterSession>>(&res); sess && *sess) {
                water::WaterSurfaceSample s;
                if (!(*sess)->AcquireSnapshot()->SampleSurface(xform->GetWorldTransform().translation, s) &&
                    std::abs(s.surfaceHeight) > 0.005f) {
                    sawWakeWave = true;
                }
            }
        }
    }

    Transform finalTrs;
    Vector3   finalLin{};
    Vector3   finalAng{};
    ASSERT_TRUE(physSystem->GetWorld()->GetBodyTransform(body->GetObjectId(), finalTrs));
    ASSERT_TRUE(physSystem->GetWorld()->GetBodyVelocity(body->GetObjectId(), finalLin, finalAng));
    EXPECT_TRUE(std::isfinite(finalTrs.translation.y));
    EXPECT_GT(finalTrs.translation.y, -2.5f);
    EXPECT_LT(finalTrs.translation.y, 1.5f);
    EXPECT_LT(finalLin.x, 2.5f);
    EXPECT_GT(buoy->GetWakeEmitterState().emittedCount, 0u);
    EXPECT_TRUE(sawWakeWave);
}

#ifdef JOLT_WATER_TEST_SHOWCASE
TEST(JoltWaterTest, ShowcasePhysicsBuoyancyFftWorldSavesReloadsAndSimulates)
{
    ASSERT_TRUE(phy::PhysicsBackendRegistry::Get().Register(std::make_unique<phy::JoltBackend>()));
    std::string error;
    ASSERT_TRUE(water::RegisterWaterWorld(error)) << error;
    ASSERT_TRUE(weather::RegisterWeatherWorld(error)) << error;
    ASSERT_TRUE(phy::RegisterJoltWaterBridge());

    WorldSubSystemRegistration physReg;
    physReg.configType        = TypeInfoObj<phy::PhysicsSubSystemConfig>::Get()->RtInfo();
    physReg.makeDefaultConfig = [] { return Any(std::in_place_type<phy::PhysicsSubSystemConfig>); };
    physReg.validate          = [](const Any &config, std::string &why) {
        phy::PhysicsWorldDesc  desc;
        phy::PhysicsStepConfig step;
        const auto             status = config ? (config.GetAsConst<phy::PhysicsSubSystemConfig>()
                                                      ? config.GetAsConst<phy::PhysicsSubSystemConfig>()->MakeSettings(desc, step)
                                                      : phy::PhysicsStatus{phy::PhysicsError::InvalidArgument, "Unexpected Physics config type"})
                                               : phy::PhysicsSubSystemConfig{}.MakeSettings(desc, step);
        why                           = status.message;
        return static_cast<bool>(status);
    };
    physReg.factory = [](World &, const Any &config) -> std::unique_ptr<IWorldSubSystem> {
        phy::PhysicsWorldDesc  desc;
        phy::PhysicsStepConfig step;
        const auto             status = config ? (config.GetAsConst<phy::PhysicsSubSystemConfig>()
                                                      ? config.GetAsConst<phy::PhysicsSubSystemConfig>()->MakeSettings(desc, step)
                                                      : phy::PhysicsStatus{phy::PhysicsError::InvalidArgument, "Unexpected Physics config type"})
                                               : phy::PhysicsSubSystemConfig{}.MakeSettings(desc, step);
        if (!status)
            return nullptr;
        auto system = std::make_unique<phy::PhysicsSystem>();
        if (!system->Init(desc))
            return nullptr;
        system->SetStepConfig(step);
        return system;
    };
    ASSERT_TRUE(WorldSubSystemRegistry::Get().Register(Name(phy::PHYSICS_SYSTEM_NAME.data()), std::move(physReg)));

    struct CleanupGuard {
        ~CleanupGuard()
        {
            WorldSubSystemRegistry::Get().Unregister(Name(phy::PHYSICS_SYSTEM_NAME.data()));
            phy::UnregisterJoltWaterBridge();
            weather::UnregisterWeatherWorld();
            water::UnregisterWaterWorld();
            phy::PhysicsBackendRegistry::Get().Unregister();
        }
    } guard;

    const auto meshCoastalIsland = Uuid::CreateFromString("A1100001-0000-4000-8000-000000000001");
    const auto meshSeaStacks     = Uuid::CreateFromString("A1100001-0000-4000-8000-000000000002");
    const auto meshBuoy          = Uuid::CreateFromString("A1100001-0000-4000-8000-000000000007");
    const auto meshRaft          = Uuid::CreateFromString("A1100001-0000-4000-8000-000000000008");

    const auto matSand = Uuid::CreateFromString("C3300001-0000-4000-8000-000000000001");
    const auto matRock = Uuid::CreateFromString("C3300001-0000-4000-8000-000000000002");
    const auto matBuoy = Uuid::CreateFromString("C3300001-0000-4000-8000-000000000004");
    const auto matRaft = Uuid::CreateFromString("C3300001-0000-4000-8000-000000000005");

    const auto tempPath = std::filesystem::temp_directory_path() / ("water-2b-showcase-" + Uuid::Create().ToString() + ".world");
    editor::WorldDocument  document(tempPath.string(), editor::WorldDocument::Access::LEGACY_EDITABLE);
    editor::CommandService commands;
    ASSERT_TRUE(commands.Execute(document.MakeSubSystemEnabledCommand("Water", true)));
    ASSERT_TRUE(commands.Execute(document.MakeSubSystemEnabledCommand("Weather", true)));
    ASSERT_TRUE(commands.Execute(document.MakeSubSystemEnabledCommand("Physics", true)));

    World *w = document.GetWorld();
    ASSERT_NE(w, nullptr);

    // Camera looking across buoyant rafts & drop buoy toward coastal island.
    {
        auto       *camActor = w->CreateActor("MainCamera");
        const Vector3 eye{0.f, 10.f, 28.f};
        const Vector3 target{0.f, 0.f, 4.f};
        const float   dx    = target.x - eye.x;
        const float   dy    = target.y - eye.y;
        const float   dz    = target.z - eye.z;
        const float   horiz = std::sqrt(dx * dx + dz * dz);
        const float   yaw   = std::atan2(-dx, -dz);
        const float   pitch = std::atan2(-dy, std::max(horiz, 1e-4f));
        if (auto *tr = camActor->GetComponent<TransformComponent>()) {
            tr->SetWorldTranslation(eye);
            tr->SetWorldRotation(Quaternion(yaw, Vector3{0.f, 1.f, 0.f}) * Quaternion(-pitch, Vector3{1.f, 0.f, 0.f}));
        }
        auto *cam = camActor->AddComponent<aurora::CameraComponent>();
        cam->SetFov(1.0471976f);
        cam->SetNearZ(0.25f);
        cam->SetFarZ(2500.f);
    }

    // Sun & Weather Sky
    {
        auto *sunActor = w->CreateActor("SunLight");
        if (auto *tr = sunActor->GetComponent<TransformComponent>())
            tr->SetWorldRotation(Quaternion(-0.38f, Vector3{1.f, 0.f, 0.f}) * Quaternion(0.55f, Vector3{0.f, 1.f, 0.f}));
        auto *sun = sunActor->AddComponent<aurora::DirectLightComponent>();
        sun->SetColor({1.f, 0.93f, 0.80f});
        sun->SetIntensity(4.2f);
        sun->SetCastShadow(true);

        auto *envActor  = w->CreateActor("SceneEnvironment");
        auto *auroraEnv = envActor->AddComponent<aurora::EnvironmentComponent>();
        auroraEnv->SetHdr(true);
        auroraEnv->SetToneMap(aurora::RenderToneMapMode::ACES_FITTED);

        auto *weatherEnv = envActor->AddComponent<weather::EnvironmentComponent>();
        auto  ws         = weatherEnv->GetSettings();
        ws.skyEnabled            = true;
        ws.values.sky.horizon    = {0.68f, 0.81f, 0.95f};
        ws.values.sky.zenith     = {0.13f, 0.32f, 0.72f};
        ws.values.clouds.wind    = {6.f, 0.f, 3.f};
        ws.values.clouds.coverage = 0.28f;
        ws.celestial.enabled     = true;
        ws.celestial.hour        = 15.5f;
        weatherEnv->SetSettings(ws);
    }

    const auto addStaticMesh = [&](const char *name, const Vector3 &pos, const Uuid &mesh, const Uuid &mat) -> Actor * {
        auto *actor = w->CreateActor(name);
        if (auto *tr = actor->GetComponent<TransformComponent>())
            tr->SetWorldTranslation(pos);
        auto *sm = actor->AddComponent<aurora::StaticMeshComponent>();
        sm->SetMeshUuid(mesh);
        sm->SetMaterialUuid(mat);
        return actor;
    };

    addStaticMesh("CoastalIsland", {0.f, 0.f, -6.f}, meshCoastalIsland, matSand);
    addStaticMesh("SeaStacks", {-15.f, 0.f, 2.f}, meshSeaStacks, matRock);

    // Phase 2A authorable FFT Ocean + Wave Particles
    {
        auto *oceanActor = w->CreateActor("Ocean");
        auto *ocean      = oceanActor->AddComponent<water::OceanWaterComponent>();
        water::OceanWaterComponentData oceanData;
        oceanData.params.seaLevel                    = 0.f;
        oceanData.params.bedElevation                = -45.f;
        oceanData.params.fft.enabled                 = true;
        oceanData.params.fft.fetchMeters             = 90000.f;
        oceanData.params.fft.amplitudeScale          = 1.25f;
        oceanData.params.fft.choppiness              = 1.15f;
        oceanData.params.fft.foamScale               = 2.8f;
        oceanData.params.wavelet.enabled             = true;
        oceanData.params.procedural.current          = {true, {0.45f, 0.15f}, 0.05f};
        oceanData.params.procedural.breakingWave     = {true, 0.45f, 0.25f, 0.65f};
        oceanData.enableWaveParticles                = true;
        oceanData.gerstner.waveCount                 = 4;
        oceanData.gerstner.waves[0]                  = {31.f, 0.36f, 0.36f, 0.28f, 1.0f, 0.0f};
        oceanData.gerstner.waves[1]                  = {17.3f, 0.19f, 0.30f, -0.82f, 1.12f, 0.6f};
        oceanData.gerstner.waves[2]                  = {8.9f, 0.09f, 0.22f, 1.43f, 1.24f, 1.3f};
        oceanData.gerstner.waves[3]                  = {4.7f, 0.04f, 0.18f, -2.11f, 1.35f, 2.1f};
        oceanData.geometry                           = water::InfiniteOceanMeshSettings{2048.f, 7u, 32u, 2.2f, true};
        oceanData.shading.reflection.roughness       = 0.045f;
        oceanData.shading.reflection.ssrIntensity    = 0.72f;
        oceanData.shading.foam.crestFoamScale        = 0.95f;
        oceanData.shading.foam.shorelineFoamWidth    = 2.6f;
        oceanData.shading.refraction.clarityDistance = 8.5f;
        ASSERT_TRUE(ocean->SetSettings(oceanData));
    }

    const auto addBuoyantRaft = [&](const char *name, const Vector3 &pos, float mass) {
        auto *actor = addStaticMesh(name, pos, meshRaft, matRaft);
        auto *body  = actor->AddComponent<phy::PhysicsBodyComponent>();
        ASSERT_TRUE(body->SetKind(phy::BodyKind::Dynamic));
        ASSERT_TRUE(body->SetMass(mass));
        phy::ShapeDesc box;
        box.type    = phy::ShapeType::Box;
        box.halfExt = {1.2f, 0.25f, 0.8f};
        ASSERT_TRUE(body->SetShape(box));

        auto *buoy = actor->AddComponent<water::WaterBuoyancyComponent>();
        water::WaterBuoyancyComponentData bd;
        bd.pontoonCount          = 4u;
        bd.pontoons[0]           = {{-1.0f, -0.15f, -0.65f}, 0.35f, 1.f};
        bd.pontoons[1]           = {{1.0f, -0.15f, -0.65f}, 0.35f, 1.f};
        bd.pontoons[2]           = {{-1.0f, -0.15f, 0.65f}, 0.35f, 1.f};
        bd.pontoons[3]           = {{1.0f, -0.15f, 0.65f}, 0.35f, 1.f};
        bd.buoyancy.linearDrag   = 2.2f;
        bd.buoyancy.angularDrag  = 1.8f;
        bd.wake.minRelativeSpeed = 0.5f;
        ASSERT_TRUE(buoy->SetSettings(bd));
    };

    addBuoyantRaft("BuoyantRaft_Drop", {-1.f, 3.0f, 12.f}, 120.f);
    addBuoyantRaft("BuoyantRaft_Bay", {6.5f, 0.8f, 13.f}, 140.f);

    // Buoyancy drop buoy
    {
        auto *actor = addStaticMesh("BuoyantBuoy_Drop", {-5.5f, 3.6f, 15.f}, meshBuoy, matBuoy);
        auto *body  = actor->AddComponent<phy::PhysicsBodyComponent>();
        ASSERT_TRUE(body->SetKind(phy::BodyKind::Dynamic));
        ASSERT_TRUE(body->SetMass(60.f));
        phy::ShapeDesc box;
        box.type    = phy::ShapeType::Box;
        box.halfExt = {0.5f, 0.7f, 0.5f};
        ASSERT_TRUE(body->SetShape(box));

        auto *buoy = actor->AddComponent<water::WaterBuoyancyComponent>();
        water::WaterBuoyancyComponentData bd;
        bd.pontoonCount          = 4u;
        bd.pontoons[0]           = {{-0.4f, -0.25f, -0.4f}, 0.35f, 1.f};
        bd.pontoons[1]           = {{0.4f, -0.25f, -0.4f}, 0.35f, 1.f};
        bd.pontoons[2]           = {{-0.4f, -0.25f, 0.4f}, 0.35f, 1.f};
        bd.pontoons[3]           = {{0.4f, -0.25f, 0.4f}, 0.35f, 1.f};
        bd.buoyancy.linearDrag   = 2.2f;
        bd.buoyancy.angularDrag  = 1.8f;
        bd.wake.minRelativeSpeed = 0.5f;
        ASSERT_TRUE(buoy->SetSettings(bd));
    }

    // Kinematic surface drifter reference buoy
    {
        auto *actor   = addStaticMesh("DrifterBuoy_Ref", {-10.5f, 0.f, 12.f}, meshBuoy, matBuoy);
        auto *drifter = actor->AddComponent<water::WaterSurfaceDrifterComponent>();
        auto  dd      = drifter->GetSettings();
        dd.driftScale     = 1.f;
        dd.normalBlend    = 0.85f;
        dd.verticalOffset = 0.f;
        ASSERT_TRUE(drifter->SetSettings(dd));
    }

    ASSERT_TRUE(document.Save()) << document.GetLastError();

    if (const char *exportDir = std::getenv("SKY_WATER_SHOWCASE_OUT"); exportDir && *exportDir) {
        std::error_code ec;
        std::filesystem::create_directories(exportDir, ec);
        const auto dst = std::filesystem::path(exportDir) / "05_physics_buoyancy_fft.world";
        EXPECT_TRUE(std::filesystem::copy_file(tempPath, dst, std::filesystem::copy_options::overwrite_existing, ec)) << ec.message();
    }

    editor::WorldDocument reloaded(tempPath.string(), editor::WorldDocument::Access::LEGACY_EDITABLE);
    ASSERT_TRUE(reloaded.Load()) << reloaded.GetLastError();
    auto play = reloaded.CreatePlayWorld();
    ASSERT_TRUE(play) << reloaded.GetLastError();

    auto findActor = [&](const char *name) -> Actor * {
        for (const auto &a : play->GetActors()) {
            if (a && a->GetName() == name)
                return a.get();
        }
        return nullptr;
    };

    play->StartSimulation();
    for (int i = 0; i < 240; ++i)
        play->Tick(1.f / 60.f);

    for (const char *name : {"BuoyantRaft_Drop", "BuoyantBuoy_Drop"}) {
        auto *actor = findActor(name);
        ASSERT_NE(actor, nullptr) << name;
        const auto pos = actor->GetComponent<TransformComponent>()->GetWorldTransform().translation;
        EXPECT_TRUE(std::isfinite(pos.y)) << name;
        EXPECT_GT(pos.y, -2.5f) << name;
        EXPECT_LT(pos.y, 2.5f) << name;
        auto *buoy = actor->GetComponent<water::WaterBuoyancyComponent>();
        ASSERT_NE(buoy, nullptr) << name;
        EXPECT_GT(buoy->GetWakeEmitterState().emittedCount, 0u) << name;
    }

    play->StopSimulation();
    play = nullptr;
    std::error_code rmEc;
    EXPECT_TRUE(std::filesystem::remove(tempPath, rmEc));
}
#endif

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    auto *ctx = SerializationContext::Get();
    sky::content::RegisterContentAssets(ctx);
    water::RegisterWaterMetadata(ctx);
    water::ReflectWaterBodyComponents(ctx);
    phy::RegisterPhysicsMetadata(ctx);
    phy::PhysicsBodyComponent::Reflect(ctx);
#ifdef JOLT_WATER_TEST_SHOWCASE
    aurora::RegisterAuroraAssetTypes(ctx);
    aurora::RegisterAuroraRuntimeTypes(ctx);
    weather::RegisterWeatherMetadata(ctx);
    weather::EnvironmentComponent::Reflect(ctx);
#endif
    return RUN_ALL_TESTS();
}
