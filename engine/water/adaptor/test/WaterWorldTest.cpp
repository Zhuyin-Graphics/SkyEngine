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
#include <physics/IPhysicsSystem.h>
#include <water/IWaterSession.h>
#include <water/assets/WaterArchive.h>
#include <water/world/WaterBodyComponents.h>
#include <water/world/WaterBuoyancyComponent.h>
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

    const auto *riverType      = factory->GetPersistentDataType(TypeInfo<RiverWaterComponent>::RegisteredId());
    const auto  riverValidator = factory->GetPersistentDataValidator(TypeInfo<RiverWaterComponent>::RegisteredId());
    ASSERT_NE(riverType, nullptr);
    ASSERT_NE(riverValidator, nullptr);
    RiverWaterComponentData riverData;
    riverData.customMeshAsset = TaggedAssetRef<"AuroraMesh">(riverMesh);
    riverData.flowMapAsset    = TaggedAssetRef<"AuroraTexture">(riverFlow);
    std::vector<ComponentAssetReference> refs;
    std::string                          err;
    ASSERT_TRUE(riverValidator(&riverData, err)) << err;
    CollectPersistentAssetReferences(riverType, &riverData, refs);
    ASSERT_EQ(refs.size(), 2u);
    EXPECT_EQ(refs[0].uuid, riverFlow);
    EXPECT_EQ(refs[0].type, "AuroraTexture");
    EXPECT_EQ(refs[1].uuid, riverMesh);
    EXPECT_EQ(refs[1].type, "AuroraMesh");

    refs.clear();
    RiverWaterComponentData emptyRiverData;
    ASSERT_TRUE(riverValidator(&emptyRiverData, err)) << err;
    CollectPersistentAssetReferences(riverType, &emptyRiverData, refs);
    EXPECT_TRUE(refs.empty());

    const auto *wfType      = factory->GetPersistentDataType(TypeInfo<WaterfallWaterComponent>::RegisteredId());
    const auto  wfValidator = factory->GetPersistentDataValidator(TypeInfo<WaterfallWaterComponent>::RegisteredId());
    ASSERT_NE(wfType, nullptr);
    ASSERT_NE(wfValidator, nullptr);
    WaterfallWaterComponentData wfData;
    wfData.customMeshAsset = TaggedAssetRef<"AuroraMesh">(wfMesh);
    wfData.flowMapAsset    = TaggedAssetRef<"AuroraTexture">(wfFlow);
    ASSERT_TRUE(wfValidator(&wfData, err)) << err;
    CollectPersistentAssetReferences(wfType, &wfData, refs);
    ASSERT_EQ(refs.size(), 2u);
    EXPECT_EQ(refs[0].uuid, wfFlow);
    EXPECT_EQ(refs[0].type, "AuroraTexture");
    EXPECT_EQ(refs[1].uuid, wfMesh);
    EXPECT_EQ(refs[1].type, "AuroraMesh");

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

TEST_F(WaterWorld, WorldResetStopsSimulationUntilStartSimulationCalledAgain)
{
    auto world = Create();
    world->StartSimulation();
    world->Tick(0.1f);

    const auto beforeReset = Resolve(*world);
    ASSERT_NE(beforeReset, nullptr);
    ASSERT_GT(beforeReset->AcquireSnapshot()->simulationSeconds, 0.0);

    world->Reset();
    // Tick without calling StartSimulation() again: simulation must remain stopped/idle.
    world->Tick(0.1f);
    world->Tick(0.1f);

    const auto res = Interface<IWaterWorldProvider>::Get()->GetApi()->Resolve(world->GetRuntimeId());
    if (const auto *session = std::get_if<std::shared_ptr<IWaterSession>>(&res); session && *session) {
        const auto snap = (*session)->AcquireSnapshot();
        ASSERT_NE(snap, nullptr);
        EXPECT_DOUBLE_EQ(snap->simulationSeconds, 0.0);
        EXPECT_EQ(snap->stamp.tick, 0u);
    }
}

