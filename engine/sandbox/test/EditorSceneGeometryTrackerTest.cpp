#include <aurora/adaptor/components/DirectLightComponent.h>
#include <aurora/adaptor/components/StaticMeshComponent.h>
#include <aurora/adaptor/renderer/RenderSceneBridge.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/SceneEntityIdAllocator.h>
#include <aurora/resource/MeshBuilder.h>
#include <editor/render/EditorSceneGeometryTracker.h>
#include <editor/render/SceneOverlayRegistry.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>
#include <gtest/gtest.h>
#include "scene/CpuSceneStore.h"

#include <array>
#include <set>
#include <vector>

using namespace sky;
using namespace sky::aurora;
using namespace sky::editor;

namespace {
    constexpr SceneId TRACKER_SCENE{0, 1};

    struct TrackerMeshSource final : ISceneResourceSource {
        std::shared_ptr<RenderResourceHost> host         = RenderResourceHost::Create();
        bool                                pending      = false;
        bool                                staticOpaque = false;

        std::shared_ptr<RenderResourceHost> GetResourceHost() const noexcept override
        {
            return host;
        }

        uint64_t Revision() const override
        {
            return staticOpaque ? 2u : 1u;
        }

        SceneResourceResult ResolveMesh(const Uuid &id, const Uuid &, RendererInfo) override
        {
            if (pending)
                return {};
            auto                          data = std::make_shared<SceneMeshResources>();
            RenderResourceKey             mesh{id, 1, 1}, material{Uuid::CreateWithSeed(901), 1, 1};
            const std::array<Vector3, 3>  positions{{{0.f, 0.f, 0.f}, {1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}}};
            const std::array<uint32_t, 3> indices{0u, 1u, 2u};
            auto                          built     = MeshBuilder().SetPositions(positions).SetIndices(indices).Build();
            auto                          meshProxy = host->CreateMeshWithMetadata(std::get<MeshGeometryData>(std::move(built)), id, 1u, 1u);
            auto                          matProxy  = host->CreateMaterialWithData({}, material.product, 1u, 1u);
            auto                          instProxy = matProxy.GetDefaultInstance();
            data->parts.push_back({.part           = 0,
                                   .mesh           = {mesh, 1},
                                   .material       = {material, 1},
                                   .meshHandle     = meshProxy.GetHandle(),
                                   .materialHandle = instProxy.GetHandle(),
                                   .surface        = staticOpaque ? SceneSurfaceFacts::StaticOpaque() : SceneSurfaceFacts{}});
            data->meshes.push_back(std::move(meshProxy));
            data->materials.push_back(std::move(matProxy));
            data->materialInstances.push_back(std::move(instProxy));
            data->lod0SubMeshCount = 1u;
            return std::shared_ptr<const SceneMeshResources>(std::move(data));
        }
    };

    template <typename T>
    std::vector<T> ExtractCommands(const FramePacket &packet)
    {
        std::vector<T> result;
        for (const auto &command : packet.commands)
            if (const auto *value = std::get_if<T>(&command))
                result.push_back(*value);
        return result;
    }

    class EditorGeometryTrackerTest : public testing::Test {
    protected:
        void SetUp() override
        {
            tracker.SetEnabled(&bridge, true);
        }
        void TearDown() override
        {
            bridge.SetObserver(nullptr);
        }
        FramePacket Sync()
        {
            FramePacket packet;
            packet.sequence = ++sequence;
            EXPECT_FALSE(bridge.Append(packet, TRACKER_SCENE));
            return packet;
        }
        Actor *MeshActor()
        {
            auto *actor = world->CreateActor();
            actor->AddComponent<StaticMeshComponent>()->SetMeshUuid(Uuid::CreateWithSeed(900));
            return actor;
        }

        WorldPtr                         world  = World::CreateWorld();
        std::shared_ptr<TrackerMeshSource> source = std::make_shared<TrackerMeshSource>();
        EditorSceneGeometryTracker       tracker;
        RenderSceneBridge                bridge{RendererInfo{.backend = API::VULKAN}, source};
        uint64_t                         sequence = 0;
    };

