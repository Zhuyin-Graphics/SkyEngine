#include "ComponentTestTypes.h"

#include <atomic>
#include <thread>

// TEST_F(ComponentTest, ActorHierarchy)
//{
//     {
//         std::unique_ptr<World> world(World::CreateWorld());
//
//         auto *actor1 = world->CreateActor();
//         auto *actor2 = world->CreateActor();
//         auto *actor3 = world->CreateActor();
//
//         actor3->SetParent(actor1);
//         ASSERT_EQ(actor1->GetChildren()[0], actor3);
//         ASSERT_EQ(actor2->GetChildren().size(), 0);
//         ASSERT_EQ(actor3->GetParent(), actor1);
//
//         actor3->SetParent(actor2);
//         ASSERT_EQ(actor1->GetChildren().size(), 0);
//         ASSERT_EQ(actor2->GetChildren()[0], actor3);
//         ASSERT_EQ(actor3->GetParent(), actor2);
//     }
//
//     {
//         std::unique_ptr<World> world(World::CreateWorld());
//
//         auto *actor1 = world->CreateActor();
//         auto *actor2 = world->CreateActor();
//         auto *actor3 = world->CreateActor();
//
//         actor2->SetParent(actor1);
//         actor3->SetParent(actor2);
//
//         world->DestroyActor(actor1);
//         ASSERT_EQ(actor2->GetChildren()[0], actor3);
//         ASSERT_EQ(actor2->GetParent(), world->GetRoot());
//         ASSERT_EQ(actor3->GetParent(), actor2);
//     }
//
// }

TEST_F(ComponentTest, TransformComponentTest)
{
    TransformComponent transformComponent;
    SetValue(transformComponent, "scale", Vector3(1, 1, 1));
    SetValue(transformComponent, "rotation", Vector3(0, 0, 0));
    SetValue(transformComponent, "translation", Vector3(1, 2, 3));

    const auto &data = transformComponent.GetData();
    ASSERT_EQ(data.local.scale.x, 1.f);
    ASSERT_EQ(data.local.scale.y, 1.f);
    ASSERT_EQ(data.local.scale.z, 1.f);

    ASSERT_EQ(data.local.rotation.x, 0.f);
    ASSERT_EQ(data.local.rotation.y, 0.f);
    ASSERT_EQ(data.local.rotation.z, 0.f);
    ASSERT_EQ(data.local.rotation.w, 1.f);

    ASSERT_EQ(data.local.translation.x, 1.f);
    ASSERT_EQ(data.local.translation.y, 2.f);
    ASSERT_EQ(data.local.translation.z, 3.f);
}

TEST_F(ComponentTest, RemoveComponentDetaches)
{
    LifecycleComponent::AttachCount = 0;
    LifecycleComponent::DetachCount = 0;

    std::unique_ptr<World> pWorld(World::CreateWorld());
    auto                   actor = pWorld->CreateActor();

    auto *comp = actor->AddComponent<LifecycleComponent>();
    ASSERT_NE(comp, nullptr);
    ASSERT_EQ(LifecycleComponent::AttachCount, 1);

    actor->RemoveComponent<LifecycleComponent>();
    ASSERT_EQ(LifecycleComponent::DetachCount, 1);
    ASSERT_EQ(actor->GetComponent<LifecycleComponent>(), nullptr);
}

TEST_F(ComponentTest, UnknownComponentTypeIsSafe)
{
    std::unique_ptr<World> pWorld(World::CreateWorld());
    auto                   actor = pWorld->CreateActor();

    ASSERT_EQ(actor->AddComponent(Uuid::Create()), nullptr);
    actor->RemoveComponent(Uuid::Create());
}

TEST_F(ComponentTest, RejectedRemovalPreservesComponentsAndWholeActorCanDetach)
{
    LifecycleComponent::AttachCount = 0;
    LifecycleComponent::DetachCount = 0;
    std::unique_ptr<World> world(World::CreateWorld());
    auto                  *actor     = world->CreateActor();
    auto                  *component = actor->AddComponent<LifecycleComponent>();
    auto                  *guard     = actor->AddComponent<ComponentRemovalGuard>();
    ASSERT_TRUE(component);
    ASSERT_TRUE(guard);
    guard->protectedType = component->GetTypeId();

    EXPECT_FALSE(actor->DetachComponent(component->GetTypeId()));
    EXPECT_FALSE(actor->RemoveComponent<LifecycleComponent>());
    EXPECT_EQ(actor->GetLastError(), "Component is required by a sibling");
    EXPECT_EQ(actor->GetComponent<LifecycleComponent>(), component);
    EXPECT_EQ(actor->GetComponent<ComponentRemovalGuard>(), guard);
    EXPECT_EQ(component->GetActor(), actor);
    EXPECT_EQ(LifecycleComponent::DetachCount, 0);

    auto detached = world->DetachFromWorld(actor);
    ASSERT_TRUE(detached);
    EXPECT_EQ(LifecycleComponent::DetachCount, 1);
    EXPECT_FALSE(detached->RemoveComponent<LifecycleComponent>());
    EXPECT_TRUE(detached->RemoveComponent<ComponentRemovalGuard>());
    EXPECT_TRUE(detached->RemoveComponent<LifecycleComponent>());
    EXPECT_EQ(LifecycleComponent::DetachCount, 1);
    EXPECT_TRUE(detached->GetLastError().empty());
}