TEST_F(WaterWorld, SurfaceDrifterRespectsPausedSessionAndTimeScale)
{
    auto world = Create();

    const auto riverActor = world->CreateActor("ScaledDriftRiver");
    auto      *river      = riverActor->AddComponent<RiverWaterComponent>();
    RiverWaterComponentData riverData;
    riverData.params.surfaceElevation = 4.f;
    riverData.params.flowVelocity     = {4.f, 0.f};
    riverData.params.boundsMin        = {-50.f, -5.f, -50.f};
    riverData.params.boundsMax        = {50.f, 5.f, 50.f};
    ASSERT_TRUE(river->SetSettings(riverData));
    std::string err;
    ASSERT_TRUE(river->TryAttachToWorld(err)) << err;

    const auto leafActor = world->CreateActor("ScaledLeaf");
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
    world->Tick(0.05f);
    const auto session = Resolve(*world);
    ASSERT_NE(session, nullptr);

    // Paused session must stop drifter advection.
    ASSERT_TRUE(std::holds_alternative<uint64_t>(session->Enqueue({WaterCommandType::PAUSE})));
    world->Tick(0.05f);
    ASSERT_TRUE(session->AcquireSnapshot()->paused);
    const auto posPaused = leafXform->GetWorldTransform().translation;
    world->Tick(0.2f);
    world->Tick(0.2f);
    const auto posAfterPausedTicks = leafXform->GetWorldTransform().translation;
    EXPECT_NEAR(posAfterPausedTicks.x, posPaused.x, 1e-4f);
    EXPECT_NEAR(posAfterPausedTicks.z, posPaused.z, 1e-4f);

    // Resume with timeScale = 0.25: raw 0.4 s -> scaled 0.1 s -> dx = 0.4 m.
    WaterCommand setSlow;
    setSlow.type  = WaterCommandType::SET_TIME_SCALE;
    setSlow.value = 0.25;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(session->Enqueue({WaterCommandType::RESUME})));
    ASSERT_TRUE(std::holds_alternative<uint64_t>(session->Enqueue(setSlow)));
    world->Tick(0.05f);
    const auto posScale025Start = leafXform->GetWorldTransform().translation;
    world->Tick(0.2f);
    world->Tick(0.2f);
    const auto posScale025End = leafXform->GetWorldTransform().translation;
    EXPECT_NEAR(posScale025End.x - posScale025Start.x, 0.4f, 0.05f);

    // timeScale = 2.0: raw 0.1 s -> scaled 0.2 s -> dx = 0.8 m.
    WaterCommand setFast;
    setFast.type  = WaterCommandType::SET_TIME_SCALE;
    setFast.value = 2.0;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(session->Enqueue(setFast)));
    world->Tick(0.05f);
    const auto posScale2Start = leafXform->GetWorldTransform().translation;
    world->Tick(0.1f);
    const auto posScale2End = leafXform->GetWorldTransform().translation;
    EXPECT_NEAR(posScale2End.x - posScale2Start.x, 0.8f, 0.05f);
}