    class ProbeOverlay final : public ISceneOverlay {
    public:
        void Append(FramePacket &packet, const SceneOverlayContext &context) override
        {
            assignedEntities.push_back(context.entity);
            if (!created) {
                packet.commands.push_back(CreateRenderEntity{.id = context.entity});
                created = true;
            }
        }
        void Retire(FramePacket &packet) override
        {
            if (created && !assignedEntities.empty()) {
                packet.commands.push_back(DestroyRenderEntity{assignedEntities.back()});
                created = false;
            }
        }
        void OnEvent(const RendererEvent &) override
        {
        }
        void OnRendererStopped() override
        {
            created = false;
        }

        std::vector<RenderEntityRef> assignedEntities;
        bool                         created = false;
    };
} // namespace

TEST_F(EditorGeometryTrackerTest, OwnedGeometrySnapshotTracksParentsAndSurvivesWorldRetirement)
{
    auto *parent = world->CreateActor();
    auto *actor  = MeshActor();
    actor->GetComponent<TransformComponent>()->SetParentPreserveLocal(parent->GetComponent<TransformComponent>());
    bridge.SetWorld(world.Get());
    Sync();
    const auto first = tracker.Snapshot();
    ASSERT_TRUE(first);
    ASSERT_EQ(first->instances.size(), 1u);
    EXPECT_EQ(first->instances[0].actor, actor->GetUuid());
    EXPECT_EQ(first->instances[0].state, SceneGeometryState::READY);
    ASSERT_TRUE(first->instances[0].resources);
    Sync();
    EXPECT_EQ(tracker.Snapshot()->revision, first->revision);
    EXPECT_EQ(tracker.Snapshot(), first);
    parent->GetComponent<TransformComponent>()->SetLocalTranslation({2, 3, 4});
    Sync();
    EXPECT_GT(tracker.Snapshot()->revision, first->revision);
    EXPECT_EQ(tracker.Snapshot()->instances[0].world.v[12], 2);
    EXPECT_EQ(tracker.Snapshot()->baseVersion, first->version);
    EXPECT_EQ(tracker.Snapshot()->changed.size(), 1u);
    EXPECT_EQ(tracker.Snapshot()->instances[0].generation, first->instances[0].generation);
    EXPECT_EQ(tracker.Snapshot()->instances[0].geometryRevision, first->instances[0].geometryRevision);
    EXPECT_GT(tracker.Snapshot()->instances[0].transformRevision, first->instances[0].transformRevision);
    EXPECT_EQ(first->instances[0].world.v[12], 0);
    ASSERT_FALSE(first->instances[0].resources->meshes.empty());
    EXPECT_TRUE(first->instances[0].resources->meshes[0].IsValid());
    const auto activeCpu = first->instances[0].resources->meshes[0].GetCpuGeometry();
    ASSERT_NE(activeCpu, nullptr);
    EXPECT_EQ(activeCpu->positions.size(), 3u);
    bridge.SetWorld(nullptr);
    world.Reset(nullptr);
    EXPECT_FALSE(tracker.Snapshot());
    EXPECT_TRUE(first->instances[0].resources->meshes[0].IsValid());
    EXPECT_EQ(source->host->GetCpuGeometrySubscriberCount(first->instances[0].resources->meshes[0].GetHandle()), 0u);
    auto retainedMesh = first->instances[0].resources->meshes[0];
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(retainedMesh.SubscribeCpuGeometry()));
    const auto retainedCpu = retainedMesh.GetCpuGeometry();
    ASSERT_NE(retainedCpu, nullptr);
    EXPECT_EQ(retainedCpu->positions.size(), 3u);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(retainedMesh.UnsubscribeCpuGeometry()));
}