TEST_F(ComponentTest, WorldResetDetaches)
{
    LifecycleComponent::AttachCount = 0;
    LifecycleComponent::DetachCount = 0;

    std::unique_ptr<World> pWorld(World::CreateWorld());
    auto                   actor = pWorld->CreateActor();
    actor->AddComponent<LifecycleComponent>();
    ASSERT_EQ(LifecycleComponent::DetachCount, 0);

    pWorld->Reset();
    ASSERT_EQ(LifecycleComponent::DetachCount, 1);
}

TEST_F(ComponentTest, DetachReattachKeepsSingleEntry)
{
    std::unique_ptr<World> pWorld(World::CreateWorld());
    auto                  *actor = pWorld->CreateActor();
    ASSERT_EQ(pWorld->GetActors().size(), 1u);

    auto owned = pWorld->DetachFromWorld(actor);
    ASSERT_NE(owned, nullptr);
    ASSERT_EQ(pWorld->GetActors().size(), 0u);

    pWorld->AttachToWorld(std::move(owned));
    ASSERT_EQ(pWorld->GetActors().size(), 1u);
}

TEST_F(ComponentTest, LocalSetDoesNotCompoundGlobal)
{
    std::unique_ptr<World> pWorld(World::CreateWorld());
    auto                   parent = pWorld->CreateActor();
    auto                   child  = pWorld->CreateActor();

    auto *pt = parent->GetComponent<TransformComponent>();
    auto *ct = child->GetComponent<TransformComponent>();

    pt->SetLocalTranslation(Vector3(5.f, 0.f, 0.f));

    ct->SetLocalTranslation(Vector3(1.f, 0.f, 0.f));
    ct->SetParentPreserveLocal(pt);
    ExpectTranslation(ct->GetWorldTransform(), 6.f, 0.f, 0.f);

    ct->SetLocalTranslation(Vector3(2.f, 0.f, 0.f));
    ExpectTranslation(ct->GetWorldTransform(), 7.f, 0.f, 0.f);
}

TEST_F(ComponentTest, ParentMovePropagatesToChild)
{
    std::unique_ptr<World> pWorld(World::CreateWorld());
    auto                   parent = pWorld->CreateActor();
    auto                   child  = pWorld->CreateActor();

    auto *pt = parent->GetComponent<TransformComponent>();
    auto *ct = child->GetComponent<TransformComponent>();

    ct->SetLocalTranslation(Vector3(1.f, 0.f, 0.f));
    ct->SetParentPreserveLocal(pt);

    pt->SetLocalTranslation(Vector3(10.f, 0.f, 0.f));
    ExpectTranslation(ct->GetWorldTransform(), 11.f, 0.f, 0.f);
}

TEST_F(ComponentTest, ReparentPreservesWorld)
{
    std::unique_ptr<World> pWorld(World::CreateWorld());
    auto                   parent = pWorld->CreateActor();
    auto                   child  = pWorld->CreateActor();

    parent->GetComponent<TransformComponent>()->SetLocalTranslation(Vector3(10.f, 0.f, 0.f));

    auto *ct = child->GetComponent<TransformComponent>();
    ct->SetLocalTranslation(Vector3(1.f, 0.f, 0.f));
    ExpectTranslation(ct->GetWorldTransform(), 1.f, 0.f, 0.f);

    child->SetParent(parent);
    ExpectTranslation(ct->GetWorldTransform(), 1.f, 0.f, 0.f);
    ExpectTranslation(ct->GetLocalTransform(), -9.f, 0.f, 0.f);
}

TEST_F(ComponentTest, CycleIsRejected)
{
    std::unique_ptr<World> pWorld(World::CreateWorld());
    auto                   a1 = pWorld->CreateActor();
    auto                   a2 = pWorld->CreateActor();

    auto *t1 = a1->GetComponent<TransformComponent>();
    auto *t2 = a2->GetComponent<TransformComponent>();

    t2->SetParentPreserveLocal(t1);
    ASSERT_EQ(t2->GetParent(), t1);

    t1->SetParentPreserveLocal(t2);
    ASSERT_EQ(t1->GetParent(), nullptr);
}

TEST_F(ComponentTest, ReflectionReplicatedFlag)
{
    const auto &typeId     = TypeInfoObj<TestComponent>::Get()->RtInfo()->registeredId;
    const auto &dataTypeId = TypeInfoObj<TestComponentData>::Get()->RtInfo()->registeredId;

    auto *memberA = GetTypeMember("a", typeId);
    auto *memberB = GetTypeMember("b", typeId);
    ASSERT_NE(memberA, nullptr);
    ASSERT_NE(memberB, nullptr);
    EXPECT_TRUE(IsReplicated(*memberA));
    EXPECT_FALSE(IsReplicated(*memberB));

    // The flag lives on the component accessor node, not the data struct node.
    auto *dataA = GetTypeMember("a", dataTypeId);
    ASSERT_NE(dataA, nullptr);
    EXPECT_FALSE(IsReplicated(*dataA));
}

TEST_F(ComponentTest, ActorLookupConsistentAfterDetach)
{
    std::unique_ptr<World> pWorld(World::CreateWorld());
    Uuid                   idA = Uuid::CreateWithSeed(201);
    Uuid                   idB = Uuid::CreateWithSeed(202);
    Uuid                   idC = Uuid::CreateWithSeed(203);

    pWorld->CreateActor(idA);
    auto b = pWorld->CreateActor(idB);
    pWorld->CreateActor(idC);

    pWorld->DetachFromWorld(b);

    ASSERT_EQ(pWorld->GetActors().size(), 2u);
    ASSERT_NE(pWorld->GetActorByUuid(idA), nullptr);
    ASSERT_EQ(pWorld->GetActorByUuid(idB), nullptr);
    ASSERT_NE(pWorld->GetActorByUuid(idC), nullptr);

    pWorld->CreateActor(idB);
    ASSERT_NE(pWorld->GetActorByUuid(idB), nullptr);
}

