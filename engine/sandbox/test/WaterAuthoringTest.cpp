//
// Created on 2026/12/18.
//
#include "ReflectionTestEnvironment.h"

#include <aurora/adaptor/components/CameraComponent.h>
#include <aurora/adaptor/components/DirectLightComponent.h>
#include <aurora/adaptor/components/EnvironmentComponent.h>
#include <aurora/adaptor/components/StaticMeshComponent.h>
#include <cmath>
#include <content/editor/WorldDocument.h>
#include <core/math/Transform.h>
#include <cstdlib>
#include <editor/core/extension/ComponentEditorRegistry.h>
#include <editor/widgets/ReflectedFormView.h>
#include <filesystem>
#include <framework/world/TransformComponent.h>
#include <water/adaptor/WaterFrameEvaluator.h>
#include <water/assets/WaterArchive.h>
#include <water/world/WaterBodyComponents.h>
#include <water/world/WaterSystem.h>
#include <weather/adaptor/EnvironmentComponent.h>
#include <weather/world/WeatherSystem.h>

using namespace sky;
using namespace sky::editor;
using namespace sky::water;

namespace {
    const auto *metadata = test::AddReflectionEnvironment([] {
        auto *context = SerializationContext::Get();
        RegisterWaterMetadata(context);
        ReflectWaterBodyComponents(context);
    });

    PropertyField *FindField(std::vector<PropertyField> &fields, const std::string &path)
    {
        for (auto &field : fields) {
            if (field.path == path)
                return &field;
            if (auto *found = FindField(field.children, path))
                return found;
        }
        return nullptr;
    }

    void BindComponent(ReflectedFormView &view, ComponentBase &component)
    {
        view.Bind({component.GetPersistentData(), GetTypeNode(component.GetPersistentDataType()->registeredId)});
        view.Form().SetEditCommandFactory(
            [&component](const PropertyDescriptor &property, Any value) { return MakePersistentDataEditCommand(component, property, value); });
    }

    void Edit(ReflectedFormView &view, const std::string &path, Any value)
    {
        view.Refresh();
        ASSERT_EQ(view.Form().GetSections().size(), 1u);
        auto *field = FindField(view.Form().GetSections().front().fields, path);
        ASSERT_NE(field, nullptr) << path;
        EXPECT_TRUE(view.Form().Edit(*field, std::move(value), view.Commands())) << path;
    }

    class WaterAuthoring : public testing::Test {
        void SetUp() override
        {
            std::string error;
            ASSERT_TRUE(RegisterWaterWorld(error)) << error;
        }
        void TearDown() override
        {
            UnregisterWaterWorld();
        }
    };
} // namespace