TEST_F(EditorGeometryTrackerTest, PendingReadinessDoesNotInvalidateUnchangedClickContext)
{
    MeshActor();
    source->pending = true;
    bridge.SetWorld(world.Get());
    Sync();
    const auto pending = tracker.Snapshot();
    ASSERT_TRUE(pending);
    ASSERT_EQ(pending->instances.size(), 1u);
    EXPECT_EQ(pending->instances[0].state, SceneGeometryState::PENDING);
    source->pending = false;
    Sync();
    ASSERT_TRUE(tracker.Snapshot());
    EXPECT_EQ(tracker.Snapshot()->revision, pending->revision);
    EXPECT_EQ(tracker.Snapshot()->instances[0].state, SceneGeometryState::READY);
    EXPECT_EQ(tracker.Snapshot()->instances[0].geometryRevision, pending->instances[0].geometryRevision);
    EXPECT_GT(tracker.Snapshot()->instances[0].readinessRevision, pending->instances[0].readinessRevision);
}

TEST_F(EditorGeometryTrackerTest, HighlightMappingUsesLiveIdentityAndSurfaceContract)
{
    source->staticOpaque          = true;
    auto                   *actor = MeshActor();
    const std::vector<Uuid> ids{actor->GetUuid()};
    bridge.SetWorld(world.Get());
    const auto packet  = Sync();
    const auto created = ExtractCommands<CreateRenderEntity>(packet);
    ASSERT_EQ(created.size(), 1u);
    EXPECT_EQ(tracker.HighlightEntities(bridge, ids), (std::vector<RenderEntityRef>{created.front().id}));
    source->staticOpaque = false;
    Sync();
    EXPECT_TRUE(tracker.HighlightEntities(bridge, ids).empty());
    EXPECT_EQ(bridge.Entities(ids).size(), 1u);
    actor->AddComponent<DirectLightComponent>();
    source->staticOpaque = true;
    Sync();
    EXPECT_EQ(bridge.Entities(ids).size(), 2u);
    EXPECT_EQ(tracker.HighlightEntities(bridge, ids), (std::vector<RenderEntityRef>{created.front().id}));
    bridge.SetWorld(nullptr);
    EXPECT_TRUE(bridge.Entities(ids).empty());
    EXPECT_TRUE(tracker.HighlightEntities(bridge, ids).empty());
}

TEST_F(EditorGeometryTrackerTest, IncrementalDirtySyncPatchesSnapshotIncrementally)
{
    constexpr size_t     COUNT = 32;
    std::vector<Actor *> actors;
    actors.reserve(COUNT);
    for (size_t i = 0; i < COUNT; ++i) {
        auto *actor = world->CreateActor();
        actor->GetComponent<TransformComponent>()->SetLocalTranslation({static_cast<float>(i), 0.f, 0.f});
        actor->AddComponent<StaticMeshComponent>()->SetMeshUuid(Uuid::CreateWithSeed(2000 + static_cast<uint32_t>(i)));
        actors.push_back(actor);
    }

    bridge.SetWorld(world.Get());
    Sync();
    const auto initialSnapshot = tracker.Snapshot();
    ASSERT_NE(initialSnapshot, nullptr);
    ASSERT_EQ(initialSnapshot->instances.size(), COUNT);

    Sync();
    EXPECT_EQ(tracker.Snapshot(), initialSnapshot);

    Actor *movedActor = actors[11];
    movedActor->GetComponent<TransformComponent>()->SetLocalTranslation({100.f, 20.f, -5.f});
    Sync();
    const auto movedSnapshot = tracker.Snapshot();
    ASSERT_NE(movedSnapshot, nullptr);
    EXPECT_EQ(movedSnapshot->baseVersion, initialSnapshot->version);
    EXPECT_EQ(movedSnapshot->instances.size(), COUNT);
    ASSERT_EQ(movedSnapshot->changed.size(), 1u);
    EXPECT_TRUE(movedSnapshot->removed.empty());
    EXPECT_EQ(movedSnapshot->instances[movedSnapshot->changed.front()].actor, movedActor->GetUuid());
    EXPECT_FLOAT_EQ(movedSnapshot->instances[movedSnapshot->changed.front()].world.v[12], 100.f);

    const Uuid detachedId = actors[3]->GetUuid();
    auto       detached   = world->DetachFromWorld(actors[3]);
    ASSERT_NE(detached, nullptr);
    Sync();
    const auto detachedSnapshot = tracker.Snapshot();
    ASSERT_NE(detachedSnapshot, nullptr);
    EXPECT_EQ(detachedSnapshot->baseVersion, movedSnapshot->version);
    EXPECT_EQ(detachedSnapshot->instances.size(), COUNT - 1u);
    EXPECT_TRUE(detachedSnapshot->changed.empty());
    ASSERT_EQ(detachedSnapshot->removed.size(), 1u);
    EXPECT_EQ(detachedSnapshot->removed.front(), detachedId);

    ASSERT_NE(world->AttachToWorld(std::move(detached)), nullptr);
    Sync();
    const auto reattachedSnapshot = tracker.Snapshot();
    ASSERT_NE(reattachedSnapshot, nullptr);
    EXPECT_EQ(reattachedSnapshot->baseVersion, detachedSnapshot->version);
    EXPECT_EQ(reattachedSnapshot->instances.size(), COUNT);
    ASSERT_EQ(reattachedSnapshot->changed.size(), 1u);
    EXPECT_EQ(reattachedSnapshot->instances[reattachedSnapshot->changed.front()].actor, detachedId);
    EXPECT_TRUE(reattachedSnapshot->removed.empty());
}