TEST_F(ComponentTest, ReflectedDataCannotBeConstructedAsAComponent)
{
    Actor      actor(Uuid::Create());
    const auto dataId = TypeInfo<TestComponentData>::RegisteredId();
    EXPECT_EQ(actor.AddComponent(dataId), nullptr);
    EXPECT_EQ(actor.AddComponent(Uuid::Create()), nullptr);
    std::stringstream stream;
    stream << "{\"uuid\":\"" << Uuid::Create().ToString() << "\",\"name\":\"bad\",\"components\":[{\"type\":\"" << dataId.ToString()
           << "\",\"data\":{}}]}";
    IStreamArchive   input(stream);
    JsonInputArchive json(input);
    std::string      error;
    EXPECT_FALSE(actor.LoadJson(json, &error));
    EXPECT_FALSE(error.empty());
    EXPECT_TRUE(actor.GetComponents().empty());
}


TEST_F(ComponentTest, PersistentSchemaAndReferencesHaveOneAtomicRegistration)
{
    ComponentFactory factory;
    const auto       component = Uuid::Create();
    const auto      *schema    = TypeInfoObj<TestComponentData>::Get()->RtInfo();
    const auto       collect   = +[](const void *, std::vector<ComponentAssetReference> &, std::string &) { return true; };
    EXPECT_FALSE(factory.RegisterPersistentDataType(component, nullptr, collect));
    EXPECT_EQ(factory.GetPersistentDataType(component), nullptr);
    EXPECT_EQ(factory.GetPersistentAssetReferences(component), nullptr);
    ASSERT_TRUE(factory.RegisterPersistentDataType(component, schema, collect));
    EXPECT_EQ(factory.GetPersistentDataType(component), schema);
    EXPECT_EQ(factory.GetPersistentAssetReferences(component), collect);
    const auto different = +[](const void *, std::vector<ComponentAssetReference> &, std::string &) { return false; };
    EXPECT_FALSE(factory.RegisterPersistentDataType(component, TypeInfoObj<TransformData>::Get()->RtInfo(), different));
    EXPECT_FALSE(factory.RegisterPersistentDataType(component, schema, ComponentFactory::PersistentReferenceCollector{nullptr}));
    EXPECT_EQ(factory.GetPersistentDataType(component), schema);
    EXPECT_EQ(factory.GetPersistentAssetReferences(component), collect);
}

TEST_F(ComponentTest, ConflictingRuntimeSchemaCannotInstallReferenceCollector)
{
    ComponentFactory factory;
    factory.RegisterComponent<TestComponent>("Test");
    const auto component = TypeInfo<TestComponent>::RegisteredId();
    const auto collect   = +[](const void *, std::vector<ComponentAssetReference> &, std::string &) { return true; };
    EXPECT_FALSE(factory.RegisterPersistentDataType(component, TypeInfoObj<TransformData>::Get()->RtInfo(), collect));
    EXPECT_EQ(factory.GetPersistentDataType(component), TypeInfoObj<TestComponentData>::Get()->RtInfo());
    EXPECT_EQ(factory.GetPersistentAssetReferences(component), nullptr);
    EXPECT_TRUE(factory.RegisterPersistentDataType(component, TypeInfoObj<TestComponentData>::Get()->RtInfo(), collect));
    EXPECT_EQ(factory.GetPersistentAssetReferences(component), collect);
}

TEST_F(ComponentTest, FactorySupportsStrongAnchorRegistrationAndUnregistration)
{
    ComponentFactory factory;
    const auto       expectedId = MakeComponentTypeId(kSingleSourceComponentName);
    EXPECT_EQ(expectedId, TypeInfo<SingleSourceComponent>::RegisteredId());

    ASSERT_TRUE(factory.RegisterPersistentDataType<SingleSourceAssetData>(kSingleSourceComponentName, ValidateSingleSourceData));
    factory.RegisterComponent<SingleSourceComponent>(ComponentFactory::ComponentRegistration{{Name("TestSys")}, nullptr, {}});

    EXPECT_TRUE(factory.Contains(expectedId));
    const auto *info = factory.Find(expectedId);
    ASSERT_NE(info, nullptr);
    EXPECT_EQ(info->typeId, expectedId);
    EXPECT_EQ(info->requiredSubSystems.size(), 1u);
    EXPECT_EQ(factory.GetPersistentDataType(expectedId), TypeInfoObj<SingleSourceAssetData>::Get()->RtInfo());
    EXPECT_EQ(factory.GetPersistentDataValidator(expectedId), ValidateSingleSourceData);

    EXPECT_TRUE(factory.UnregisterComponent(expectedId));
    EXPECT_FALSE(factory.Contains(expectedId));
    EXPECT_EQ(factory.Find(expectedId), nullptr);
    EXPECT_FALSE(factory.UnregisterComponent(expectedId));
    // Persistent metadata remains independently registered until explicitly unregistered.
    EXPECT_EQ(factory.GetPersistentDataType(expectedId), TypeInfoObj<SingleSourceAssetData>::Get()->RtInfo());
    EXPECT_TRUE(factory.UnregisterPersistentDataType(expectedId));
    EXPECT_EQ(factory.GetPersistentDataType(expectedId), nullptr);
    EXPECT_FALSE(factory.UnregisterPersistentDataType(expectedId));
}