TEST_F(WaterAuthoring, ReflectedOceanRiverDrifterUndoSaveReloadAndPlayPreview)
{
    const auto    path = std::filesystem::temp_directory_path() / ("water-authoring-" + Uuid::Create().ToString() + ".world");
    WorldDocument document(path.string(), WorldDocument::Access::LEGACY_EDITABLE);

    auto *oceanActor = document.GetWorld()->CreateActor("Ocean");
    ASSERT_TRUE(oceanActor);
    auto *ocean = oceanActor->AddComponent<OceanWaterComponent>();
    ASSERT_TRUE(ocean);
    const auto oceanId = oceanActor->GetUuid();

    ReflectedFormView oceanView(nullptr, "Ocean");
    oceanView.Commands().Clear();
    BindComponent(oceanView, *ocean);
    oceanView.SetOnEdited([&] { document.MarkDirty(); });

    ASSERT_NO_FATAL_FAILURE(Edit(oceanView, "params.seaLevel", Any(2.5f)));
    EXPECT_FLOAT_EQ(ocean->GetSettings().params.seaLevel, 2.5f);
    ASSERT_NO_FATAL_FAILURE(Edit(oceanView, "geometry.lodLevels", Any(uint32_t{4})));
    EXPECT_EQ(ocean->GetSettings().geometry.lodLevels, 4u);
    ASSERT_NO_FATAL_FAILURE(Edit(oceanView, "shading.debugView", Any(WaterDebugView::QUADTREE_LOD)));
    EXPECT_EQ(ocean->GetSettings().shading.debugView, WaterDebugView::QUADTREE_LOD);

    ASSERT_TRUE(oceanView.Commands().Undo());
    EXPECT_EQ(ocean->GetSettings().shading.debugView, WaterDebugView::NONE);
    ASSERT_TRUE(oceanView.Commands().Redo());
    EXPECT_EQ(ocean->GetSettings().shading.debugView, WaterDebugView::QUADTREE_LOD);

    ASSERT_NO_FATAL_FAILURE(Edit(oceanView, "shading.debugView", Any(WaterDebugView::WAVE_ENERGY)));
    EXPECT_EQ(ocean->GetSettings().shading.debugView, WaterDebugView::WAVE_ENERGY);
    ASSERT_TRUE(oceanView.Commands().Undo());
    EXPECT_EQ(ocean->GetSettings().shading.debugView, WaterDebugView::QUADTREE_LOD);

    const Uuid customMeshId = Uuid::Create();
    const Uuid flowMapId    = Uuid::Create();
    auto      *riverActor   = document.GetWorld()->CreateActor("River");
    ASSERT_TRUE(riverActor);
    auto *river = riverActor->AddComponent<RiverWaterComponent>();
    ASSERT_TRUE(river);
    const auto riverId = riverActor->GetUuid();

    ReflectedFormView riverView(nullptr, "River");
    riverView.Commands().Clear();
    BindComponent(riverView, *river);
    riverView.SetOnEdited([&] { document.MarkDirty(); });
    ASSERT_NO_FATAL_FAILURE(Edit(riverView, "customMeshAsset", Any(TaggedAssetRef<"AuroraMesh">(customMeshId))));
    ASSERT_NO_FATAL_FAILURE(Edit(riverView, "flowMapAsset", Any(TaggedAssetRef<"AuroraTexture">(flowMapId))));
    ASSERT_NO_FATAL_FAILURE(Edit(riverView, "params.flowMapStrength", Any(0.9f)));

    auto *drifterActor = document.GetWorld()->CreateActor("Leaf");
    ASSERT_TRUE(drifterActor);
    auto *drifter = drifterActor->AddComponent<WaterSurfaceDrifterComponent>();
    ASSERT_TRUE(drifter);

    EXPECT_TRUE(document.IsDirty());
    ASSERT_TRUE(document.Save());
    oceanView.Unbind();
    oceanView.Commands().Clear();
    riverView.Unbind();
    riverView.Commands().Clear();

    ASSERT_TRUE(document.Load()) << document.GetLastError();
    auto *loadedOceanActor = document.GetWorld()->GetActorByUuid(oceanId);
    ASSERT_TRUE(loadedOceanActor);
    auto *loadedOcean = loadedOceanActor->GetComponent<OceanWaterComponent>();
    ASSERT_TRUE(loadedOcean);
    EXPECT_FLOAT_EQ(loadedOcean->GetSettings().params.seaLevel, 2.5f);
    EXPECT_EQ(loadedOcean->GetSettings().geometry.lodLevels, 4u);
    EXPECT_EQ(loadedOcean->GetSettings().shading.debugView, WaterDebugView::QUADTREE_LOD);

    auto *loadedRiverActor = document.GetWorld()->GetActorByUuid(riverId);
    ASSERT_TRUE(loadedRiverActor);
    auto *loadedRiver = loadedRiverActor->GetComponent<RiverWaterComponent>();
    ASSERT_TRUE(loadedRiver);
    EXPECT_EQ(loadedRiver->GetSettings().customMeshAsset.GetId(), customMeshId);
    EXPECT_EQ(loadedRiver->GetSettings().flowMapAsset.GetId(), flowMapId);
    EXPECT_FLOAT_EQ(loadedRiver->GetSettings().params.flowMapStrength, 0.9f);

    WaterFrameEvaluator evaluator;
    for (uint32_t restart = 0; restart < 2; ++restart) {
        auto play = document.CreatePlayWorld();
        ASSERT_TRUE(play) << document.GetLastError();
        play->StartSimulation();
        play->Tick(0.05f);
        const auto evaluated = evaluator.Evaluate(play->GetRuntimeId(), 0.05);
        ASSERT_FALSE(evaluated.error) << evaluated.error->message;
        ASSERT_TRUE(evaluated.frame);
        EXPECT_GE(evaluated.frame->drawCount, 2u);
        EXPECT_EQ(evaluated.frame->compositeShading.debugView, WaterDebugView::QUADTREE_LOD);
        play->StopSimulation();
    }

    std::error_code error;
    EXPECT_TRUE(std::filesystem::remove(path, error));
}

