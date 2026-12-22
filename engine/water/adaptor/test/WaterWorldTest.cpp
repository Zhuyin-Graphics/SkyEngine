//
// Created on 2026/12/17.
//

#include <cmath>
#include <content/assets/ContentReflection.h>
#include <core/math/Transform.h>
#include <framework/interface/Interface.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/Actor.h>
#include <framework/world/ComponentFactory.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/WorldDesc.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <gtest/gtest.h>
#include <water/IWaterSession.h>
#include <water/assets/WaterArchive.h>
#include <water/world/WaterBodyComponents.h>
#include <water/world/WaterSystem.h>

#if __has_include(<water/WaterSession.h>)
    #error World consumers must not inherit the private simulation host include root.
#endif

using namespace sky;
using namespace sky::water;

namespace {
    class WaterReader final : public ComponentBase {
    public:
        COMPONENT_RUNTIME_INFO(WaterReader)
        std::shared_ptr<IWaterSession> session;
        std::vector<int>              *order    = nullptr;
        uint64_t                       revision = 0;

        ComponentTickFlags GetTickFlags() const override
        {
            return ComponentTickFlags::All;
        }

        void Tick(float) override
        {
            revision = session->AcquireSnapshot()->stamp.revision;
            order->push_back(1);
        }

        void PostTick(float) override
        {
            order->push_back(3);
        }
    };

    struct Observer final : IWorldSubSystem {
        std::vector<int> *order = nullptr;

        void Tick(float) override
        {
            order->push_back(2);
        }
    };

    class WaterWorld : public testing::Test {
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

        WorldPtr Create()
        {
            WorldPtr  world(World::CreateWorld());
            WorldDesc desc;
            desc.subSystems.push_back({Name("Water"), {}, true});
            EXPECT_TRUE(world->Build(desc)) << world->GetLastError();
            return world;
        }

        std::shared_ptr<IWaterSession> Resolve(const World &world)
        {
            const auto  result  = Interface<IWaterWorldProvider>::Get()->GetApi()->Resolve(world.GetRuntimeId());
            const auto *session = std::get_if<std::shared_ptr<IWaterSession>>(&result);
            EXPECT_NE(session, nullptr);
            return session ? *session : nullptr;
        }
    };
} // namespace

TEST_F(WaterWorld, PublishesBeforeActorsAndOrdinarySubsystems)
{
    auto world   = Create();
    auto session = Resolve(*world);
    ASSERT_NE(session, nullptr);

    std::vector<int> order;
    auto            *observer = new Observer();
    observer->order           = &order;
    world->AddSubSystem(Name("Observer"), observer);

    const auto actor = world->CreateActor("Reader");
    auto      *comp  = actor->AddComponent<WaterReader>();
    comp->session    = session;
    comp->order      = &order;

    const uint64_t initialRevision = session->AcquireSnapshot()->stamp.revision;
    world->StartSimulation();
    world->Tick(0.1f);

    ASSERT_EQ(order.size(), 3u);
    EXPECT_EQ(order[0], 1);
    EXPECT_EQ(order[1], 2);
    EXPECT_EQ(order[2], 3);
    EXPECT_GT(comp->revision, initialRevision);
    EXPECT_EQ(session->AcquireSnapshot()->stamp.tick, 2u);
}

TEST_F(WaterWorld, WorldResetRevokesOldSessionAndCreatesFreshBinding)
{
    auto world      = Create();
    auto oldSession = Resolve(*world);
    ASSERT_NE(oldSession, nullptr);
    const Uuid oldId = world->GetRuntimeId();

    world->Reset();
    EXPECT_TRUE(oldSession->AcquireSnapshot()->stopped);
    EXPECT_TRUE(std::holds_alternative<WaterError>(oldSession->Enqueue({WaterCommandType::PAUSE})));
    EXPECT_TRUE(std::holds_alternative<WaterError>(Interface<IWaterWorldProvider>::Get()->GetApi()->Resolve(oldId)));

    world->StartSimulation();
    world->Tick(0.05f);
    auto newSession = Resolve(*world);
    ASSERT_NE(newSession, nullptr);
    EXPECT_NE(newSession.get(), oldSession.get());
    EXPECT_EQ(newSession->AcquireSnapshot()->stamp.tick, 1u);
}