TEST_F(ComponentTest, ApplyPersistentDataValidatesMutatesAndBroadcastsChange)
{
    struct ChangeListener final : IComponentChangeEvent {
        uint32_t       events = 0;
        ComponentBase *last   = nullptr;
        std::string    field;
        void           OnComponentDataChanged(ComponentBase &component, std::string_view fieldName) override
        {
            ++events;
            last  = &component;
            field = std::string(fieldName);
        }
    };

    std::unique_ptr<World> world(World::CreateWorld());
    ChangeListener         listener;
    ComponentChangeEvent::Connect(world.get(), &listener);

    auto *actor = world->CreateActor();
    auto *comp  = actor->AddComponent<SingleSourceComponent>();
    ASSERT_NE(comp, nullptr);

    SingleSourceAssetData invalid{TaggedAssetRef<"Mesh">(Uuid::Create()), -5, "bad"};
    std::string           error;
    EXPECT_FALSE(comp->ApplyPersistentData(&invalid, error, "count"));
    EXPECT_EQ(error, "count must be non-negative");
    EXPECT_EQ(comp->GetData().count, 0);
    EXPECT_EQ(comp->changeCount, 0u);
    EXPECT_EQ(listener.events, 0u);

    const Uuid            meshId = Uuid::Create();
    SingleSourceAssetData valid{TaggedAssetRef<"Mesh">(meshId), 42, "hero"};
    error.clear();
    EXPECT_TRUE(comp->ApplyPersistentData(&valid, error, "count"));
    EXPECT_EQ(comp->GetData().mesh.GetId(), meshId);
    EXPECT_EQ(comp->GetData().count, 42);
    EXPECT_EQ(comp->GetData().tag, "hero");
    EXPECT_EQ(comp->changeCount, 1u);
    EXPECT_EQ(comp->lastChangedField, "count");
    EXPECT_EQ(listener.events, 1u);
    EXPECT_EQ(listener.last, comp);
    EXPECT_EQ(listener.field, "count");

    ComponentChangeEvent::DisConnect(world.get(), &listener);
}

TEST_F(ComponentTest, CollectAssetReferencesUsesSingleSourcePersistentData)
{
    const Uuid            meshId = Uuid::Create();
    SingleSourceComponent comp;
    SingleSourceAssetData value{TaggedAssetRef<"Mesh">(meshId), 1, "mesh"};
    std::string           error;
    ASSERT_TRUE(comp.ApplyPersistentData(&value, error));

    std::vector<ComponentAssetReference> onlineRefs;
    comp.CollectAssetReferences(onlineRefs);
    ASSERT_EQ(onlineRefs.size(), 1u);
    EXPECT_EQ(onlineRefs[0].uuid, meshId);
    EXPECT_EQ(onlineRefs[0].type, "Mesh");

    std::vector<ComponentAssetReference> offlineRefs;
    CollectPersistentAssetReferences(comp.GetPersistentDataType(), comp.GetPersistentData(), offlineRefs);
    ASSERT_EQ(offlineRefs.size(), 1u);
    EXPECT_EQ(offlineRefs[0].uuid, meshId);
    EXPECT_EQ(offlineRefs[0].type, "Mesh");
}

TEST_F(ComponentTest, OptInTickAndRollbackLeaveNoStaleEntries)
{
    std::unique_ptr<World> world(World::CreateWorld());
    auto                  *actor = world->CreateActor();

    auto *ticking = actor->AddComponent<OptInTickComponent>();
    auto *passive = actor->AddComponent<PassiveTickComponent>();
    ASSERT_NE(ticking, nullptr);
    ASSERT_NE(passive, nullptr);
    EXPECT_EQ(actor->AddComponent<FailingAttachTickComponent>(), nullptr);

    world->Tick(0.016f);
    EXPECT_EQ(ticking->tickCount, 1u);
    EXPECT_EQ(ticking->postTickCount, 1u);
    EXPECT_EQ(passive->tickCount, 0u);
    EXPECT_EQ(passive->postTickCount, 0u);

    auto detachedComp = actor->DetachComponent(ticking->GetTypeId());
    ASSERT_NE(detachedComp, nullptr);
    world->Tick(0.016f);
    EXPECT_EQ(ticking->tickCount, 1u);
    EXPECT_EQ(ticking->postTickCount, 1u);

    ASSERT_TRUE(actor->AttachComponent(detachedComp));
    world->Tick(0.016f);
    EXPECT_EQ(ticking->tickCount, 2u);
    EXPECT_EQ(ticking->postTickCount, 2u);

    auto detachedActor = world->DetachFromWorld(actor);
    ASSERT_NE(detachedActor, nullptr);
    world->Tick(0.016f);
    EXPECT_EQ(ticking->tickCount, 2u);
    EXPECT_EQ(ticking->postTickCount, 2u);
}

TEST_F(ComponentTest, ActorFlatStorageConstAccessAndWorldSimulationState)
{
    std::unique_ptr<World> world(World::CreateWorld());
    EXPECT_FALSE(world->IsSimulating());
    world->StartSimulation();
    EXPECT_TRUE(world->IsSimulating());
    world->StopSimulation();
    EXPECT_FALSE(world->IsSimulating());
    world->StartSimulation();
    EXPECT_TRUE(world->IsSimulating());
    world->Reset();
    EXPECT_FALSE(world->IsSimulating());

    auto *actor = world->CreateActor();
    actor->AddComponent<TestComponent>();
    actor->AddComponent<SingleSourceComponent>();

    const Actor &constActor = *actor;
    EXPECT_TRUE(constActor.HasComponent<TransformComponent>());
    EXPECT_TRUE(constActor.HasComponent<TestComponent>());
    EXPECT_TRUE(constActor.HasComponent<SingleSourceComponent>());
    EXPECT_FALSE(constActor.HasComponent<LifecycleComponent>());
    EXPECT_NE(constActor.GetComponent<SingleSourceComponent>(), nullptr);
    EXPECT_EQ(constActor.GetComponent<LifecycleComponent>(), nullptr);

    const auto &components = constActor.GetComponents();
    ASSERT_EQ(components.size(), 3u);
    EXPECT_TRUE(components[0].first < components[1].first);
    EXPECT_TRUE(components[1].first < components[2].first);
}