TEST_F(WaterAuthoring, ReflectedMultiBodyWeatherAndDrifterWorldSaveReload)
{
    std::string weatherErr;
    const bool  weatherRegistered = sky::weather::RegisterWeatherWorld(weatherErr);
    ASSERT_TRUE(weatherRegistered) << weatherErr;
    struct WeatherGuard {
        ~WeatherGuard() { sky::weather::UnregisterWeatherWorld(); }
    } weatherGuard;

    const auto    path = std::filesystem::temp_directory_path() / ("water-scene-" + Uuid::Create().ToString() + ".world");
    WorldDocument document(path.string(), WorldDocument::Access::LEGACY_EDITABLE);
    auto         *world = document.GetWorld();

    // Subsystems: Water + Weather
    ReflectedFormView view(nullptr, "SubSystems");
    ASSERT_TRUE(view.Commands().Execute(document.MakeSubSystemEnabledCommand("Water", true)));
    ASSERT_TRUE(view.Commands().Execute(document.MakeSubSystemEnabledCommand("Weather", true)));
    view.Commands().Clear();

    // Main Camera overlooking ocean, island, river, lake, waterfall
    auto *camActor = world->CreateActor("MainCamera");
    ASSERT_TRUE(camActor);
    if (auto *tr = camActor->GetComponent<TransformComponent>()) {
        tr->SetWorldTranslation({0.f, 14.f, 38.f});
        tr->SetWorldRotation(Quaternion(-0.32f, Vector3{1.f, 0.f, 0.f}));
    }
    auto *cam = camActor->AddComponent<aurora::CameraComponent>();
    ASSERT_TRUE(cam);
    cam->SetFov(1.0471976f);
    cam->SetNearZ(0.2f);
    cam->SetFarZ(2000.f);

    // Sun Directional Light
    auto *sunActor = world->CreateActor("SunLight");
    ASSERT_TRUE(sunActor);
    if (auto *tr = sunActor->GetComponent<TransformComponent>()) {
        tr->SetWorldRotation(Quaternion(-0.55f, Vector3{1.f, 0.f, 0.f}) * Quaternion(0.45f, Vector3{0.f, 1.f, 0.f}));
    }
    auto *sun = sunActor->AddComponent<aurora::DirectLightComponent>();
    ASSERT_TRUE(sun);
    sun->SetColor({1.f, 0.96f, 0.88f});
    sun->SetIntensity(3.5f);
    sun->SetCastShadow(true);

    // Scene Environment (HDR + ACES) + Weather Environment (Sky + Wind)
    auto *envActor = world->CreateActor("SceneEnvironment");
    ASSERT_TRUE(envActor);
    auto *auroraEnv = envActor->AddComponent<aurora::EnvironmentComponent>();
    ASSERT_TRUE(auroraEnv);
    auroraEnv->SetHdr(true);
    auroraEnv->SetToneMap(aurora::RenderToneMapMode::ACES_FITTED);
    auto *weatherEnv = envActor->AddComponent<sky::weather::EnvironmentComponent>();
    ASSERT_TRUE(weatherEnv);
    auto wSettings = weatherEnv->GetSettings();
    wSettings.skyEnabled           = true;
    wSettings.values.sky.horizon   = {0.62f, 0.78f, 0.95f};
    wSettings.values.sky.zenith    = {0.14f, 0.34f, 0.74f};
    wSettings.celestial.enabled    = true;
    wSettings.celestial.hour       = 14.5f;
    ASSERT_TRUE(weatherEnv->SetSettings(wSettings));

    // Island Cube emerging from sea level
    auto *islandActor = world->CreateActor("Island");
    ASSERT_TRUE(islandActor);
    if (auto *tr = islandActor->GetComponent<TransformComponent>()) {
        tr->SetWorldTranslation({0.f, -0.5f, 12.f});
        tr->SetWorldScale({8.f, 4.f, 8.f});
        tr->SetWorldRotation(Quaternion(0.35f, Vector3{0.f, 1.f, 0.f}));
    }
    auto *islandMesh = islandActor->AddComponent<aurora::StaticMeshComponent>();
    ASSERT_TRUE(islandMesh);
    islandMesh->SetMeshUuid(Uuid::CreateFromString("8F015801-3437-4A44-A581-C191184C8101"));
    islandMesh->SetMaterialUuid(Uuid::CreateFromString("8F015801-3437-4A44-A581-C191184C8104"));

    // 1) Quadtree LOD Infinite Ocean
    auto *oceanActor = world->CreateActor("Ocean");
    ASSERT_TRUE(oceanActor);
    auto *ocean = oceanActor->AddComponent<OceanWaterComponent>();
    ASSERT_TRUE(ocean);
    OceanWaterComponentData oceanData;
    oceanData.params.seaLevel                     = 0.f;
    oceanData.params.bedElevation                 = -40.f;
    oceanData.params.wavelet.enabled              = true;
    oceanData.params.procedural.current           = {true, {0.6f, 0.2f}, 0.05f};
    oceanData.params.procedural.whirlpool         = {true, {6.f, 12.f}, 10.f, 1.5f, 5.f, 1.6f};
    oceanData.params.procedural.breakingWave      = {true, 0.45f, 0.25f, 0.6f};
    oceanData.gerstner.waveCount                  = 2;
    oceanData.gerstner.waves[0]                   = {24.f, 0.28f, 0.35f, 0.4f, 1.f, 0.f};
    oceanData.gerstner.waves[1]                   = {11.f, 0.12f, 0.25f, -0.7f, 1.15f, 0.6f};
    oceanData.geometry                            = InfiniteOceanMeshSettings{1024.f, 6u, 16u, 2.5f, true};
    ASSERT_TRUE(ocean->SetSettings(oceanData));

    // 2) River + 3) Lake + 4) Waterfall
    auto *riverActor = world->CreateActor("River");
    ASSERT_TRUE(riverActor);
    if (auto *tr = riverActor->GetComponent<TransformComponent>())
        tr->SetWorldTranslation({-14.f, 1.5f, 12.f});
    auto *river = riverActor->AddComponent<RiverWaterComponent>();
    ASSERT_TRUE(river);
    RiverWaterComponentData riverData;
    riverData.params.flowVelocity = {2.5f, 0.5f};
    riverData.params.boundsMin    = {-4.f, -2.f, -12.f};
    riverData.params.boundsMax    = {4.f, 2.f, 12.f};
    ASSERT_TRUE(river->SetSettings(riverData));

    auto *lakeActor = world->CreateActor("Lake");
    ASSERT_TRUE(lakeActor);
    auto *lake = lakeActor->AddComponent<LakeWaterComponent>();
    ASSERT_TRUE(lake);
    LakeWaterComponentData lakeData;
    lakeData.params.surfaceElevation = 0.8f;
    lakeData.params.boundsMin        = {8.f, -8.f, 6.f};
    lakeData.params.boundsMax        = {20.f, 8.f, 18.f};
    ASSERT_TRUE(lake->SetSettings(lakeData));

    auto *wfActor = world->CreateActor("Waterfall");
    ASSERT_TRUE(wfActor);
    if (auto *tr = wfActor->GetComponent<TransformComponent>())
        tr->SetWorldTranslation({14.f, 0.f, 4.f});
    auto *wf = wfActor->AddComponent<WaterfallWaterComponent>();
    ASSERT_TRUE(wf);
    WaterfallWaterComponentData wfData;
    wfData.params.topElevation = 7.f;
    wfData.params.dropHeight   = 7.f;
    ASSERT_TRUE(wf->SetSettings(wfData));

    // 5) Floating Surface Drifter (Buoy / Leaf)
    auto *drifterActor = world->CreateActor("FloatingBuoy");
    ASSERT_TRUE(drifterActor);
    if (auto *tr = drifterActor->GetComponent<TransformComponent>())
        tr->SetWorldTranslation({-14.f, 1.5f, 10.f});
    auto *drifter = drifterActor->AddComponent<WaterSurfaceDrifterComponent>();
    ASSERT_TRUE(drifter);
    auto *drifterMesh = drifterActor->AddComponent<aurora::StaticMeshComponent>();
    ASSERT_TRUE(drifterMesh);
    drifterMesh->SetMeshUuid(Uuid::CreateFromString("8F015801-3437-4A44-A581-C191184C8101"));
    drifterMesh->SetMaterialUuid(Uuid::CreateFromString("8F015801-3437-4A44-A581-C191184C8104"));

    ASSERT_TRUE(document.Save()) << document.GetLastError();
    if (const char *exportPath = std::getenv("SKY_WATER_DEMO_WORLD_OUT"); exportPath && *exportPath) {
        std::error_code copyEc;
        std::filesystem::create_directories(std::filesystem::path(exportPath).parent_path(), copyEc);
        EXPECT_TRUE(std::filesystem::copy_file(path, exportPath, std::filesystem::copy_options::overwrite_existing, copyEc)) << copyEc.message();
    }

    WorldDocument reloaded(path.string(), WorldDocument::Access::LEGACY_EDITABLE);
    ASSERT_TRUE(reloaded.Load()) << reloaded.GetLastError();
    auto play = reloaded.CreatePlayWorld();
    ASSERT_TRUE(play) << reloaded.GetLastError();
    play->StartSimulation();
    play->Tick(0.1f);

    WaterFrameEvaluator evaluator;
    const auto          eval = evaluator.Evaluate(play->GetRuntimeId(), 0.1);
    ASSERT_FALSE(eval.error) << eval.error->message;
    ASSERT_TRUE(eval.frame);
    EXPECT_EQ(eval.frame->drawCount, 4u);
    play->StopSimulation();

    std::error_code error;
    EXPECT_TRUE(std::filesystem::remove(path, error));
}