TEST_F(WaterWorld, TypedWaterComponentsSyncAndPreserveWaveParticlesAcrossTicks)
{
    auto       world      = Create();
    const auto oceanActor = world->CreateActor("Ocean");
    auto      *ocean      = oceanActor->AddComponent<OceanWaterComponent>();
    OceanWaterComponentData oceanData;
    oceanData.params.seaLevel = 0.f;
    ASSERT_TRUE(ocean->SetSettings(oceanData));
    std::string attachError;
    ASSERT_TRUE(ocean->TryAttachToWorld(attachError)) << attachError;

    const auto riverActor = world->CreateActor("River");
    auto      *river      = riverActor->AddComponent<RiverWaterComponent>();
    RiverWaterComponentData riverData;
    riverData.params.surfaceElevation = 6.f;
    riverData.params.flowVelocity     = {4.f, 0.f};
    riverData.params.boundsMin        = {-10.f, -5.f, -10.f};
    riverData.params.boundsMax        = {10.f, 5.f, 10.f};
    ASSERT_TRUE(river->SetSettings(riverData));
    ASSERT_TRUE(river->TryAttachToWorld(attachError)) << attachError;

    const auto lakeActor = world->CreateActor("Lake");
    auto      *lake      = lakeActor->AddComponent<LakeWaterComponent>();
    LakeWaterComponentData lakeData;
    lakeData.params.surfaceElevation    = 12.f;
    lakeData.params.windRippleAmplitude = 0.f;
    lakeData.params.boundsMin           = {40.f, -10.f, -10.f};
    lakeData.params.boundsMax           = {60.f, 10.f, 10.f};
    ASSERT_TRUE(lake->SetSettings(lakeData));
    ASSERT_TRUE(lake->TryAttachToWorld(attachError)) << attachError;

    const auto wfActor = world->CreateActor("Waterfall");
    auto      *wf      = wfActor->AddComponent<WaterfallWaterComponent>();
    WaterfallWaterComponentData wfData;
    wfData.params.topElevation = 20.f;
    wfData.params.dropHeight   = 10.f;
    wfData.params.boundsMin    = {80.f, 0.f, -5.f};
    wfData.params.boundsMax    = {90.f, 20.f, 5.f};
    ASSERT_TRUE(wf->SetSettings(wfData));
    ASSERT_TRUE(wf->TryAttachToWorld(attachError)) << attachError;

    world->StartSimulation();
    world->Tick(0.05f);

    const auto session = Resolve(*world);
    ASSERT_NE(session, nullptr);
    const auto snap = session->AcquireSnapshot();
    ASSERT_NE(snap, nullptr);
    EXPECT_EQ(snap->bodies.size(), 4u);

    WaterSurfaceSample sample;
    ASSERT_FALSE(snap->SampleSurface({0.f, 0.f, 0.f}, sample));
    EXPECT_EQ(sample.bodyType, WaterBodyType::RIVER);
    EXPECT_FLOAT_EQ(sample.velocity.x, 4.f);

    // Inject wave disturbance into the Lake body and verify persistence across multiple ticks.
    WaterCommand disturb;
    disturb.type                        = WaterCommandType::APPLY_WAVE_DISTURBANCE;
    disturb.disturbance.originXZ        = {50.f, 0.f};
    disturb.disturbance.amplitude       = 0.8f;
    disturb.disturbance.radius          = 4.f;
    disturb.disturbance.dispersionSpeed = 4.f;
    disturb.disturbance.lifetimeSeconds = 2.f;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(session->Enqueue(disturb)));

    world->Tick(0.15f);
    world->Tick(0.15f);
    ASSERT_FALSE(session->AcquireSnapshot()->SampleSurface({51.f, 0.f, 0.f}, sample));
    EXPECT_EQ(sample.bodyType, WaterBodyType::LAKE);
    EXPECT_GT(sample.surfaceHeight, 12.1f);
}