TEST_F(ComponentTest, WorldStreamingClonesViaPersistentDataWithoutJsonRoundTrip)
{
    std::unique_ptr<World> world(World::CreateWorld());
    auto                   defActor = std::make_unique<Actor>(Uuid::Create());
    defActor->SetName("Streamed");
    defActor->AddComponent<TransformComponent>();
    auto *srcComp = defActor->AddComponent<SingleSourceComponent>();
    ASSERT_NE(srcComp, nullptr);

    const Uuid            meshId = Uuid::Create();
    SingleSourceAssetData data{TaggedAssetRef<"Mesh">(meshId), 7, "streamed"};
    std::string           error;
    ASSERT_TRUE(srcComp->ApplyPersistentData(&data, error));
    const Uuid actorId = defActor->GetUuid();

    std::vector<std::unique_ptr<Actor>> defs;
    defs.push_back(std::move(defActor));

    const Uuid cellId = Uuid::Create();
    ASSERT_TRUE(world->GetStreaming().AddCell(cellId, defs, error, WorldCellTarget::Active)) << error;
    world->Tick(0.016f);

    EXPECT_EQ(world->GetStreaming().GetState(cellId), WorldCellState::Active);
    auto *liveActor = world->GetActorByUuid(actorId);
    ASSERT_NE(liveActor, nullptr);
    auto *liveComp = liveActor->GetComponent<SingleSourceComponent>();
    ASSERT_NE(liveComp, nullptr);
    EXPECT_EQ(liveComp->GetData().mesh.GetId(), meshId);
    EXPECT_EQ(liveComp->GetData().count, 7);
    EXPECT_EQ(liveComp->GetData().tag, "streamed");
    EXPECT_EQ(liveComp->loadJsonCount, 0u);
    EXPECT_EQ(srcComp->saveJsonCount, 0u);
}

TEST_F(ComponentTest, SetPersistentFieldAndEditDataValidateAndNotify)
{
    std::unique_ptr<World> world(World::CreateWorld());
    auto                  *actor = world->CreateActor();
    auto                  *comp  = actor->AddComponent<SingleSourceComponent>();
    ASSERT_NE(comp, nullptr);

    std::string error;
    EXPECT_FALSE(comp->SetPersistentField("count", Any(-1), &error));
    EXPECT_EQ(error, "count must be non-negative");
    EXPECT_EQ(comp->GetData().count, 0);
    EXPECT_EQ(comp->changeCount, 0u);

    EXPECT_FALSE(comp->SetPersistentField("count", Any(std::string("wrongType")), &error));
    EXPECT_FALSE(comp->SetPersistentField("nonexistent", Any(1), &error));

    EXPECT_TRUE(comp->SetPersistentField("count", Any(int32_t{9}), &error));
    EXPECT_EQ(comp->GetData().count, 9);
    EXPECT_EQ(comp->changeCount, 1u);
    EXPECT_EQ(comp->lastChangedField, "count");

    EXPECT_FALSE(comp->EditData([](SingleSourceAssetData &d) { d.count = -2; }, "count", &error));
    EXPECT_EQ(comp->GetData().count, 9);
    EXPECT_EQ(comp->changeCount, 1u);

    EXPECT_TRUE(comp->EditData([](SingleSourceAssetData &d) {
        d.count = 15;
        d.tag   = "edited";
    }, "tag", &error));
    EXPECT_EQ(comp->GetData().count, 15);
    EXPECT_EQ(comp->GetData().tag, "edited");
    EXPECT_EQ(comp->changeCount, 2u);
    EXPECT_EQ(comp->lastChangedField, "tag");
}

namespace {
    class RecordingTransformListener final : public ITransformEvent {
    public:
        explicit RecordingTransformListener(std::string inName, std::vector<std::string> *inOrder = nullptr)
            : name(std::move(inName)), order(inOrder)
        {
        }

        std::string                    name;
        std::vector<std::string>      *order = nullptr;
        uint32_t                       count = 0u;
        Transform                      lastGlobal;
        Transform                      lastLocal;

        void OnTransformChanged(const Transform &global, const Transform &local) override
        {
            ++count;
            lastGlobal = global;
            lastLocal  = local;
            if (order != nullptr) {
                order->push_back(name);
            }
        }
    };
} // namespace