TEST_F(WaterWorld, BuoyancyComponentPhysicsStepBridgeAndBedProviderLifecycle)
{
    class FakePhysicsWorld final : public phy::IPhysicsWorld {
    public:
        phy::PhysicsBackendCaps caps;
        phy::PhysicsObjectId    bodyId{7u, 1u};
        Transform               bodyTransform;
        Vector3                 linearVelocity{3.f, -2.f, 0.f};
        Vector3                 angularVelocity{0.f, 1.f, 0.f};
        uint32_t                wakeCount       = 0;
        uint32_t                forceCalls      = 0;
        Vector3                 totalForce{};
        bool                    setVelCalled    = false;
        Vector3                 lastAngularVel{};

        const phy::PhysicsBackendCaps &GetCaps() const override { return caps; }
        phy::PhysicsStatus             SetOptions(const phy::PhysicsOptions &) override { return {}; }
        phy::PhysicsOptions            GetOptions() const override { return {}; }
        phy::PhysicsStatus             GetLastStatus() const override { return {}; }
        phy::PhysicsMaterialId         CreateMaterial(const phy::PhysicsMaterialData &) override { return {}; }
        bool                           DestroyMaterial(phy::PhysicsMaterialId) override { return false; }
        bool                           GetMaterial(phy::PhysicsMaterialId, phy::PhysicsMaterialData &) const override { return false; }
        phy::PhysicsObjectId           CreateBody(const phy::PhysicsBodyDesc &) override { return {}; }
        bool                           DestroyObject(phy::PhysicsObjectId) override { return false; }
        bool                           HasObject(phy::PhysicsObjectId id) const override { return id == bodyId; }
        bool                           GetBodyTransform(phy::PhysicsObjectId id, Transform &out) const override
        {
            if (id != bodyId)
                return false;
            out = bodyTransform;
            return true;
        }
        bool SetBodyTransform(phy::PhysicsObjectId id, const Transform &t) override
        {
            if (id != bodyId)
                return false;
            bodyTransform = t;
            return true;
        }
        void SetInterpolationAlpha(float) override {}
        bool GetInterpolatedTransform(phy::PhysicsObjectId id, Transform &out) const override { return GetBodyTransform(id, out); }
        bool GetBodyVelocity(phy::PhysicsObjectId id, Vector3 &l, Vector3 &a) const override
        {
            if (id != bodyId)
                return false;
            l = linearVelocity;
            a = angularVelocity;
            return true;
        }
        bool SetBodyVelocity(phy::PhysicsObjectId id, const Vector3 &l, const Vector3 &a) override
        {
            if (id != bodyId)
                return false;
            linearVelocity  = l;
            angularVelocity = a;
            lastAngularVel  = a;
            setVelCalled    = true;
            return true;
        }
        bool ApplyForce(phy::PhysicsObjectId id, const Vector3 &f, const Vector3 &) override
        {
            if (id != bodyId)
                return false;
            ++forceCalls;
            totalForce += f;
            return true;
        }
        bool ApplyImpulse(phy::PhysicsObjectId, const Vector3 &, const Vector3 &) override { return false; }
        bool SetBodyFilter(phy::PhysicsObjectId, const phy::CollisionFilter &) override { return false; }
        bool SetBodyMaterial(phy::PhysicsObjectId, phy::PhysicsMaterialId) override { return false; }
        bool Wake(phy::PhysicsObjectId id) override
        {
            if (id != bodyId)
                return false;
            ++wakeCount;
            return true;
        }
        phy::PhysicsObjectId     CreateConstraint(const phy::ConstraintDesc &) override { return {}; }
        bool                     DestroyConstraint(phy::PhysicsObjectId) override { return false; }
        phy::PhysicsObjectId     CreateCharacter(const phy::CharacterDesc &) override { return {}; }
        bool                     DestroyCharacter(phy::PhysicsObjectId) override { return false; }
        phy::CharacterMoveResult MoveCharacter(phy::PhysicsObjectId, const Vector3 &) override
        {
            return phy::CharacterMoveResult::NotAttached;
        }
        bool GetCharacterState(phy::PhysicsObjectId, phy::CharacterState &) const override { return false; }
        bool SetCharacterTransform(phy::PhysicsObjectId, const Transform &) override { return false; }
        bool SetCharacterCapsule(phy::PhysicsObjectId, float, float) override { return false; }
        phy::PhysicsStatus Step(float) override { return {}; }
        bool Raycast(const Vector3 &, const Vector3 &, float, const phy::PhysicsQueryFilter &, phy::PhysicsQueryHit &) const override
        {
            return false;
        }
        bool Sweep(const phy::ShapeDesc &, const Transform &, const Vector3 &, float, const phy::PhysicsQueryFilter &, phy::PhysicsQueryHit &) const override
        {
            return false;
        }
        void Overlap(const phy::ShapeDesc &, const Transform &, const phy::PhysicsQueryFilter &, std::vector<phy::PhysicsQueryOverlap> &) const override {}
        void DrainEvents(std::vector<phy::PhysicsEvent> &) override {}
        void CollectDebugGeometry(uint32_t, phy::PhysicsDebugGeometry &) const override {}
        phy::PhysicsWorldStats GetStats() const override { return {}; }
        bool CaptureState(phy::PhysicsWorldState &, phy::PhysicsSnapshotScope) const override { return false; }
        bool RestoreState(const phy::PhysicsWorldState &) override { return false; }
    };

    class FakePhysicsSystem final : public phy::IPhysicsSystem {
    public:
        FakePhysicsWorld                                      physWorld;
        std::vector<std::shared_ptr<phy::IPhysicsStepListener>> listeners;

        phy::IPhysicsWorld *GetWorld() const override { return const_cast<FakePhysicsWorld *>(&physWorld); }
        void                SetSimulating(bool) override {}
        bool                IsSimulating() const override { return true; }
        void                SingleStep() override { Tick(1.f / 60.f); }
        phy::PhysicsStatus  AddStepListener(std::shared_ptr<phy::IPhysicsStepListener> l) override
        {
            listeners.push_back(std::move(l));
            return {};
        }
        void RemoveStepListener(const phy::IPhysicsStepListener *l) override
        {
            std::erase_if(listeners, [l](const auto &e) { return e.get() == l; });
        }
        void GatherCollisionMeshes(std::vector<phy::CollisionMeshInstance> &) const override {}
        void Tick(float dt) override
        {
            auto snap = listeners;
            for (const auto &l : snap)
                (void)l->BeforePhysicsStep(physWorld, dt);
            (void)physWorld.Step(dt);
            for (const auto &l : snap)
                (void)l->AfterPhysicsStep(physWorld, dt);
        }
    };

    class FixedBed final : public IWaterBedHeightProvider {
    public:
        explicit FixedBed(float h) : height(h) {}
        bool QueryBedHeight(const Vector3 &, float &outBedHeight) const override
        {
            outBedHeight = height;
            return true;
        }
        float height = -6.f;
    };

    // Reflection & persistent data validator checks.
    EXPECT_NE(SerializationContext::Get()->FindType("WaterBuoyancyComponent"), nullptr);
    EXPECT_NE(SerializationContext::Get()->FindType("WaterBuoyancyComponentData"), nullptr);
    EXPECT_NE(ComponentFactory::Get()->GetPersistentDataValidator(TypeInfo<WaterBuoyancyComponent>::RegisteredId()), nullptr);

    auto  world      = Create();
    auto *fakePhys   = new FakePhysicsSystem();
    fakePhys->physWorld.bodyTransform.translation = {0.f, -0.5f, 0.f};
    world->AddSubSystem(Name(phy::PHYSICS_SYSTEM_NAME.data()), fakePhys);

    const auto oceanActor = world->CreateActor("Ocean");
    auto      *ocean      = oceanActor->AddComponent<OceanWaterComponent>();
    OceanWaterComponentData oceanData;
    oceanData.params.seaLevel                = 0.f;
    oceanData.params.fft.enabled             = false;
    oceanData.gerstner.waveCount             = 0;
    oceanData.enableWaveParticles            = true;
    ASSERT_TRUE(ocean->SetSettings(oceanData));
    std::string err;
    ASSERT_TRUE(ocean->TryAttachToWorld(err)) << err;

    const auto boatActor = world->CreateActor("Boat");
    auto      *buoy      = boatActor->AddComponent<WaterBuoyancyComponent>();
    buoy->BindPhysicsBody(fakePhys->physWorld.bodyId, 100.f, true);
    ASSERT_TRUE(buoy->TryAttachToWorld(err)) << err;

    auto *provider = Interface<IWaterWorldProvider>::Get()->GetApi();
    ASSERT_FALSE(provider->SetBedHeightProvider(world->GetRuntimeId(), std::make_shared<FixedBed>(-6.f)));

    world->StartSimulation();
    world->Tick(0.05f);

    EXPECT_GT(fakePhys->physWorld.wakeCount, 0u);
    EXPECT_EQ(fakePhys->physWorld.forceCalls, 4u);
    EXPECT_GT(fakePhys->physWorld.totalForce.y, 0.f);
    EXPECT_TRUE(fakePhys->physWorld.setVelCalled);
    EXPECT_LT(fakePhys->physWorld.lastAngularVel.y, 1.f);
    EXPECT_GT(buoy->GetWakeEmitterState().emittedCount, 0u);

    // Advance one more tick so the enqueued wake disturbance is stepped into the WaterSnapshot.
    world->Tick(0.05f);
    const auto session = Resolve(*world);
    ASSERT_NE(session, nullptr);
    WaterSurfaceSample sample;
    ASSERT_FALSE(session->AcquireSnapshot()->SampleSurface({0.f, 0.f, 0.f}, sample));
    EXPECT_NEAR(sample.waterDepth, sample.surfaceHeight + 6.f, 1e-3f);
    EXPECT_GT(sample.surfaceHeight, 0.01f);

    // Bed-height provider survives World::Reset() until cleared.
    world->Reset();
    world->StartSimulation();
    world->Tick(0.05f);
    const auto afterReset = Resolve(*world);
    ASSERT_NE(afterReset, nullptr);
    ASSERT_FALSE(afterReset->AcquireSnapshot()->SampleSurface({0.f, 0.f, 0.f}, sample));
    EXPECT_NEAR(sample.waterDepth, sample.surfaceHeight + 6.f, 1e-3f);

    ASSERT_FALSE(provider->SetBedHeightProvider(world->GetRuntimeId(), nullptr));
    ASSERT_FALSE(afterReset->AcquireSnapshot()->SampleSurface({0.f, 0.f, 0.f}, sample));
    EXPECT_GT(sample.waterDepth, 10.f);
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