TEST_F(WaterWorld, ReflectionPersistentAssetRefsAndGeometryFallbackAreAccurate)
{
    auto *ctx     = SerializationContext::Get();
    auto *factory = ComponentFactory::Get();
    for (const std::string_view name : {
             "OceanWaterComponent",
             "OceanWaterComponentData",
             "RiverWaterComponent",
             "RiverWaterComponentData",
             "LakeWaterComponent",
             "LakeWaterComponentData",
             "WaterfallWaterComponent",
             "WaterfallWaterComponentData",
         }) {
        EXPECT_NE(ctx->FindType(name), nullptr) << name;
    }

    const Uuid riverMesh = Uuid::Create();
    const Uuid riverFlow = Uuid::Create();
    const Uuid wfMesh    = Uuid::Create();
    const Uuid wfFlow    = Uuid::Create();

    auto riverCollector = factory->GetPersistentAssetReferences(TypeInfo<RiverWaterComponent>::RegisteredId());
    ASSERT_NE(riverCollector, nullptr);
    RiverWaterComponentData riverData;
    riverData.params.customMeshAsset = riverMesh;
    riverData.params.flowMapAsset    = riverFlow;
    std::vector<ComponentAssetReference> refs;
    std::string                          err;
    ASSERT_TRUE(riverCollector(&riverData, refs, err)) << err;
    ASSERT_EQ(refs.size(), 2u);
    EXPECT_EQ(refs[0].uuid, riverMesh);
    EXPECT_EQ(refs[0].type, "AuroraMesh");
    EXPECT_EQ(refs[1].uuid, riverFlow);
    EXPECT_EQ(refs[1].type, "AuroraTexture");

    refs.clear();
    RiverWaterComponentData emptyRiverData;
    ASSERT_TRUE(riverCollector(&emptyRiverData, refs, err)) << err;
    EXPECT_TRUE(refs.empty());

    auto wfCollector = factory->GetPersistentAssetReferences(TypeInfo<WaterfallWaterComponent>::RegisteredId());
    ASSERT_NE(wfCollector, nullptr);
    WaterfallWaterComponentData wfData;
    wfData.params.customMeshAsset = wfMesh;
    wfData.params.flowMapAsset    = wfFlow;
    ASSERT_TRUE(wfCollector(&wfData, refs, err)) << err;
    ASSERT_EQ(refs.size(), 2u);
    EXPECT_EQ(refs[0].uuid, wfMesh);
    EXPECT_EQ(refs[0].type, "AuroraMesh");
    EXPECT_EQ(refs[1].uuid, wfFlow);
    EXPECT_EQ(refs[1].type, "AuroraTexture");

    auto world      = Create();
    auto riverActor = world->CreateActor("RiverRefs");
    auto *riverComp = riverActor->AddComponent<RiverWaterComponent>();
    ASSERT_TRUE(riverComp->SetSettings(riverData));
    std::vector<ComponentAssetReference> compRefs;
    riverComp->CollectAssetReferences(compRefs);
    EXPECT_EQ(compRefs.size(), 2u);
    EXPECT_EQ(riverComp->CreateBody(Uuid::Create())->GetGeometry()->GetType(), WaterGeometryType::CUSTOM_MESH);

    ASSERT_TRUE(riverComp->SetSettings(emptyRiverData));
    EXPECT_EQ(riverComp->CreateBody(Uuid::Create())->GetGeometry()->GetType(), WaterGeometryType::SIMPLE_MESH);

    auto wfActor = world->CreateActor("WaterfallRefs");
    auto *wfComp = wfActor->AddComponent<WaterfallWaterComponent>();
    ASSERT_TRUE(wfComp->SetSettings(wfData));
    compRefs.clear();
    wfComp->CollectAssetReferences(compRefs);
    EXPECT_EQ(compRefs.size(), 2u);
    EXPECT_EQ(wfComp->CreateBody(Uuid::Create())->GetGeometry()->GetType(), WaterGeometryType::CUSTOM_MESH);

    WaterfallWaterComponentData emptyWfData;
    ASSERT_TRUE(wfComp->SetSettings(emptyWfData));
    EXPECT_EQ(wfComp->CreateBody(Uuid::Create())->GetGeometry()->GetType(), WaterGeometryType::SIMPLE_MESH);
}