TEST_F(ComponentTest, ScopedTransformBatchCoalescesRepeatedWritesAndEvents)
{
    std::unique_ptr<World> world(World::CreateWorld());
    auto                  *rootActor = world->CreateActor("Root");
    auto                  *midActor  = world->CreateActor("Mid");
    auto                  *leafActor = world->CreateActor("Leaf");

    auto *root = rootActor->GetComponent<TransformComponent>();
    auto *mid  = midActor->GetComponent<TransformComponent>();
    auto *leaf = leafActor->GetComponent<TransformComponent>();

    mid->SetLocalTranslation(Vector3(1.f, 0.f, 0.f));
    mid->SetParentPreserveLocal(root);
    leaf->SetLocalTranslation(Vector3(2.f, 0.f, 0.f));
    leaf->SetParentPreserveLocal(mid);

    std::vector<std::string>     notifyOrder;
    RecordingTransformListener   rootListener{"Root", &notifyOrder};
    RecordingTransformListener   midListener{"Mid", &notifyOrder};
    RecordingTransformListener   leafListener{"Leaf", &notifyOrder};
    EventBinder<ITransformEvent> rootBinder;
    EventBinder<ITransformEvent> midBinder;
    EventBinder<ITransformEvent> leafBinder;
    rootBinder.Bind(&rootListener, rootActor);
    midBinder.Bind(&midListener, midActor);
    leafBinder.Bind(&leafListener, leafActor);

    const uint64_t rootCountBefore = root->GetRecomputeCount();
    const uint64_t midCountBefore  = mid->GetRecomputeCount();
    const uint64_t leafCountBefore = leaf->GetRecomputeCount();

    {
        ScopedTransformBatch outer(*world);
        EXPECT_TRUE(world->IsTransformBatchActive());
        {
            ScopedTransformBatch inner(*world);
            for (int i = 1; i <= 50; ++i) {
                root->SetLocalTranslation(Vector3(static_cast<float>(i), 0.f, 0.f));
                root->SetLocalScale(Vector3(1.f, 1.f, 1.f));
            }
            for (int i = 1; i <= 10; ++i) {
                leaf->SetLocalTranslation(Vector3(static_cast<float>(i), 2.f, 0.f));
            }
            EXPECT_TRUE(world->HasDirtyTransforms());
            EXPECT_TRUE(root->IsWorldDirty());
            EXPECT_TRUE(mid->IsWorldDirty());
            EXPECT_TRUE(leaf->IsWorldDirty());
            EXPECT_EQ(root->GetRecomputeCount(), rootCountBefore);
            EXPECT_EQ(mid->GetRecomputeCount(), midCountBefore);
            EXPECT_EQ(leaf->GetRecomputeCount(), leafCountBefore);
            EXPECT_EQ(rootListener.count, 0u);
            EXPECT_EQ(midListener.count, 0u);
            EXPECT_EQ(leafListener.count, 0u);
        }
        // Exiting the nested batch must not flush prematurely.
        EXPECT_TRUE(world->IsTransformBatchActive());
        EXPECT_TRUE(world->HasDirtyTransforms());
        EXPECT_EQ(rootListener.count, 0u);
    }

    EXPECT_FALSE(world->IsTransformBatchActive());
    EXPECT_FALSE(world->HasDirtyTransforms());
    EXPECT_FALSE(root->IsWorldDirty());
    EXPECT_FALSE(mid->IsWorldDirty());
    EXPECT_FALSE(leaf->IsWorldDirty());

    // Exactly one recompute and one event per node, with final coalesced values (no compounding).
    EXPECT_EQ(root->GetRecomputeCount(), rootCountBefore + 1u);
    EXPECT_EQ(mid->GetRecomputeCount(), midCountBefore + 1u);
    EXPECT_EQ(leaf->GetRecomputeCount(), leafCountBefore + 1u);

    EXPECT_EQ(rootListener.count, 1u);
    EXPECT_EQ(midListener.count, 1u);
    EXPECT_EQ(leafListener.count, 1u);
    ASSERT_EQ(notifyOrder.size(), 3u);
    EXPECT_EQ(notifyOrder[0], "Root");
    EXPECT_EQ(notifyOrder[1], "Mid");
    EXPECT_EQ(notifyOrder[2], "Leaf");

    ExpectTranslation(root->GetWorldTransform(), 50.f, 0.f, 0.f);
    ExpectTranslation(mid->GetWorldTransform(), 51.f, 0.f, 0.f);
    ExpectTranslation(leaf->GetWorldTransform(), 61.f, 2.f, 0.f);
    ExpectTranslation(leafListener.lastGlobal, 61.f, 2.f, 0.f);
    EXPECT_NEAR(leaf->GetWorldMatrix()[3][0], 61.f, 1e-4f);
    EXPECT_NEAR(leaf->GetWorldMatrix()[3][1], 2.f, 1e-4f);
}