TEST_F(WaterAuthoring, ReflectedWaterSubsystemConfigPersistsAcrossSaveAndReload)
{
    const auto        path = std::filesystem::temp_directory_path() / ("water-config-" + Uuid::Create().ToString() + ".world");
    WorldDocument     document(path.string(), WorldDocument::Access::LEGACY_EDITABLE);
    ReflectedFormView view(nullptr, "Water");
    view.Commands().Clear();
    ASSERT_TRUE(view.Commands().Execute(document.MakeSubSystemEnabledCommand("Water", true)));
    auto *config = document.EnsureSubSystemConfig("Water");
    ASSERT_TRUE(config);
    view.Bind({config->Data(), GetTypeNode(*config)});
    view.Form().SetEditCommandFactory(
        [&](const PropertyDescriptor &property, Any value) { return document.MakeConfigEditCommand("Water", property, std::move(value)); });

    ASSERT_NO_FATAL_FAILURE(Edit(view, "paused", Any(true)));
    ASSERT_NO_FATAL_FAILURE(Edit(view, "timeScale", Any(1.5)));
    ASSERT_NO_FATAL_FAILURE(Edit(view, "initial.foamScale", Any(1.8f)));
    ASSERT_TRUE(view.Commands().Undo());
    EXPECT_FLOAT_EQ(config->GetAs<WaterConfig>()->initial.foamScale, 1.f);
    ASSERT_TRUE(view.Commands().Redo());

    ASSERT_TRUE(document.Save());
    view.Unbind();
    view.Commands().Clear();

    ASSERT_TRUE(document.Load()) << document.GetLastError();
    const auto *loaded = document.EnsureSubSystemConfig("Water")->GetAs<WaterConfig>();
    ASSERT_NE(loaded, nullptr);
    EXPECT_TRUE(loaded->paused);
    EXPECT_DOUBLE_EQ(loaded->timeScale, 1.5);
    EXPECT_FLOAT_EQ(loaded->initial.foamScale, 1.8f);

    auto play = document.CreatePlayWorld();
    ASSERT_TRUE(play) << document.GetLastError();

    std::error_code error;
    EXPECT_TRUE(std::filesystem::remove(path, error));
}