TEST_F(WaterWorld, TransformChangesUpdateConfigRevisionModelMatrixAndWorldSampling)
{
    auto world = Create();

    const auto oceanActor = world->CreateActor("WorldOcean");
    auto      *ocean      = oceanActor->AddComponent<OceanWaterComponent>();
    ASSERT_TRUE(ocean->SetSettings(OceanWaterComponentData{}));
    std::string attachErr;
    ASSERT_TRUE(ocean->TryAttachToWorld(attachErr)) << attachErr;

    const auto riverActor = world->CreateActor("MovedRiver");
    auto      *riverXform = riverActor->GetComponent<TransformComponent>();
    ASSERT_NE(riverXform, nullptr);
    Transform  initRiverTrs;
    initRiverTrs.translation = {100.f, 2.f, 0.f};
    riverXform->SetWorldTransform(initRiverTrs);

    auto *river = riverActor->AddComponent<RiverWaterComponent>();
    RiverWaterComponentData riverData;
    riverData.params.surfaceElevation = 3.f;
    riverData.params.flowVelocity     = {5.f, 0.f};
    riverData.params.customMeshAsset  = Uuid::Create();
    riverData.params.flowMapAsset     = Uuid::Create();
    riverData.params.boundsMin        = {-10.f, -3.f, -4.f};
    riverData.params.boundsMax        = {10.f, 3.f, 4.f};
    ASSERT_TRUE(river->SetSettings(riverData));
    ASSERT_TRUE(river->TryAttachToWorld(attachErr)) << attachErr;

    const auto wfActor = world->CreateActor("MovedWaterfall");
    auto      *wfXform = wfActor->GetComponent<TransformComponent>();
    ASSERT_NE(wfXform, nullptr);
    Transform  initWfTrs;
    initWfTrs.translation = {-60.f, 1.f, 10.f};
    wfXform->SetWorldTransform(initWfTrs);

    auto *wf = wfActor->AddComponent<WaterfallWaterComponent>();
    WaterfallWaterComponentData wfData;
    wfData.params.topElevation = 15.f;
    wfData.params.dropHeight   = 10.f;
    wfData.params.boundsMin    = {-4.f, 0.f, -5.f};
    wfData.params.boundsMax    = {4.f, 15.f, 5.f};
    ASSERT_TRUE(wf->SetSettings(wfData));
    ASSERT_TRUE(wf->TryAttachToWorld(attachErr)) << attachErr;

    const auto lakeActor = world->CreateActor("OffsetLake");
    auto      *lakeXform = lakeActor->GetComponent<TransformComponent>();
    ASSERT_NE(lakeXform, nullptr);
    lakeXform->SetWorldTranslation({200.f, 0.f, -200.f});
    auto *lake = lakeActor->AddComponent<LakeWaterComponent>();
    LakeWaterComponentData lakeData;
    lakeData.params.boundsMin = {-10.f, -5.f, -10.f};
    lakeData.params.boundsMax = {10.f, 5.f, 10.f};
    ASSERT_TRUE(lake->SetSettings(lakeData));
    ASSERT_TRUE(lake->TryAttachToWorld(attachErr)) << attachErr;

    const uint64_t revBeforeMove = river->GetConfigRevision();
    const uint64_t wfRevBefore   = wf->GetConfigRevision();

    world->StartSimulation();
    world->Tick(0.05f);

    const auto session = Resolve(*world);
    ASSERT_NE(session, nullptr);
    WaterSurfaceSample s;
    ASSERT_FALSE(session->AcquireSnapshot()->SampleSurface({105.f, 0.f, 0.f}, s));
    EXPECT_EQ(s.bodyType, WaterBodyType::RIVER);
    EXPECT_NEAR(s.surfaceHeight, 5.f, 0.1f);
    EXPECT_FLOAT_EQ(s.velocity.x, 5.f);

    WaterRenderFrame frame;
    ASSERT_FALSE(session->AcquireSnapshot()->BuildRenderFrame(nullptr, frame));
    ASSERT_EQ(frame.drawCount, 4u); // Waterfall, River, Lake, default Ocean
    EXPECT_FLOAT_EQ(frame.draws[1].boundsMin.x, -10.f);
    EXPECT_FLOAT_EQ(frame.draws[1].boundsMax.x, 10.f);
    EXPECT_FLOAT_EQ(frame.draws[1].modelMatrix.v[12], 100.f);
    // Lake keeps Identity modelMatrix and offsets world bounds.
    EXPECT_FLOAT_EQ(frame.draws[2].modelMatrix.v[12], 0.f);
    EXPECT_FLOAT_EQ(frame.draws[2].boundsMin.x, 190.f);

    // Move, rotate +90 deg around Y (local +X -> world -Z), and scale River; move Waterfall.
    Transform movedRiver;
    movedRiver.translation = {300.f, 4.f, 50.f};
    movedRiver.scale       = {2.f, 1.f, 2.f};
    movedRiver.rotation    = Quaternion(PI * 0.5f, Vector3{0.f, 1.f, 0.f});
    riverXform->SetWorldTransform(movedRiver);
    EXPECT_NE(river->GetConfigRevision(), revBeforeMove);

    Transform movedWf;
    movedWf.translation = {-120.f, 5.f, -40.f};
    wfXform->SetWorldTransform(movedWf);
    EXPECT_NE(wf->GetConfigRevision(), wfRevBefore);

    world->Tick(0.05f);
    const auto updatedSnap = session->AcquireSnapshot();
    ASSERT_FALSE(updatedSnap->SampleSurface({105.f, 0.f, 0.f}, s));
    EXPECT_EQ(s.bodyType, WaterBodyType::OCEAN);

    ASSERT_FALSE(updatedSnap->SampleSurface({300.f, 0.f, 35.f}, s));
    EXPECT_EQ(s.bodyType, WaterBodyType::RIVER);
    EXPECT_NEAR(s.surfaceHeight, 7.f, 0.1f);
    EXPECT_NEAR(s.velocity.z, -10.f, 0.1f);

    ASSERT_FALSE(updatedSnap->SampleSurface({-120.f, 0.f, -40.f}, s));
    EXPECT_EQ(s.bodyType, WaterBodyType::WATERFALL);
    EXPECT_NEAR(s.surfaceHeight, 5.f + 10.f, 0.1f);

    ASSERT_FALSE(updatedSnap->BuildRenderFrame(nullptr, frame));
    const Matrix4 expectedRiverMat = riverXform->GetWorldMatrix();
    for (uint32_t i = 0; i < 16u; ++i) {
        EXPECT_NEAR(frame.draws[1].modelMatrix.v[i], expectedRiverMat.v[i], 1e-4f);
    }
    EXPECT_FLOAT_EQ(frame.draws[0].modelMatrix.v[12], -120.f);
    EXPECT_FLOAT_EQ(frame.draws[0].modelMatrix.v[13], 5.f);
    EXPECT_FLOAT_EQ(frame.draws[0].modelMatrix.v[14], -40.f);
}