TEST_F(ComponentTest, ScopedTransformBatchHandlesWorldSettersReparentAndDetachMidBatch)
{
    std::unique_ptr<World> world(World::CreateWorld());
    auto                  *parentActor    = world->CreateActor("Parent");
    auto                  *childActor     = world->CreateActor("Child");
    auto                  *siblingActor   = world->CreateActor("Sibling");
    auto                  *reparentActor  = world->CreateActor("Reparent");
    auto                  *transientActor = world->CreateActor("Transient");
    auto                  *dyingParentAct = world->CreateActor("DyingParent");
    auto                  *orphanChildAct = world->CreateActor("OrphanChild");

    auto *parent      = parentActor->GetComponent<TransformComponent>();
    auto *child       = childActor->GetComponent<TransformComponent>();
    auto *sibling     = siblingActor->GetComponent<TransformComponent>();
    auto *reparent    = reparentActor->GetComponent<TransformComponent>();
    auto *transient   = transientActor->GetComponent<TransformComponent>();
    auto *dyingParent = dyingParentAct->GetComponent<TransformComponent>();
    auto *orphanChild = orphanChildAct->GetComponent<TransformComponent>();

    child->SetParentPreserveLocal(parent);
    sibling->SetLocalTranslation(Vector3(2.f, 0.f, 0.f));
    sibling->SetParentPreserveLocal(parent);
    reparent->SetLocalTranslation(Vector3(3.f, 0.f, 0.f));
    dyingParent->SetLocalTranslation(Vector3(4.f, 0.f, 0.f));
    orphanChild->SetLocalTranslation(Vector3(5.f, 0.f, 0.f));
    orphanChild->SetParentPreserveLocal(dyingParent);

    RecordingTransformListener   parentListener{"Parent"};
    RecordingTransformListener   childListener{"Child"};
    RecordingTransformListener   siblingListener{"Sibling"};
    EventBinder<ITransformEvent> parentBinder;
    EventBinder<ITransformEvent> childBinder;
    EventBinder<ITransformEvent> siblingBinder;
    parentBinder.Bind(&parentListener, parentActor);
    childBinder.Bind(&childListener, childActor);
    siblingBinder.Bind(&siblingListener, siblingActor);

    std::unique_ptr<Actor> detachedTransient;
    {
        ScopedTransformBatch batch(*world);
        parent->SetLocalTranslation(Vector3(10.f, 0.f, 0.f));
        transient->SetLocalTranslation(Vector3(7.f, 8.f, 9.f));

        // Mid-batch world setter resolves ancestor chain without losing parent's pending event or sibling's dirty flag.
        child->SetWorldTranslation(Vector3(15.f, 3.f, 0.f));

        // Mid-batch world-preserving reparent resolves against parent's new batched world transform.
        reparent->SetParent(parent);

        // Detaching a dirty actor mid-batch resolves its world transform cleanly and leaves no dangling entry.
        detachedTransient = world->DetachFromWorld(transientActor);
        ASSERT_NE(detachedTransient, nullptr);
        const auto *detachedTr = detachedTransient->GetComponent<TransformComponent>();
        EXPECT_FALSE(detachedTr->IsWorldDirty());
        ExpectTranslation(detachedTr->GetWorldTransform(), 7.f, 8.f, 9.f);
        EXPECT_NEAR(detachedTr->GetWorldMatrix()[3][0], 7.f, 1e-4f);

        // Destroying a dirty parent mid-batch reparents its child to root and flushes cleanly.
        dyingParent->SetLocalTranslation(Vector3(40.f, 0.f, 0.f));
        EXPECT_TRUE(orphanChild->IsWorldDirty());
        world->DetachFromWorld(dyingParentAct).reset();
    }

    EXPECT_FALSE(world->HasDirtyTransforms());
    EXPECT_EQ(parentListener.count, 1u);
    EXPECT_EQ(childListener.count, 1u);
    EXPECT_EQ(siblingListener.count, 1u);

    ExpectTranslation(parent->GetWorldTransform(), 10.f, 0.f, 0.f);
    ExpectTranslation(child->GetLocalTransform(), 5.f, 3.f, 0.f);
    ExpectTranslation(child->GetWorldTransform(), 15.f, 3.f, 0.f);
    ExpectTranslation(sibling->GetWorldTransform(), 12.f, 0.f, 0.f);
    ExpectTranslation(reparent->GetLocalTransform(), -7.f, 0.f, 0.f);
    ExpectTranslation(reparent->GetWorldTransform(), 3.f, 0.f, 0.f);
    EXPECT_EQ(orphanChild->GetParent(), nullptr);
    EXPECT_FALSE(orphanChild->IsWorldDirty());
    ExpectTranslation(orphanChild->GetWorldTransform(), 5.f, 0.f, 0.f);
    EXPECT_NEAR(orphanChild->GetWorldMatrix()[3][0], 5.f, 1e-4f);
}