TEST_F(WaterAuthoring, ShowcaseWorldsSaveReloadAndSimulate)
{
    std::string weatherErr;
    ASSERT_TRUE(sky::weather::RegisterWeatherWorld(weatherErr)) << weatherErr;
    struct WeatherGuard {
        ~WeatherGuard() { sky::weather::UnregisterWeatherWorld(); }
    } weatherGuard;

    const auto meshCoastalIsland = Uuid::CreateFromString("A1100001-0000-4000-8000-000000000001");
    const auto meshSeaStacks     = Uuid::CreateFromString("A1100001-0000-4000-8000-000000000002");
    const auto meshRiverCanyon   = Uuid::CreateFromString("A1100001-0000-4000-8000-000000000003");
    const auto meshRiverChannel  = Uuid::CreateFromString("A1100001-0000-4000-8000-000000000004");
    const auto meshCliffLake     = Uuid::CreateFromString("A1100001-0000-4000-8000-000000000005");
    const auto meshWaterfall     = Uuid::CreateFromString("A1100001-0000-4000-8000-000000000006");
    const auto meshBuoy          = Uuid::CreateFromString("A1100001-0000-4000-8000-000000000007");
    const auto meshRaft          = Uuid::CreateFromString("A1100001-0000-4000-8000-000000000008");

    const auto texFlowRiver     = Uuid::CreateFromString("B2200001-0000-4000-8000-000000000001");
    const auto texFlowWaterfall = Uuid::CreateFromString("B2200001-0000-4000-8000-000000000002");

    const auto matSand    = Uuid::CreateFromString("C3300001-0000-4000-8000-000000000001");
    const auto matRock    = Uuid::CreateFromString("C3300001-0000-4000-8000-000000000002");
    const auto matCliff   = Uuid::CreateFromString("C3300001-0000-4000-8000-000000000003");
    const auto matBuoy    = Uuid::CreateFromString("C3300001-0000-4000-8000-000000000004");
    const auto matRaft    = Uuid::CreateFromString("C3300001-0000-4000-8000-000000000005");

    const auto addCamera = [](World *world, const Vector3 &eye, const Vector3 &target, float fov = 1.0471976f) {
        auto *actor = world->CreateActor("MainCamera");
        if (auto *tr = actor->GetComponent<TransformComponent>()) {
            const float dx    = target.x - eye.x;
            const float dy    = target.y - eye.y;
            const float dz    = target.z - eye.z;
            const float horiz = std::sqrt(dx * dx + dz * dz);
            const float yaw   = std::atan2(-dx, -dz);
            const float pitch = std::atan2(-dy, std::max(horiz, 1e-4f));
            tr->SetWorldTranslation(eye);
            tr->SetWorldRotation(Quaternion(yaw, Vector3{0.f, 1.f, 0.f}) * Quaternion(-pitch, Vector3{1.f, 0.f, 0.f}));
        }
        auto *cam = actor->AddComponent<aurora::CameraComponent>();
        cam->SetFov(fov);
        cam->SetNearZ(0.25f);
        cam->SetFarZ(2500.f);
    };

    const auto addAtmosphere = [](World *world, float hour = 16.5f) {
        auto *sunActor = world->CreateActor("SunLight");
        if (auto *tr = sunActor->GetComponent<TransformComponent>()) {
            tr->SetWorldRotation(Quaternion(-0.38f, Vector3{1.f, 0.f, 0.f}) * Quaternion(0.55f, Vector3{0.f, 1.f, 0.f}));
        }
        auto *sun = sunActor->AddComponent<aurora::DirectLightComponent>();
        sun->SetColor({1.f, 0.93f, 0.80f});
        sun->SetIntensity(4.2f);
        sun->SetCastShadow(true);

        auto *envActor  = world->CreateActor("SceneEnvironment");
        auto *auroraEnv = envActor->AddComponent<aurora::EnvironmentComponent>();
        auroraEnv->SetHdr(true);
        auroraEnv->SetToneMap(aurora::RenderToneMapMode::ACES_FITTED);

        auto *weatherEnv = envActor->AddComponent<sky::weather::EnvironmentComponent>();
        auto  ws         = weatherEnv->GetSettings();
        ws.skyEnabled            = true;
        ws.values.sky.horizon    = {0.68f, 0.81f, 0.95f};
        ws.values.sky.zenith     = {0.13f, 0.32f, 0.72f};
        ws.values.clouds.wind    = {6.f, 0.f, 3.f};
        ws.values.clouds.coverage = 0.28f;
        ws.celestial.enabled     = true;
        ws.celestial.hour      = hour;
        weatherEnv->SetSettings(ws);
    };

    const auto addStaticMesh = [](World *world, const char *name, const Vector3 &pos, const Uuid &mesh, const Uuid &mat,
                                  float yaw = 0.f, const Vector3 &scale = {1.f, 1.f, 1.f}) {
        auto *actor = world->CreateActor(name);
        if (auto *tr = actor->GetComponent<TransformComponent>()) {
            tr->SetWorldTranslation(pos);
            tr->SetWorldScale(scale);
            if (yaw != 0.f) {
                tr->SetWorldRotation(Quaternion(yaw, Vector3{0.f, 1.f, 0.f}));
            }
        }
        auto *sm = actor->AddComponent<aurora::StaticMeshComponent>();
        sm->SetMeshUuid(mesh);
        sm->SetMaterialUuid(mat);
        return actor;
    };

    const auto addDrifter = [&](World *world, const char *name, const Vector3 &pos, const Uuid &mesh, const Uuid &mat,
                                bool drift = true, float alignStrength = 0.85f) {
        auto *actor   = addStaticMesh(world, name, pos, mesh, mat);
        auto *drifter = actor->AddComponent<WaterSurfaceDrifterComponent>();
        auto  dData   = drifter->GetSettings();
        dData.driftScale     = drift ? 1.f : 0.f;
        dData.normalBlend    = alignStrength;
        dData.verticalOffset = 0.f;
        drifter->SetSettings(dData);
        return actor;
    };

    const auto findActorByName = [](World *world, const char *name) -> Actor * {
        for (const auto &actor : world->GetActors()) {
            if (actor && actor->GetName() == name) {
                return actor.get();
            }
        }
        return nullptr;
    };

    const auto configureRichOcean = [](OceanWaterComponentData &oceanData, WaterDebugView debugView = WaterDebugView::NONE) {
        oceanData.params.seaLevel                    = 0.f;
        oceanData.params.bedElevation                = -45.f;
        oceanData.params.wavelet.enabled             = true;
        oceanData.params.procedural.current          = {true, {0.65f, 0.2f}, 0.06f};
        oceanData.params.procedural.breakingWave     = {true, 0.45f, 0.25f, 0.65f};
        oceanData.params.procedural.whirlpool        = {true, {11.f, 12.f}, 8.5f, 1.4f, 4.5f, 1.8f};
        oceanData.gerstner.waveCount                 = 4;
        oceanData.gerstner.waves[0]                  = {31.f, 0.36f, 0.36f, 0.28f, 1.0f, 0.0f};
        oceanData.gerstner.waves[1]                  = {17.3f, 0.19f, 0.30f, -0.82f, 1.12f, 0.6f};
        oceanData.gerstner.waves[2]                  = {8.9f, 0.09f, 0.22f, 1.43f, 1.24f, 1.3f};
        oceanData.gerstner.waves[3]                  = {4.7f, 0.04f, 0.18f, -2.11f, 1.35f, 2.1f};
        oceanData.geometry                           = InfiniteOceanMeshSettings{2048.f, 7u, 32u, 2.2f, true};
        oceanData.shading.reflection.roughness       = 0.045f;
        oceanData.shading.reflection.ssrIntensity    = 0.72f;
        oceanData.shading.foam.crestFoamScale        = 0.95f;
        oceanData.shading.foam.shorelineFoamWidth    = 2.6f;
        oceanData.shading.refraction.clarityDistance = 8.5f;
        oceanData.shading.debugView                  = debugView;
    };

    const auto runAndExport = [&](const char *filename, uint32_t expectedDraws, const char *drifterToTrack,
                                  const std::function<void(World *)> &populate) {
        const auto    tempPath = std::filesystem::temp_directory_path() / ("showcase-" + Uuid::Create().ToString() + ".world");
        WorldDocument document(tempPath.string(), WorldDocument::Access::LEGACY_EDITABLE);
        ReflectedFormView view(nullptr, "SubSystems");
        ASSERT_TRUE(view.Commands().Execute(document.MakeSubSystemEnabledCommand("Water", true)));
        ASSERT_TRUE(view.Commands().Execute(document.MakeSubSystemEnabledCommand("Weather", true)));
        view.Commands().Clear();

        populate(document.GetWorld());
        ASSERT_TRUE(document.Save()) << filename << ": " << document.GetLastError();

        if (const char *exportDir = std::getenv("SKY_WATER_SHOWCASE_OUT"); exportDir && *exportDir) {
            std::error_code ec;
            std::filesystem::create_directories(exportDir, ec);
            const auto dst = std::filesystem::path(exportDir) / filename;
            EXPECT_TRUE(std::filesystem::copy_file(tempPath, dst, std::filesystem::copy_options::overwrite_existing, ec))
                << filename << ": " << ec.message();
        }

        WorldDocument reloaded(tempPath.string(), WorldDocument::Access::LEGACY_EDITABLE);
        ASSERT_TRUE(reloaded.Load()) << filename << ": " << reloaded.GetLastError();
        auto play = reloaded.CreatePlayWorld();
        ASSERT_TRUE(play) << filename << ": " << reloaded.GetLastError();
        play->StartSimulation();

        Vector3 initialPos{0.f, 0.f, 0.f};
        bool    hasInitial = false;
        if (drifterToTrack != nullptr) {
            if (auto *actor = findActorByName(play.Get(), drifterToTrack)) {
                if (const auto *tr = actor->GetComponent<TransformComponent>()) {
                    initialPos = tr->GetWorldTransform().translation;
                    hasInitial = true;
                }
            }
            EXPECT_TRUE(hasInitial) << filename << ": missing " << drifterToTrack;
        }

        WaterFrameEvaluator evaluator;
        bool                drifterMoved = false;
        for (int step = 0; step < 30; ++step) {
            play->Tick(1.f / 30.f);
            if (hasInitial && !drifterMoved) {
                if (auto *actor = findActorByName(play.Get(), drifterToTrack)) {
                    const auto cur = actor->GetComponent<TransformComponent>()->GetWorldTransform().translation;
                    const auto d   = cur - initialPos;
                    if (d.x * d.x + d.y * d.y + d.z * d.z > 1e-4f) {
                        drifterMoved = true;
                    }
                }
            }
        }
        if (hasInitial) {
            EXPECT_TRUE(drifterMoved) << filename << ": drifter did not respond to waves/current";
        }

        const auto eval = evaluator.Evaluate(play->GetRuntimeId(), 1.0);
        ASSERT_FALSE(eval.error) << filename << ": " << eval.error->message;
        ASSERT_TRUE(eval.frame);
        EXPECT_EQ(eval.frame->drawCount, expectedDraws) << filename;
        play->StopSimulation();

        std::error_code rmEc;
        EXPECT_TRUE(std::filesystem::remove(tempPath, rmEc));
    };

    // Scenario 1: Ocean Coastline + Island + Sea Stacks + Whirlpool + 3 Buoys
    runAndExport("01_ocean_coastline.world", 1u, "Buoy_Whirlpool", [&](World *w) {
        addCamera(w, {0.f, 11.f, 34.f}, {0.f, 0.5f, 2.f});
        addAtmosphere(w, 15.8f);
        addStaticMesh(w, "CoastalIsland", {0.f, 0.f, -2.f}, meshCoastalIsland, matSand);
        addStaticMesh(w, "SeaStacks", {-15.f, 0.f, 4.f}, meshSeaStacks, matRock);
        auto *oceanActor = w->CreateActor("Ocean");
        auto *ocean      = oceanActor->AddComponent<OceanWaterComponent>();
        OceanWaterComponentData oceanData;
        configureRichOcean(oceanData);
        ocean->SetSettings(oceanData);
        addDrifter(w, "Buoy_Fore", {-5.5f, 0.f, 16.f}, meshBuoy, matBuoy);
        addDrifter(w, "Buoy_Whirlpool", {13.f, -1.5f, 11.f}, meshBuoy, matBuoy);
        addDrifter(w, "Buoy_Stack", {-10.f, 0.f, 12.f}, meshBuoy, matBuoy);
    });

    // Scenario 2: Custom Mesh S-Curve River + Canyon + Flow Map + Drifting Rafts & Buoys
    runAndExport("02_river_flowmap.world", 1u, "Raft_Mid", [&](World *w) {
        addCamera(w, {0.f, 15.f, 28.f}, {0.f, 0.f, -2.f});
        addAtmosphere(w, 14.5f);
        addStaticMesh(w, "RiverCanyon", {0.f, 0.f, 0.f}, meshRiverCanyon, matCliff);
        auto *riverActor = w->CreateActor("River");
        if (auto *tr = riverActor->GetComponent<TransformComponent>()) {
            tr->SetWorldTranslation({0.f, 0.05f, 0.f});
        }
        auto *river = riverActor->AddComponent<RiverWaterComponent>();
        RiverWaterComponentData riverData;
        riverData.geometry                           = SimpleMeshSettings{24u, 48u, false};
        riverData.customMeshAsset                    = TaggedAssetRef<"AuroraMesh">(meshRiverChannel);
        riverData.flowMapAsset                       = TaggedAssetRef<"AuroraTexture">(texFlowRiver);
        riverData.params.flowMapStrength             = 1.6f;
        riverData.params.flowUvScale                 = 1.0f;
        riverData.params.flowVelocity                = {0.f, 2.8f};
        riverData.params.boundsMin                   = {-9.f, -3.f, -25.f};
        riverData.params.boundsMax                   = {9.f, 3.f, 25.f};
        riverData.shading.scattering.shallowColor    = {0.06f, 0.44f, 0.46f};
        riverData.shading.scattering.deepColor       = {0.02f, 0.14f, 0.21f};
        riverData.shading.refraction.clarityDistance = 6.5f;
        riverData.shading.scattering.absorptionScale = 0.35f;
        riverData.shading.foam.shorelineFoamWidth    = 0.85f;
        riverData.shading.foam.crestFoamScale        = 1.15f;
        river->SetSettings(riverData);

        const auto riverX = [](float z) { return 4.5f * std::sin(z * 0.13f); };
        addDrifter(w, "Raft_Upstream", {riverX(-14.f), 0.25f, -14.f}, meshRaft, matRaft);
        addDrifter(w, "Raft_Mid", {riverX(-2.f), 0.05f, -2.f}, meshRaft, matRaft);
        addDrifter(w, "Buoy_Mid", {riverX(7.f) - 1.f, -0.15f, 7.f}, meshBuoy, matBuoy);
        addDrifter(w, "Buoy_Downstream", {riverX(15.f), -0.4f, 15.f}, meshBuoy, matBuoy);
    });

    // Scenario 3: Highland Cliff + Alpine Lake + Custom-Mesh Waterfall + Flow Map & Mist
    runAndExport("03_lake_waterfall.world", 2u, "LakeBuoy_West", [&](World *w) {
        addCamera(w, {11.f, 11.5f, 24.f}, {0.f, 3.2f, -1.f});
        addAtmosphere(w, 15.0f);
        addStaticMesh(w, "CliffLakeBasin", {0.f, 0.f, 0.f}, meshCliffLake, matCliff);

        auto *lakeActor = w->CreateActor("AlpineLake");
        auto *lake      = lakeActor->AddComponent<LakeWaterComponent>();
        LakeWaterComponentData lakeData;
        lakeData.params.surfaceElevation             = 0.45f;
        lakeData.params.windRippleAmplitude          = 0.16f;
        lakeData.params.windRippleScale              = 0.65f;
        lakeData.params.boundsMin                    = {-12.5f, -5.f, -7.5f};
        lakeData.params.boundsMax                   = {12.5f, 4.f, 15.f};
        lakeData.shading.scattering.shallowColor    = {0.10f, 0.44f, 0.50f};
        lakeData.shading.scattering.deepColor       = {0.02f, 0.10f, 0.18f};
        lakeData.shading.refraction.clarityDistance = 6.0f;
        lakeData.shading.foam.crestFoamScale        = 1.25f;
        lake->SetSettings(lakeData);

        auto *wfActor = w->CreateActor("CascadeWaterfall");
        if (auto *tr = wfActor->GetComponent<TransformComponent>()) {
            tr->SetWorldTranslation({0.f, 0.f, -7.2f});
        }
        auto *wf = wfActor->AddComponent<WaterfallWaterComponent>();
        WaterfallWaterComponentData wfData;
        wfData.geometry                    = SimpleMeshSettings{16u, 24u, false};
        wfData.customMeshAsset             = TaggedAssetRef<"AuroraMesh">(meshWaterfall);
        wfData.params.topElevation         = 8.4f;
        wfData.params.dropHeight           = 8.8f;
        wfData.params.flowSpeed            = 9.0f;
        wfData.params.mistIntensity        = 1.2f;
        wfData.flowMapAsset                = TaggedAssetRef<"AuroraTexture">(texFlowWaterfall);
        wfData.params.flowMapStrength      = 1.4f;
        wfData.params.boundsMin            = {-2.8f, -1.f, -1.f};
        wfData.params.boundsMax            = {2.8f, 9.f, 4.5f};
        wfData.shading.foam.crestFoamScale = 1.8f;
        wf->SetSettings(wfData);

        addDrifter(w, "LakeBuoy_West", {-5.f, 0.45f, 6.f}, meshBuoy, matBuoy);
        addDrifter(w, "LakeBuoy_East", {4.5f, 0.45f, 4.f}, meshBuoy, matBuoy);
    });

    // Scenario 4: Quadtree LOD Diagnostic Overlay View
    runAndExport("04_debug_quadtree_lod.world", 1u, nullptr, [&](World *w) {
        addCamera(w, {0.f, 22.f, 46.f}, {0.f, 0.f, 0.f});
        addAtmosphere(w, 13.5f);
        addStaticMesh(w, "CoastalIsland", {0.f, 0.f, -2.f}, meshCoastalIsland, matSand);
        addStaticMesh(w, "SeaStacks", {-15.f, 0.f, 4.f}, meshSeaStacks, matRock);
        auto *oceanActor = w->CreateActor("Ocean");
        auto *ocean      = oceanActor->AddComponent<OceanWaterComponent>();
        OceanWaterComponentData oceanData;
        configureRichOcean(oceanData, WaterDebugView::QUADTREE_LOD);
        ocean->SetSettings(oceanData);
    });

    // Scenario 5: Unified Interactive Showcase Master Scene (All 4 Water Bodies + Assets + Drifters)
    runAndExport("showcase_master.world", 4u, "Buoy_Bay", [&](World *w) {
        addCamera(w, {4.f, 16.f, 44.f}, {-2.f, 1.5f, -4.f});
        addAtmosphere(w, 15.6f);
        addStaticMesh(w, "CoastalIsland", {0.f, 0.f, -4.f}, meshCoastalIsland, matSand);
        addStaticMesh(w, "SeaStacks", {-16.f, 0.f, 5.f}, meshSeaStacks, matRock);

        auto *oceanActor = w->CreateActor("Ocean");
        auto *ocean      = oceanActor->AddComponent<OceanWaterComponent>();
        OceanWaterComponentData oceanData;
        configureRichOcean(oceanData);
        oceanData.params.procedural.whirlpool = {true, {11.f, 16.f}, 8.f, 1.4f, 4.5f, 1.8f};
        ocean->SetSettings(oceanData);

        // Right-side highland S-curve river valley feeding toward sea level
        addStaticMesh(w, "RiverCanyon", {26.f, 2.2f, -4.f}, meshRiverCanyon, matCliff);
        auto *riverActor = w->CreateActor("River");
        if (auto *tr = riverActor->GetComponent<TransformComponent>()) {
            tr->SetWorldTranslation({26.f, 2.25f, -4.f});
        }
        auto *river = riverActor->AddComponent<RiverWaterComponent>();
        RiverWaterComponentData riverData;
        riverData.geometry                           = SimpleMeshSettings{24u, 48u, false};
        riverData.customMeshAsset                    = TaggedAssetRef<"AuroraMesh">(meshRiverChannel);
        riverData.flowMapAsset                       = TaggedAssetRef<"AuroraTexture">(texFlowRiver);
        riverData.params.flowMapStrength             = 1.6f;
        riverData.params.flowUvScale                 = 1.0f;
        riverData.params.flowVelocity                = {0.f, 2.8f};
        riverData.params.boundsMin                   = {-9.f, -3.f, -25.f};
        riverData.params.boundsMax                   = {9.f, 3.f, 25.f};
        riverData.shading.scattering.shallowColor    = {0.06f, 0.44f, 0.46f};
        riverData.shading.scattering.deepColor       = {0.02f, 0.14f, 0.21f};
        riverData.shading.refraction.clarityDistance = 6.5f;
        riverData.shading.scattering.absorptionScale = 0.35f;
        riverData.shading.foam.shorelineFoamWidth    = 0.85f;
        riverData.shading.foam.crestFoamScale        = 1.15f;
        river->SetSettings(riverData);

        addStaticMesh(w, "CliffLakeBasin", {-26.f, 1.8f, -14.f}, meshCliffLake, matCliff);
        auto *lakeActor = w->CreateActor("AlpineLake");
        auto *lake      = lakeActor->AddComponent<LakeWaterComponent>();
        LakeWaterComponentData lakeData;
        lakeData.params.surfaceElevation         = 2.25f;
        lakeData.params.windRippleAmplitude      = 0.16f;
        lakeData.params.windRippleScale          = 0.65f;
        lakeData.params.boundsMin                = {-38.5f, -3.f, -21.5f};
        lakeData.params.boundsMax                = {-13.5f, 5.f, 1.f};
        lakeData.shading.scattering.shallowColor = {0.10f, 0.44f, 0.50f};
        lakeData.shading.foam.crestFoamScale     = 1.25f;
        lake->SetSettings(lakeData);

        auto *wfActor = w->CreateActor("CascadeWaterfall");
        if (auto *tr = wfActor->GetComponent<TransformComponent>()) {
            tr->SetWorldTranslation({-26.f, 1.8f, -21.2f});
        }
        auto *wf = wfActor->AddComponent<WaterfallWaterComponent>();
        WaterfallWaterComponentData wfData;
        wfData.geometry                    = SimpleMeshSettings{16u, 24u, false};
        wfData.customMeshAsset             = TaggedAssetRef<"AuroraMesh">(meshWaterfall);
        wfData.params.topElevation         = 8.4f;
        wfData.params.dropHeight           = 8.8f;
        wfData.params.flowSpeed            = 9.0f;
        wfData.params.mistIntensity        = 1.2f;
        wfData.flowMapAsset                = TaggedAssetRef<"AuroraTexture">(texFlowWaterfall);
        wfData.params.flowMapStrength      = 1.4f;
        wfData.params.boundsMin            = {-2.8f, -1.f, -1.f};
        wfData.params.boundsMax            = {2.8f, 9.f, 4.5f};
        wfData.shading.foam.crestFoamScale = 1.8f;
        wf->SetSettings(wfData);

        addDrifter(w, "Buoy_Bay", {-5.f, 0.f, 16.f}, meshBuoy, matBuoy);
        addDrifter(w, "Buoy_Whirlpool", {13.f, -1.5f, 15.f}, meshBuoy, matBuoy);
        addDrifter(w, "Raft_River", {26.f + 4.5f * std::sin(-2.f * 0.13f), 2.25f, -6.f}, meshRaft, matRaft);
        addDrifter(w, "Buoy_Lake", {-22.f, 2.25f, -8.f}, meshBuoy, matBuoy);
    });
}