TEST_F(WaterWorld, OceanAndLakeTransformChangesUpdateConfigRevisionBoundsAndSampling)
{
    auto world = Create();

    const auto oceanActor = world->CreateActor("FiniteOcean");
    auto      *oceanXform = oceanActor->GetComponent<TransformComponent>();
    ASSERT_NE(oceanXform, nullptr);
    oceanXform->SetWorldTranslation({-100.f, 0.f, 0.f});
    auto *ocean = oceanActor->AddComponent<OceanWaterComponent>();
    OceanWaterComponentData oceanData;
    oceanData.params.infinite  = false;
    oceanData.params.seaLevel  = 2.f;
    oceanData.params.boundsMin = {-20.f, -10.f, -20.f};
    oceanData.params.boundsMax = {20.f, 10.f, 20.f};
    ASSERT_TRUE(ocean->SetSettings(oceanData));
    std::string attachErr;
    ASSERT_TRUE(ocean->TryAttachToWorld(attachErr)) << attachErr;

    const auto lakeActor = world->CreateActor("MovedLake");
    auto      *lakeXform = lakeActor->GetComponent<TransformComponent>();
    ASSERT_NE(lakeXform, nullptr);
    lakeXform->SetWorldTranslation({100.f, 0.f, 0.f});
    auto *lake = lakeActor->AddComponent<LakeWaterComponent>();
    LakeWaterComponentData lakeData;
    lakeData.params.surfaceElevation = 5.f;
    lakeData.params.boundsMin        = {-10.f, -5.f, -10.f};
    lakeData.params.boundsMax        = {10.f, 5.f, 10.f};
    ASSERT_TRUE(lake->SetSettings(lakeData));
    ASSERT_TRUE(lake->TryAttachToWorld(attachErr)) << attachErr;

    const uint64_t oceanRevBefore = ocean->GetConfigRevision();
    const uint64_t lakeRevBefore  = lake->GetConfigRevision();

    world->StartSimulation();
    world->Tick(0.05f);

    const auto session = Resolve(*world);
    ASSERT_NE(session, nullptr);
    WaterSurfaceSample sample;
    ASSERT_FALSE(session->AcquireSnapshot()->SampleSurface({-100.f, 0.f, 0.f}, sample));
    EXPECT_TRUE(sample.insideWaterBody);
    EXPECT_EQ(sample.bodyType, WaterBodyType::OCEAN);
    ASSERT_FALSE(session->AcquireSnapshot()->SampleSurface({100.f, 0.f, 0.f}, sample));
    EXPECT_TRUE(sample.insideWaterBody);
    EXPECT_EQ(sample.bodyType, WaterBodyType::LAKE);

    WaterRenderFrame frame;
    ASSERT_FALSE(session->AcquireSnapshot()->BuildRenderFrame(nullptr, frame));
    ASSERT_EQ(frame.drawCount, 2u);
    EXPECT_FLOAT_EQ(frame.draws[0].boundsMin.x, 90.f);
    EXPECT_FLOAT_EQ(frame.draws[0].boundsMax.x, 110.f);
    EXPECT_FLOAT_EQ(frame.draws[1].boundsMin.x, -120.f);
    EXPECT_FLOAT_EQ(frame.draws[1].boundsMax.x, -80.f);

    oceanXform->SetWorldTranslation({-250.f, 0.f, 80.f});
    lakeXform->SetWorldTranslation({260.f, 0.f, -60.f});
    EXPECT_NE(ocean->GetConfigRevision(), oceanRevBefore);
    EXPECT_NE(lake->GetConfigRevision(), lakeRevBefore);

    world->Tick(0.05f);
    const auto updatedSnap = session->AcquireSnapshot();
    ASSERT_FALSE(updatedSnap->SampleSurface({-100.f, 0.f, 0.f}, sample));
    EXPECT_FALSE(sample.insideWaterBody);
    ASSERT_FALSE(updatedSnap->SampleSurface({100.f, 0.f, 0.f}, sample));
    EXPECT_FALSE(sample.insideWaterBody);

    ASSERT_FALSE(updatedSnap->SampleSurface({-250.f, 0.f, 80.f}, sample));
    EXPECT_TRUE(sample.insideWaterBody);
    EXPECT_EQ(sample.bodyType, WaterBodyType::OCEAN);
    ASSERT_FALSE(updatedSnap->SampleSurface({260.f, 0.f, -60.f}, sample));
    EXPECT_TRUE(sample.insideWaterBody);
    EXPECT_EQ(sample.bodyType, WaterBodyType::LAKE);

    ASSERT_FALSE(updatedSnap->BuildRenderFrame(nullptr, frame));
    ASSERT_EQ(frame.drawCount, 2u);
    EXPECT_FLOAT_EQ(frame.draws[0].boundsMin.x, 250.f);
    EXPECT_FLOAT_EQ(frame.draws[0].boundsMax.x, 270.f);
    EXPECT_FLOAT_EQ(frame.draws[0].boundsMin.z, -70.f);
    EXPECT_FLOAT_EQ(frame.draws[1].boundsMin.x, -270.f);
    EXPECT_FLOAT_EQ(frame.draws[1].boundsMax.x, -230.f);
    EXPECT_FLOAT_EQ(frame.draws[1].boundsMin.z, 60.f);
}