TEST_F(ComponentTest, WorldTickFlushesDirtyTransformsAndSupportsConcurrentMultithreadedReads)
{
    std::unique_ptr<World> world(World::CreateWorld());
    constexpr uint32_t     kRootCount = 32u;
    constexpr uint32_t     kChainLen  = 4u;

    std::vector<const TransformComponent *> allTransforms;
    std::vector<float>                      expectedWorldX;
    allTransforms.reserve(kRootCount * kChainLen);
    expectedWorldX.reserve(kRootCount * kChainLen);

    std::vector<TransformComponent *> roots;
    roots.reserve(kRootCount);

    for (uint32_t r = 0; r < kRootCount; ++r) {
        auto *rootActor = world->CreateActor();
        auto *parent    = rootActor->GetComponent<TransformComponent>();
        roots.push_back(parent);
        allTransforms.push_back(parent);
        const float rootX = static_cast<float>(r + 1u) * 10.f;
        expectedWorldX.push_back(rootX);

        float accumX = rootX;
        for (uint32_t d = 1; d < kChainLen; ++d) {
            auto *nodeActor = world->CreateActor();
            auto *node      = nodeActor->GetComponent<TransformComponent>();
            node->SetLocalTranslation(Vector3(static_cast<float>(d), 0.f, 0.f));
            node->SetParentPreserveLocal(parent);
            accumX += static_cast<float>(d);
            allTransforms.push_back(node);
            expectedWorldX.push_back(accumX);
            parent = node;
        }
    }

    // Queue batched writes and rely on World::Tick phase sync to flush before parallel readers start.
    world->BeginTransformBatch();
    for (uint32_t r = 0; r < kRootCount; ++r) {
        roots[r]->SetLocalTranslation(Vector3(static_cast<float>(r + 1u) * 10.f, 0.f, 0.f));
    }
    EXPECT_TRUE(world->HasDirtyTransforms());
    world->Tick(0.016f);
    EXPECT_FALSE(world->HasDirtyTransforms());
    world->EndTransformBatch();

    std::atomic<uint32_t> mismatches{0u};
    constexpr uint32_t    kThreadCount = 4u;
    constexpr uint32_t    kIterations  = 500u;
    std::vector<std::thread> workers;
    workers.reserve(kThreadCount);
    for (uint32_t t = 0; t < kThreadCount; ++t) {
        workers.emplace_back([&]() {
            for (uint32_t iter = 0; iter < kIterations; ++iter) {
                for (size_t i = 0; i < allTransforms.size(); ++i) {
                    const auto     *tr     = allTransforms[i];
                    const Transform &worldT = tr->GetWorldTransform();
                    const Matrix4   &worldM = tr->GetWorldMatrix();
                    if (std::fabs(worldT.translation.x - expectedWorldX[i]) > 1e-4f ||
                        std::fabs(worldM[3][0] - expectedWorldX[i]) > 1e-4f ||
                        std::fabs(worldM[3][3] - 1.f) > 1e-4f) {
                        mismatches.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            }
        });
    }
    for (auto &worker : workers) {
        worker.join();
    }
    EXPECT_EQ(mismatches.load(), 0u);
}

TEST_F(ComponentTest, NonUniformScaleUnderRotationPreservesExactWorldMatrixShearAndFlag)
{
    std::unique_ptr<World> world(World::CreateWorld());
    auto                  *parentActor = world->CreateActor("NonUniformParent");
    auto                  *childActor  = world->CreateActor("RotatedChild");
    auto                  *leafActor   = world->CreateActor("ShearedLeaf");

    auto *parent = parentActor->GetComponent<TransformComponent>();
    auto *child  = childActor->GetComponent<TransformComponent>();
    auto *leaf   = leafActor->GetComponent<TransformComponent>();

    parent->SetLocalScale(Vector3(2.f, 1.f, 1.f));
    child->SetLocalRotation(Quaternion(0.5f * PI, Vector3(0.f, 1.f, 0.f)));
    child->SetParentPreserveLocal(parent);
    leaf->SetLocalTranslation(Vector3(1.f, 0.f, 0.f));
    leaf->SetParentPreserveLocal(child);

    EXPECT_FALSE(parent->HasShearedWorldMatrix());
    EXPECT_TRUE(child->HasShearedWorldMatrix());
    EXPECT_TRUE(leaf->HasShearedWorldMatrix());

    // Exact affine matrix maps child local X (1,0,0) -> (0,0,-1) and Z (0,0,1) -> (2,0,0).
    const Matrix4 &childMat = child->GetWorldMatrix();
    const Vector4  childX   = childMat * Vector4(1.f, 0.f, 0.f, 1.f);
    const Vector4  childZ   = childMat * Vector4(0.f, 0.f, 1.f, 1.f);
    EXPECT_NEAR(childX.x, 0.f, 1e-4f);
    EXPECT_NEAR(childX.y, 0.f, 1e-4f);
    EXPECT_NEAR(childX.z, -1.f, 1e-4f);
    EXPECT_NEAR(childZ.x, 2.f, 1e-4f);
    EXPECT_NEAR(childZ.y, 0.f, 1e-4f);
    EXPECT_NEAR(childZ.z, 0.f, 1e-4f);

    // Leaf world position in exact affine matrix is childMat * (1,0,0,1) = (0,0,-1).
    const Matrix4 &leafMat = leaf->GetWorldMatrix();
    EXPECT_NEAR(leafMat[3][0], 0.f, 1e-4f);
    EXPECT_NEAR(leafMat[3][1], 0.f, 1e-4f);
    EXPECT_NEAR(leafMat[3][2], -1.f, 1e-4f);

    // Restoring uniform parent scale clears the shear flag across the subtree.
    parent->SetLocalScale(Vector3(2.f, 2.f, 2.f));
    EXPECT_FALSE(child->HasShearedWorldMatrix());
    EXPECT_FALSE(leaf->HasShearedWorldMatrix());
    EXPECT_NEAR(leaf->GetWorldMatrix()[3][2], -2.f, 1e-4f);
}

TEST_F(ComponentTest, PreparedTransformUpdatesRejectsDirtyBatchAndUpdatesWorldMatrix)
{
    const WorldPtr world       = World::CreateWorld();
    auto          *parentActor = world->CreateActor("BatchParent");
    auto          *childActor  = world->CreateActor("BatchChild");

    auto *parent = parentActor->GetComponent<TransformComponent>();
    auto *child  = childActor->GetComponent<TransformComponent>();
    child->SetLocalTranslation(Vector3(1.f, 0.f, 0.f));
    child->SetParentPreserveLocal(parent);

    Transform newParent;
    newParent.translation = Vector3(5.f, 0.f, 0.f);
    newParent.scale       = Vector3(2.f, 1.f, 1.f);
    Transform newChild;
    newChild.translation = Vector3(1.f, 0.f, 0.f);
    newChild.rotation    = Quaternion(0.5f * PI, Vector3(0.f, 1.f, 0.f));

    const TransformUpdate    updates[]{{parent, newParent}, {child, newChild}};
    PreparedTransformUpdates prepared;
    std::string              error;

    {
        ScopedTransformBatch batch(*world);
        parent->SetLocalTranslation(Vector3(1.f, 0.f, 0.f));
        EXPECT_FALSE(PreparedTransformUpdates::Prepare(updates, prepared, error));

        world->FlushDirtyTransforms();
        ASSERT_TRUE(PreparedTransformUpdates::Prepare(updates, prepared, error)) << error;
        ASSERT_TRUE(prepared.Check(error)) << error;
        prepared.Commit();
        prepared.Notify();
    }

    EXPECT_TRUE(child->HasShearedWorldMatrix());
    EXPECT_NEAR(child->GetWorldMatrix()[3][0], 7.f, 1e-4f);
    const Vector4 childXAxis = child->GetWorldMatrix() * Vector4(1.f, 0.f, 0.f, 0.f);
    EXPECT_NEAR(childXAxis.x, 0.f, 1e-4f);
    EXPECT_NEAR(childXAxis.z, -1.f, 1e-4f);
}