TEST(SceneOverlayRegistryTest, LargeSceneBeyond8192EntitiesDoesNotCollideWithOverlays)
{
    constexpr uint32_t kSceneActorCount = 8250u;
    constexpr SceneId  kScene{0, 1};

    auto  allocator = std::make_shared<SceneEntityIdAllocator>();
    auto  source    = std::make_shared<TrackerMeshSource>();
    WorldPtr world  = World::CreateWorld();
    for (uint32_t i = 0; i < kSceneActorCount; ++i) {
        auto *actor = world->CreateActor();
        actor->AddComponent<DirectLightComponent>();
    }

    RenderSceneBridge bridge{RendererInfo{.backend = API::VULKAN}, source, allocator};
    bridge.SetWorld(world.Get());

    auto *overlays = SceneOverlayRegistry::Get();
    auto  overlayA = std::make_shared<ProbeOverlay>();
    auto  overlayB = std::make_shared<ProbeOverlay>();
    ASSERT_TRUE(overlays->Add("test.phase4c.overlay.a", overlayA));
    ASSERT_TRUE(overlays->Add("test.phase4c.overlay.b", overlayB));

    FramePacket packet;
    packet.sequence = 1;
    packet.commands.push_back(CreateScene{kScene, {Name("large-editor-scene")}});
    ASSERT_FALSE(bridge.Append(packet, kScene));
    overlays->Append(packet, kScene, world.Get(), RendererInfo{.backend = API::VULKAN}, source, allocator);

    const auto created = ExtractCommands<CreateRenderEntity>(packet);
    ASSERT_EQ(created.size(), kSceneActorCount + 2u);

    std::set<uint32_t> uniqueIndices;
    uint32_t           maxIndex = 0u;
    for (const auto &cmd : created) {
        EXPECT_TRUE(uniqueIndices.insert(cmd.id.entity.index).second) << "Duplicate entity index " << cmd.id.entity.index;
        maxIndex = std::max(maxIndex, cmd.id.entity.index);
    }
    EXPECT_EQ(uniqueIndices.size(), kSceneActorCount + 2u);
    // Dense indices keep CpuSceneStore's entitySlots vector compact.
    EXPECT_EQ(maxIndex, kSceneActorCount + 1u);

    CpuSceneStore store;
    const auto    applied = store.Apply(packet, nullptr, true);
    EXPECT_TRUE(applied.Succeeded()) << (applied.error ? applied.error->message : "");
    EXPECT_TRUE(applied.skipped.empty());

    ASSERT_EQ(overlayA->assignedEntities.size(), 1u);
    ASSERT_EQ(overlayB->assignedEntities.size(), 1u);
    EXPECT_NE(overlayA->assignedEntities.front().entity.index, overlayB->assignedEntities.front().entity.index);

    overlays->Remove("test.phase4c.overlay.a");
    overlays->Remove("test.phase4c.overlay.b");
    overlays->OnRendererStopped();
}