TEST_F(WaterWorld, SurfaceDrifterSnapsAndAdvectsWithCurrent)
{
    auto world = Create();

    const auto riverActor = world->CreateActor("DriftRiver");
    auto      *river      = riverActor->AddComponent<RiverWaterComponent>();
    RiverWaterComponentData riverData;
    riverData.params.surfaceElevation = 4.f;
    riverData.params.flowVelocity     = {5.f, 1.5f};
    riverData.params.boundsMin        = {-50.f, -5.f, -50.f};
    riverData.params.boundsMax        = {50.f, 5.f, 50.f};
    ASSERT_TRUE(river->SetSettings(riverData));
    std::string err;
    ASSERT_TRUE(river->TryAttachToWorld(err)) << err;

    const auto leafActor = world->CreateActor("FloatingLeaf");
    auto      *leafXform = leafActor->GetComponent<TransformComponent>();
    ASSERT_NE(leafXform, nullptr);
    leafXform->SetWorldTranslation({0.f, 0.f, 0.f});
    auto *drifter = leafActor->AddComponent<WaterSurfaceDrifterComponent>();
    WaterSurfaceDrifterComponentData drifterData;
    drifterData.enabled        = true;
    drifterData.driftScale     = 1.f;
    drifterData.normalBlend    = 1.f;
    drifterData.verticalOffset = 0.25f;
    ASSERT_TRUE(drifter->SetSettings(drifterData));
    ASSERT_TRUE(drifter->TryAttachToWorld(err)) << err;

    world->StartSimulation();
    world->Tick(0.2f);
    world->Tick(0.2f);

    const auto pos = leafXform->GetWorldTransform().translation;
    EXPECT_GT(pos.x, 1.5f);
    EXPECT_GT(pos.z, 0.4f);
    EXPECT_NEAR(pos.y, 4.25f, 0.1f);
}

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    auto *ctx = SerializationContext::Get();
    sky::content::RegisterContentAssets(ctx);
    RegisterWaterMetadata(ctx);
    ReflectWaterBodyComponents(ctx);
    ctx->Register<WaterReader>("WaterTestReader");
    return RUN_ALL_TESTS();
}
