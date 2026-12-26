//
// Created on 2026/10/16.
//

#include "prepare/PreparedScene.h"
#include "resource/RenderResourceManager.h"

#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/resource/MeshBuilder.h>
#include <common/MockRenderBackend.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <thread>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {
    constexpr SceneId    a{0, 1}, b{1, 1};
    constexpr ViewportId output{0, 1};

    MeshGeometryData MakeBoxMesh(Vector3 minCorner, Vector3 maxCorner, bool withLod1 = false)
    {
        const std::array<Vector3, 8> positions = {
            Vector3{minCorner.x, minCorner.y, minCorner.z}, Vector3{maxCorner.x, minCorner.y, minCorner.z},
            Vector3{maxCorner.x, maxCorner.y, minCorner.z}, Vector3{minCorner.x, maxCorner.y, minCorner.z},
            Vector3{minCorner.x, minCorner.y, maxCorner.z}, Vector3{maxCorner.x, minCorner.y, maxCorner.z},
            Vector3{maxCorner.x, maxCorner.y, maxCorner.z}, Vector3{minCorner.x, maxCorner.y, maxCorner.z},
        };
        const std::array<uint32_t, 6> indices = {0u, 1u, 2u, 4u, 5u, 6u};
        MeshBuilder                   builder;
        builder.SetPositions(positions).SetIndices(std::span<const uint32_t>(indices)).AddSubMesh(0u, 6u);
        if (withLod1) {
            const std::array<uint32_t, 3> lod1Indices = {0u, 1u, 2u};
            builder.AddLod(lod1Indices, 0.1f);
        }
        auto built = builder.Build();
        EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
        return std::get<MeshGeometryData>(std::move(built));
    }

    ViewDesc View(SceneId scene = a, float x = 0)
    {
        ViewDesc view;
        view.scene            = scene;
        view.output           = output;
        view.view.v[12]       = -x;
        view.cameraPosition.x = x;
        return view;
    }

    class PreparedSceneTest : public testing::Test {
    protected:
        void SetUp() override
        {
            MockRenderBackendConfig cfg;
            cfg.autoCompleteUploads = true;
            backend                 = std::make_unique<MockRenderBackend>(cfg);
            host                    = RenderResourceHost::Create();
            auto created            = RenderResourceManager::Create(*backend);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RenderResourceManager>>(created));
            rrm = std::move(std::get<std::unique_ptr<RenderResourceManager>>(created));
            rrm->SetResourceHost(host);

            defaultMesh     = host->CreateMesh(MakeBoxMesh(Vector3{-0.1f, -0.1f, -0.1f}, Vector3{0.1f, 0.1f, 0.1f}, true), Uuid::CreateWithSeed(1), 1u);
            defaultMaterial = host->CreateMaterial(Uuid::CreateWithSeed(2), 1u);
            defaultInstance = defaultMaterial.GetDefaultInstance();
            ASSERT_TRUE(defaultMesh.IsValid());
            ASSERT_TRUE(defaultInstance.IsValid());
            FlushResources();

            Apply({CreateScene{a, {}}, CreateScene{b, {}}, CreateViewport{output, {}}, CreateView{{0, 1}, View()}, CreateView{{1, 1}, View(a, 4)},
                   CreateView{{2, 1}, View(b)}});
        }

        void TearDown() override
        {
            defaultInstance = RenderMaterialInstance{};
            defaultMaterial = RenderMaterial{};
            defaultMesh     = RenderMesh{};
            if (host) {
                host->Close();
            }
            if (rrm) {
                rrm->Shutdown(true);
                rrm.reset();
            }
            if (backend) {
                backend->ReclaimRetired();
                backend.reset();
            }
        }

        void FlushResources()
        {
            const auto ops = host->DrainPendingOps();
            if (!ops.empty()) {
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm->ApplyResourceOps(ops)));
            }
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm->BeginFrameBoundary()));
        }

        CreateRenderEntity Entity(RenderEntityRef id, float x = 0, float z = 0.5f, bool assignHandles = true) const
        {
            CreateRenderEntity cmd;
            cmd.id          = id;
            cmd.world.v[12] = x;
            cmd.world.v[14] = z;
            RenderMeshDesc desc;
            desc.mesh     = {{Uuid::CreateWithSeed(1), 1u, 1u}, 1u};
            desc.material = {{Uuid::CreateWithSeed(2), 1u, 1u}, 1u};
            if (assignHandles) {
                desc.meshHandle     = defaultMesh.GetHandle();
                desc.materialHandle = defaultInstance.GetHandle();
            }
            cmd.mesh = std::move(desc);
            return cmd;
        }

        void Apply(std::vector<RenderCommand> commands)
        {
            FramePacket packet;
            packet.sequence = ++sequence;
            packet.commands = std::move(commands);
            auto result     = store.Apply(packet);
            ASSERT_TRUE(result.Succeeded());
            for (auto &retired : result.retirements)
                ASSERT_TRUE(store.AcknowledgeRetirement(retired));
        }

        std::shared_ptr<const PreparedFrame> Run(uint32_t   workers        = 3,
                                                 size_t     chunk          = 2,
                                                 bool       serial         = false,
                                                 bool       shuffled       = false,
                                                 bool       geometry       = false,
                                                 bool       temporal       = false,
                                                 ViewportId temporalOutput = output)
        {
            auto frame = store.Freeze();
            EXPECT_TRUE(frame);
            const std::array outputs{output};
            const std::array temporalOutputs{temporalOutput};
            auto             built = BuildPreparedSceneProgram(*frame, chunk, {},
                                                               geometry ? std::span<const ViewportId>{outputs} : std::span<const ViewportId>{},
                                                               temporal ? std::span<const ViewportId>{temporalOutputs} : std::span<const ViewportId>{},
                                                               rrm.get());
            if (auto *error = std::get_if<RendererError>(&built)) {
                ADD_FAILURE() << error->message;
                return {};
            }
            auto program = std::move(std::get<PreparedSceneProgram>(built));
            EXPECT_EQ(program.work.systems.size(), frame->Scenes().size() * 2 + frame->Views().size() * 2);
            ScenePrepareInit info;
            info.workers          = workers;
            info.maxParallelNodes = serial ? 0 : 256;
            auto created          = ScenePrepareScheduler::Create(info);
            auto kernel           = std::move(program.work.kernel);
            if (shuffled) {
                kernel = [original = std::move(kernel)](const FrozenPrepareContext &context) {
                    if (context.Chunk()->index == 0)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    original(context);
                };
            }
            rrm->BeginPrepareReadScope();
            auto submitted =
                created.scheduler->Submit(*frame, program.work.systems, std::move(kernel), program.work.partitions, program.work.outputs);
            if (!submitted.Accepted()) {
                rrm->EndPrepareReadScope();
                ADD_FAILURE() << submitted.error->message;
                return {};
            }
            EXPECT_EQ(submitted.group->UsedSerialFallback(), serial);
            auto result = submitted.group->Wait();
            rrm->EndPrepareReadScope();
            if (!result.Succeeded()) {
                ADD_FAILURE() << result.error;
                for (const auto &node : result.nodes)
                    ADD_FAILURE() << node.diagnostic;
                return {};
            }
            if (shuffled && result.products) {
                auto products = std::make_shared<PrepareProducts>(*result.products);
                std::reverse(products->records.begin(), products->records.end());
                result.products = std::move(products);
            }
            auto collected = CollectPreparedScene(program, result);
            EXPECT_TRUE(std::holds_alternative<std::unique_ptr<PreparedFrame>>(collected));
            return std::holds_alternative<std::unique_ptr<PreparedFrame>>(collected)
                       ? std::shared_ptr<const PreparedFrame>(std::move(std::get<std::unique_ptr<PreparedFrame>>(collected)))
                       : nullptr;
        }

        uint64_t PreparedSequence(RenderEntityRef id)
        {
            const auto *scene = store.FindScene(id.scene);
            return scene->registry.Get<PreparedMesh>(scene->FindEntity(id.entity)->entity)->preparedSequence;
        }

        std::unique_ptr<MockRenderBackend>     backend;
        std::shared_ptr<RenderResourceHost>    host;
        std::unique_ptr<RenderResourceManager> rrm;
        RenderMesh                             defaultMesh;
        RenderMaterial                         defaultMaterial;
        RenderMaterialInstance                 defaultInstance;
        CpuSceneStore                          store;
        uint64_t                               sequence = 0;
    };
} // namespace

TEST_F(PreparedSceneTest, SceneGeometryAndLightsRemainUnculledOnlyWhenRequested)
{
    auto outside  = Entity({a, {0, 1}}, 20);
    outside.light = RenderLightDesc{{1, 0, 0}, 2, .25f};
    Apply({outside});
    const auto ordinary = Run();
    ASSERT_TRUE(ordinary);
    EXPECT_TRUE(ordinary->views.front().preparedDraws.empty());
    EXPECT_TRUE(ordinary->views.front().sceneGeometry.empty());
    const auto complete = Run(3, 2, false, false, true);
    ASSERT_TRUE(complete);
    const auto &first = complete->views.front();
    EXPECT_TRUE(first.preparedDraws.empty());
    EXPECT_TRUE(first.lights.empty());
    ASSERT_EQ(first.sceneGeometry.size(), 1u);
    EXPECT_EQ(first.sceneGeometry.front().lod, 0u);
    EXPECT_EQ(first.sceneGeometry.front().meshHandle, defaultMesh.GetHandle());
    EXPECT_EQ(first.sceneGeometry.front().materialHandle, defaultInstance.GetHandle());
    ASSERT_EQ(first.sceneLights.size(), 1u);
    EXPECT_EQ(first.sceneLights.front().position.x, 20.f);
}

TEST_F(PreparedSceneTest, SharedSceneTwoCamerasAndAnotherSceneAreIsolated)
{
    auto litA  = Entity({a, {0, 1}});
    litA.light = RenderLightDesc{{0.5f, 1, 0}, 3, 0.25f};
    auto litB  = Entity({b, {0, 1}});
    litB.light = litA.light;
    Apply({litA, Entity({a, {1, 1}}, 4), litB});
    auto frame = Run();
    ASSERT_TRUE(frame);
    ASSERT_EQ(frame->views.size(), 3u);
    for (const auto &view : frame->views)
        ASSERT_EQ(view.preparedDraws.size(), 1u);
    EXPECT_EQ(frame->views[0].preparedObjects[frame->views[0].preparedDraws[0].objectIndex].entity, (RenderEntityRef{a, {0, 1}}));
    EXPECT_EQ(frame->views[1].preparedObjects[frame->views[1].preparedDraws[0].objectIndex].entity, (RenderEntityRef{a, {1, 1}}));
    EXPECT_EQ(frame->views[2].preparedObjects[frame->views[2].preparedDraws[0].objectIndex].entity.scene, b);
    ASSERT_EQ(frame->views[0].lights.size(), 1u);
    EXPECT_FLOAT_EQ(frame->views[0].lights[0].position.z, 0.5f);
    EXPECT_TRUE(frame->views[1].lights.empty());
    EXPECT_EQ(frame->views[2].lights.size(), 1u);
    EXPECT_EQ(PreparedSequence({a, {0, 1}}), sequence);
}

TEST_F(PreparedSceneTest, ViewOnlyChangeReusesObjectsButSelectsLodAndTags)
{
    auto other            = Entity({a, {1, 1}});
    other.visibility.tags = 2;
    Apply({Entity({a, {0, 1}}), other});
    ASSERT_TRUE(Run());
    const auto prepared   = sequence;
    auto       view       = View();
    view.cameraPosition.z = 5;
    view.drawTags         = 2;
    Apply({UpdateView{{0, 1}, view, 1}});
    auto frame = Run();
    ASSERT_TRUE(frame);
    ASSERT_EQ(frame->views[0].preparedDraws.size(), 1u);
    EXPECT_EQ(frame->views[0].preparedDraws[0].entityIndex, 1u);
    EXPECT_EQ(frame->views[0].preparedDraws[0].lodIndex, 1u);
    EXPECT_EQ(PreparedSequence({a, {0, 1}}), prepared);
    EXPECT_EQ(frame->views[0].sceneRevision, prepared);
}

TEST_F(PreparedSceneTest, ShadowCastersSurviveCameraCullingAndKeepOwnedFlags)
{
    auto hidden                 = Entity({a, {0, 1}}, 4);
    hidden.mesh->castShadow     = true;
    hidden.mesh->receiveShadow  = true;
    hidden.mesh->subMesh        = 3;
    auto visible                = Entity({a, {1, 1}});
    visible.mesh->castShadow    = true;
    visible.mesh->receiveShadow = false;
    auto masked                 = hidden;
    masked.id                   = {a, {2, 1}};
    masked.visibility.mask      = 0;
    Apply({hidden, visible, masked});
    const auto serial   = Run(1, 1, true);
    const auto parallel = Run(3, 2, false, true);
    ASSERT_TRUE(serial && parallel);
    const auto &view = parallel->views[0];
    ASSERT_EQ(view.preparedDraws.size(), 1u);
    EXPECT_EQ(view.preparedDraws[0].drawFlags & PREPARED_DRAW_RECEIVE_SHADOW, 0u);
    ASSERT_EQ(view.preparedShadowCasters.size(), 2u);
    ASSERT_EQ(serial->views[0].preparedShadowCasters.size(), view.preparedShadowCasters.size());
    for (size_t i = 0; i < view.preparedShadowCasters.size(); ++i) {
        EXPECT_EQ(view.preparedShadowCasters[i].entityIndex, serial->views[0].preparedShadowCasters[i].entityIndex);
        EXPECT_EQ(view.preparedShadowCasters[i].entityGeneration, serial->views[0].preparedShadowCasters[i].entityGeneration);
    }
    const auto caster = std::find_if(view.preparedShadowCasters.begin(), view.preparedShadowCasters.end(),
                                     [](const PreparedDrawItem &draw) { return draw.entityIndex == 0u; });
    ASSERT_NE(caster, view.preparedShadowCasters.end());
    EXPECT_EQ(caster->subMeshIndex, 3u);
    EXPECT_NE(caster->drawFlags & PREPARED_DRAW_RECEIVE_SHADOW, 0u);
    EXPECT_FLOAT_EQ(view.preparedObjects[caster->objectIndex].world.v[12], 4.f);
    EXPECT_EQ(caster->mesh, defaultMesh.GetHandle());
}

TEST_F(PreparedSceneTest, SerialParallelAndShuffledChunksHaveIdenticalStablePackets)
{
    std::vector<RenderCommand> commands;
    for (uint32_t i = 0; i != 61; ++i) {
        auto cmd            = Entity({a, {60 - i, 1}}, i % 2 ? 4.0f : 0.0f);
        cmd.visibility.tags = 1 + i % 3;
        if (i % 3 == 0)
            cmd.light = RenderLightDesc{{.25f, .5f, 1}, float(i + 1), .5f};
        commands.emplace_back(std::move(cmd));
    }
    Apply(std::move(commands));
    const auto serial   = Run(1, 7, true);
    const auto parallel = Run(4, 5, false, true);
    ASSERT_TRUE(serial && parallel);
    for (size_t v = 0; v != serial->views.size(); ++v) {
        const auto &expected = serial->views[v].preparedDraws, &actual = parallel->views[v].preparedDraws;
        ASSERT_EQ(actual.size(), expected.size());
        for (size_t i = 0; i != expected.size(); ++i) {
            EXPECT_EQ(actual[i].entityIndex, expected[i].entityIndex);
            EXPECT_EQ(actual[i].entityGeneration, expected[i].entityGeneration);
            EXPECT_EQ(actual[i].mesh, expected[i].mesh);
            EXPECT_EQ(actual[i].material, expected[i].material);
            EXPECT_EQ(actual[i].lodIndex, expected[i].lodIndex);
            EXPECT_EQ(actual[i].drawFlags, expected[i].drawFlags);
            const auto &expObj = serial->views[v].preparedObjects[expected[i].objectIndex];
            const auto &actObj = parallel->views[v].preparedObjects[actual[i].objectIndex];
            for (size_t j = 0; j != 16; ++j)
                EXPECT_NEAR(actObj.world.v[j], expObj.world.v[j], 1e-5f);
            EXPECT_NEAR(actObj.worldBounds->min.x, expObj.worldBounds->min.x, 1e-5f);
        }
        const auto &expectedLights = serial->views[v].lights, &actualLights = parallel->views[v].lights;
        ASSERT_EQ(actualLights.size(), expectedLights.size());
        for (size_t i = 0; i != expectedLights.size(); ++i) {
            EXPECT_EQ(actualLights[i].entity, expectedLights[i].entity);
            EXPECT_NEAR(actualLights[i].position.x, expectedLights[i].position.x, 1e-5f);
            EXPECT_NEAR(actualLights[i].position.z, expectedLights[i].position.z, 1e-5f);
            EXPECT_FLOAT_EQ(actualLights[i].light.color.y, expectedLights[i].light.color.y);
            EXPECT_FLOAT_EQ(actualLights[i].light.intensity, expectedLights[i].light.intensity);
            EXPECT_FLOAT_EQ(actualLights[i].light.range, expectedLights[i].light.range);
        }
    }
}

TEST_F(PreparedSceneTest, HotReloadBoundsVersionChangeInvalidatesBoundsWithoutEntityUpdate)
{
    Apply({Entity({a, {0, 1}})});
    auto old = Run();
    ASSERT_TRUE(old);
    ASSERT_EQ(old->views[0].preparedDraws.size(), 1u);
    const auto lastPrepared = sequence;

    // Defer upload completion so revision 2 stays staged while Frame N keeps revision 1 bounds.
    backend->SetAutoCompleteUploads(false);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        host->HotReloadMesh(defaultMesh, MakeBoxMesh(Vector3{3.9f, -0.1f, -0.1f}, Vector3{4.1f, 0.1f, 0.1f}), 2u)));
    FlushResources();

    auto duringReload = Run();
    ASSERT_TRUE(duringReload);
    ASSERT_EQ(duringReload->views[0].preparedDraws.size(), 1u);
    EXPECT_TRUE(duringReload->views[1].preparedDraws.empty());

    // Complete staged upload -> boundsVersion bumps -> PreparedMesh refreshes without entity commands.
    backend->CompleteAll();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rrm->BeginFrameBoundary()));
    Apply({});
    auto latest = Run();
    ASSERT_TRUE(latest);
    EXPECT_TRUE(latest->views[0].preparedDraws.empty());
    ASSERT_EQ(latest->views[1].preparedDraws.size(), 1u);
    EXPECT_EQ(latest->views[1].preparedDraws[0].lodIndex, 0u);
    EXPECT_GT(PreparedSequence({a, {0, 1}}), lastPrepared);
    EXPECT_NEAR(old->views[0].preparedObjects[old->views[0].preparedDraws[0].objectIndex].worldBounds->min.x, -0.1f, 1e-5f);
    EXPECT_NEAR(latest->views[1].preparedObjects[latest->views[1].preparedDraws[0].objectIndex].worldBounds->min.x, 3.9f, 1e-5f);
}

TEST_F(PreparedSceneTest, DeletionAndGenerationReplacementDoNotReuseOldBindings)
{
    Apply({Entity({a, {0, 1}})});
    auto old = Run();
    ASSERT_TRUE(old);
    Apply({DestroyRenderEntity{{a, {0, 1}}}});
    Apply({Entity({a, {0, 2}}, 0.f, 0.5f, false)});
    auto empty = Run();
    ASSERT_TRUE(empty);
    EXPECT_TRUE(empty->views[0].preparedDraws.empty());

    RenderMeshDesc boundDesc;
    boundDesc.meshHandle     = defaultMesh.GetHandle();
    boundDesc.materialHandle = defaultInstance.GetHandle();
    Apply({SetRenderMesh{{a, {0, 2}}, boundDesc, 1}});
    auto latest = Run();
    ASSERT_TRUE(latest);
    ASSERT_EQ(latest->views[0].preparedDraws.size(), 1u);
    EXPECT_EQ(latest->views[0].preparedDraws[0].entityGeneration, 2u);
    EXPECT_EQ(old->views[0].preparedDraws[0].entityGeneration, 1u);
}

TEST_F(PreparedSceneTest, MissingResourcesSkipDrawButStillPrepareLight)
{
    auto cmd  = Entity({a, {0, 1}}, 0.f, 0.5f, false);
    cmd.light = RenderLightDesc{{1, 1, 1}, 1, 1};
    Apply({cmd});
    auto frame = Run();
    ASSERT_TRUE(frame);
    EXPECT_TRUE(frame->views[0].preparedDraws.empty());
    EXPECT_EQ(frame->views[0].lights.size(), 1u);

    // Assigning only meshHandle without materialHandle must still skip draw.
    RenderMeshDesc meshOnly;
    meshOnly.meshHandle = defaultMesh.GetHandle();
    Apply({SetRenderMesh{{a, {0, 1}}, meshOnly, 1}});
    frame = Run();
    ASSERT_TRUE(frame);
    EXPECT_TRUE(frame->views[0].preparedDraws.empty());
}

TEST_F(PreparedSceneTest, SixClipPlanesRejectOutsideAndKeepTouchingBounds)
{
    std::vector<RenderCommand> commands;
    const Vector3 positions[] = {{-2, 0, .5f}, {2, 0, .5f}, {0, -2, .5f}, {0, 2, .5f}, {0, 0, -1}, {0, 0, 2}, {1.1f, 0, .5f}, {0, 0, .5f}};
    for (uint32_t i = 0; i != std::size(positions); ++i) {
        auto cmd        = Entity({a, {i, 1}}, positions[i].x, positions[i].z);
        cmd.world.v[13] = positions[i].y;
        commands.emplace_back(std::move(cmd));
    }
    Apply(std::move(commands));
    auto frame = Run();
    ASSERT_TRUE(frame);
    ASSERT_EQ(frame->views[0].preparedDraws.size(), 2u);
    EXPECT_EQ(frame->views[0].preparedDraws[0].entityIndex, 6u);
    EXPECT_EQ(frame->views[0].preparedDraws[1].entityIndex, 7u);
    auto reversed             = View();
    reversed.projection.v[10] = -1;
    reversed.projection.v[14] = 1;
    Apply({UpdateView{{0, 1}, reversed, 1}});
    frame = Run();
    ASSERT_TRUE(frame);
    ASSERT_EQ(frame->views[0].preparedDraws.size(), 2u);
    EXPECT_EQ(frame->views[0].preparedDraws[0].entityIndex, 6u);
    EXPECT_EQ(frame->views[0].preparedDraws[1].entityIndex, 7u);
}

TEST_F(PreparedSceneTest, InvalidChunkSizeMetadataAndFailedCollectFailExplicitly)
{
    Apply({Entity({a, {0, 1}})});
    auto frame = store.Freeze();
    ASSERT_TRUE(frame);
    EXPECT_TRUE(std::holds_alternative<RendererError>(BuildPreparedSceneProgram(*frame, 0, {}, {}, {}, rrm.get())));
    EXPECT_TRUE(std::holds_alternative<RendererError>(BuildPreparedSceneProgram(*frame, 65537, {}, {}, {}, rrm.get())));
    EXPECT_FALSE(IsValidRenderResourceMetadata({{}, {4.f, 2.f}}));

    auto program = std::get<PreparedSceneProgram>(BuildPreparedSceneProgram(*frame, 1, {}, {}, {}, rrm.get()));
    PrepareResult failedResult;
    failedResult.error = "Simulated prepare failure";
    EXPECT_TRUE(std::holds_alternative<RendererError>(CollectPreparedScene(program, failedResult)));
}

TEST_F(PreparedSceneTest, TwoSceneProducersActuallyOverlapBeforeViewsReadTheirResults)
{
    Apply({Entity({a, {0, 1}}), Entity({b, {0, 1}})});
    auto                    frame     = store.Freeze();
    auto                    program   = std::get<PreparedSceneProgram>(BuildPreparedSceneProgram(*frame, 1, {}, {}, {}, rrm.get()));
    auto                    scheduler = ScenePrepareScheduler::Create({2});
    std::mutex              mutex;
    std::condition_variable gate;
    uint32_t                entered    = 0;
    std::atomic_bool        overlapped = true;
    auto kernel = [original = std::move(program.work.kernel), &mutex, &gate, &entered, &overlapped](const FrozenPrepareContext &context) {
        if (context.Id() == 1 || context.Id() == 3) {
            std::unique_lock lock(mutex);
            ++entered;
            gate.notify_all();
            if (!gate.wait_for(lock, std::chrono::seconds(2), [&] { return entered == 2; }))
                overlapped = false;
        }
        original(context);
    };
    rrm->BeginPrepareReadScope();
    auto submitted = scheduler.scheduler->Submit(*frame, program.work.systems, std::move(kernel), program.work.partitions, program.work.outputs);
    ASSERT_TRUE(submitted.Accepted());
    const auto &result = submitted.group->Wait();
    rrm->EndPrepareReadScope();
    ASSERT_TRUE(result.Succeeded());
    EXPECT_TRUE(overlapped);
    EXPECT_EQ(entered, 2u);
    auto collected = CollectPreparedScene(program, result);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<PreparedFrame>>(collected));
    auto prepared = std::move(std::get<std::unique_ptr<PreparedFrame>>(collected));
    frame.reset();
    ASSERT_FALSE(store.IsFrozen());
    Apply({DestroyScene{a}, DestroyScene{b}});
    ASSERT_EQ(prepared->views[0].preparedDraws.size(), 1u);
    ASSERT_EQ(prepared->views[2].preparedDraws.size(), 1u);
}

TEST_F(PreparedSceneTest, AffineScaleAndShearUseConservativeWorldBounds)
{
    auto cmd       = Entity({a, {0, 1}});
    cmd.world.v[0] = -2;
    cmd.world.v[4] = .5f;
    cmd.world.v[5] = 3;
    Apply({cmd});
    auto prepared = Run();
    ASSERT_TRUE(prepared);
    ASSERT_EQ(prepared->views[0].preparedDraws.size(), 1u);
    const auto &bounds = *prepared->views[0].preparedObjects[prepared->views[0].preparedDraws[0].objectIndex].worldBounds;
    EXPECT_NEAR(bounds.min.x, -.25f, 1e-5f);
    EXPECT_NEAR(bounds.max.x, .25f, 1e-5f);
    EXPECT_NEAR(bounds.min.y, -.3f, 1e-5f);
    EXPECT_NEAR(bounds.max.y, .3f, 1e-5f);
    EXPECT_NEAR(bounds.min.z, .4f, 1e-5f);
    EXPECT_NEAR(bounds.max.z, .6f, 1e-5f);
}

TEST_F(PreparedSceneTest, VisibilityMasksFilterLightsAndDraws)
{
    auto cmd            = Entity({a, {0, 1}}, 0.f, 0.5f);
    cmd.light           = RenderLightDesc{{1, 1, 1}, 1, 100};
    cmd.visibility.mask = 2;
    Apply({cmd});
    auto prepared = Run();
    ASSERT_TRUE(prepared);
    ASSERT_EQ(prepared->views[0].preparedDraws.size(), 1u);
    ASSERT_EQ(prepared->views[0].lights.size(), 1u);

    auto view           = View();
    view.visibilityMask = 1;
    Apply({UpdateView{{0, 1}, view, 1}});
    prepared = Run();
    ASSERT_TRUE(prepared);
    EXPECT_TRUE(prepared->views[0].preparedDraws.empty());
    EXPECT_TRUE(prepared->views[0].lights.empty());
}

TEST_F(PreparedSceneTest, InvalidLightAndProjectiveWorldAreRejectedBeforeMutation)
{
    for (uint32_t fault = 0; fault != 2; ++fault) {
        auto cmd = Entity({a, {0, 1}});
        if (fault)
            cmd.world.v[15] = 2;
        else {
            RenderLightDesc bad;
            bad.intensity = std::numeric_limits<float>::quiet_NaN();
            cmd.light     = bad;
        }
        FramePacket packet;
        packet.sequence = ++sequence;
        packet.commands = {cmd};
        EXPECT_FALSE(store.Apply(packet).Succeeded());
        EXPECT_EQ(store.FindScene(a)->liveEntityCount, 0u);
    }
}

TEST_F(PreparedSceneTest, BoundsOverflowFailsWithoutPublishingPartialSceneOrProducts)
{
    auto cmd       = Entity({a, {0, 1}});
    cmd.world.v[0]  = std::numeric_limits<float>::max();
    cmd.world.v[12] = std::numeric_limits<float>::max() * 0.95f;
    Apply({cmd});
    auto frame     = store.Freeze();
    auto program   = std::get<PreparedSceneProgram>(BuildPreparedSceneProgram(*frame, 1, {}, {}, {}, rrm.get()));
    auto scheduler = ScenePrepareScheduler::Create({2});
    rrm->BeginPrepareReadScope();
    auto submitted =
        scheduler.scheduler->Submit(*frame, program.work.systems, std::move(program.work.kernel), program.work.partitions, program.work.outputs);
    ASSERT_TRUE(submitted.Accepted());
    const auto &result = submitted.group->Wait();
    rrm->EndPrepareReadScope();
    EXPECT_FALSE(result.Succeeded());
    EXPECT_FALSE(result.products);
    EXPECT_TRUE(std::holds_alternative<RendererError>(CollectPreparedScene(program, result)));
    frame.reset();
    EXPECT_FALSE(store.IsFrozen());
    EXPECT_EQ(PreparedSequence({a, {0, 1}}), 0u);
}

TEST_F(PreparedSceneTest, RepresentativeWorkloadReportsBuildDispatchWaitAndMergeCosts)
{
    constexpr uint32_t count = 8192;
    Apply({DestroyView{{2, 1}}, UpdateView{{1, 1}, View(), 1}});
    std::vector<RenderCommand> commands;
    for (uint32_t i = 0; i != count; ++i)
        commands.emplace_back(Entity({a, {i, 1}}));
    Apply(std::move(commands));
    for (auto workers : {1u, 4u}) {
        auto scheduler = ScenePrepareScheduler::Create({workers});
        for (size_t chunk : {256u, 1024u}) {
            for (bool dirty : {true, false}) {
                if (dirty) {
                    std::vector<RenderCommand> updates;
                    Matrix4                    moved = RenderIdentityMatrix();
                    moved.v[14]                      = 0.5f;
                    for (uint32_t i = 0; i != count; ++i)
                        updates.emplace_back(SetRenderTransform{{a, {i, 1}}, moved, sequence + 1});
                    Apply(std::move(updates));
                }
                auto       frame   = store.Freeze();
                const auto begin   = std::chrono::steady_clock::now();
                auto       program = std::get<PreparedSceneProgram>(BuildPreparedSceneProgram(*frame, chunk, {}, {}, {}, rrm.get()));
                const auto built   = std::chrono::steady_clock::now();
                rrm->BeginPrepareReadScope();
                auto submitted =
                    scheduler.scheduler->Submit(*frame, program.work.systems, program.work.kernel, program.work.partitions, program.work.outputs);
                ASSERT_TRUE(submitted.Accepted());
                const auto  dispatched = std::chrono::steady_clock::now();
                const auto &result     = submitted.group->Wait();
                rrm->EndPrepareReadScope();
                ASSERT_TRUE(result.Succeeded());
                const auto waited    = std::chrono::steady_clock::now();
                auto       collected = CollectPreparedScene(program, result);
                const auto merged    = std::chrono::steady_clock::now();
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<PreparedFrame>>(collected));
                EXPECT_EQ(std::get<std::unique_ptr<PreparedFrame>>(collected)->views[0].preparedDraws.size(), count);
                const auto ms = [](auto s, auto e) { return std::chrono::duration<double, std::milli>(e - s).count(); };
                std::printf("B08 rows=%u views=2 workers=%u chunk=%zu dirty=%d build=%.3f submit=%.3f wait=%.3f merge=%.3f ms serial=%d\n", count,
                            workers, chunk, dirty, ms(begin, built), ms(built, dispatched), ms(dispatched, waited), ms(waited, merged),
                            submitted.group->UsedSerialFallback());
            }
        }
    }
}

TEST_F(PreparedSceneTest, SkinningSnapshotsDriveBoundsAndOutliveSceneMutation)
{
    auto cmd                 = Entity({a, {0, 1}}, 5.f);
    auto skin                = std::make_shared<RenderSkinningData>();
    skin->binding            = {cmd.mesh->mesh.resource.product, Uuid::Create(), Uuid::Create(), 1, 1, 1, 123, Uuid::Create(), Uuid::Create(), Uuid::Create()};
    skin->worldEpoch         = Uuid::Create();
    skin->instanceGeneration = Uuid::Create();
    skin->poseRevision       = 1;
    skin->matrices           = {Matrix4::Identity(), Matrix4::Identity()};
    skin->matrices[0][3].x   = -5.f;
    skin->bounds             = {{-5.1f, -.1f, -.1f}, {-4.9f, .1f, .1f}};
    cmd.skinning             = skin;
    cmd.mesh->castShadow     = true;
    Apply({cmd});
    const auto first = Run();
    ASSERT_NE(first, nullptr);
    ASSERT_EQ(first->views[0].preparedDraws.size(), 1u);
    const auto &draw = first->views[0].preparedDraws[0];
    EXPECT_NE(draw.drawFlags & PREPARED_DRAW_SKINNED, 0u);
    ASSERT_NE(draw.auxIndex, UINT32_MAX);
    ASSERT_NE(first->views[0].skinning, nullptr);
    EXPECT_EQ((*first->views[0].skinning)[draw.auxIndex], skin);
    EXPECT_NEAR(first->views[0].preparedObjects[draw.objectIndex].worldBounds->min.x, -.1f, 1e-5f);
    EXPECT_EQ(first->views[0].preparedShadowCasters[0].auxIndex, draw.auxIndex);

    auto next              = std::make_shared<RenderSkinningData>(*skin);
    next->poseRevision     = 2;
    next->bounds           = {{-.1f, -.1f, -.1f}, {.1f, .1f, .1f}};
    next->matrices[0][3].x = 0.f;
    Apply({SetRenderSkinning{{a, {0, 1}}, next, 1}});
    const auto second = Run();
    ASSERT_NE(second, nullptr);
    EXPECT_TRUE(second->views[0].preparedDraws.empty());
    Apply({DestroyRenderEntity{{a, {0, 1}}}});
    EXPECT_FLOAT_EQ((*first->views[0].skinning)[draw.auxIndex]->matrices[0][3].x, -5.f);
}

TEST_F(PreparedSceneTest, TemporalCullingRetainsEdgeGuardWithoutDrawingDistantOrBehindObjects)
{
    Apply({ResizeViewport{output, {100, 50}, 1}, Entity({a, {0, 1}}, 1.12f), Entity({a, {1, 1}}, 20), Entity({a, {2, 1}}, 0, -1)});
    const auto ordinary = Run();
    ASSERT_TRUE(ordinary);
    EXPECT_TRUE(ordinary->views.front().preparedDraws.empty());
    const auto temporal = Run(3, 2, false, false, false, true);
    ASSERT_TRUE(temporal);
    ASSERT_EQ(temporal->views.front().preparedDraws.size(), 1u);
    EXPECT_EQ(temporal->views.front().preparedDraws.front().entityIndex, 0u);
    EXPECT_EQ(temporal->views.front().view.projection.v[0], 1.f);
    EXPECT_EQ(temporal->views.front().view.projection.v[5], 1.f);
}

TEST_F(PreparedSceneTest, InvalidDepthModeDoesNotReplaceAcceptedView)
{
    auto camera      = View();
    camera.depthMode = RenderDepthMode::REVERSE;
    Apply({UpdateView{{0, 1}, camera, 1}});
    for (auto invalid : {RenderDepthMode::END, static_cast<RenderDepthMode>(UINT32_MAX)}) {
        auto bad      = camera;
        bad.depthMode = invalid;
        FramePacket packet;
        packet.sequence = ++sequence;
        packet.commands.emplace_back(UpdateView{{0, 1}, bad, sequence});
        EXPECT_FALSE(store.Apply(packet).Succeeded());
        const auto frame = store.Freeze();
        ASSERT_TRUE(frame);
        EXPECT_EQ(frame->Views().front().view.desc.depthMode, RenderDepthMode::REVERSE);
    }
}

TEST_F(PreparedSceneTest, TemporalNativeOutputKeepsScreenCoverageUntilAcquire)
{
    const ViewportId native{1, 1};
    auto             camera = View();
    camera.output           = native;
    Apply({CreateViewport{native, {ViewportKind::NATIVE_WINDOW, {100, 50}, PixelFormat::RGBA8_UNORM, 1}}, CreateView{{3, 1}, camera},
           Entity({a, {0, 1}}, 20), Entity({a, {1, 1}}, 20, -1)});
    const auto ordinary = Run();
    ASSERT_TRUE(ordinary);
    EXPECT_TRUE(ordinary->views.back().preparedDraws.empty());
    const auto temporal = Run(3, 2, false, false, false, true, native);
    ASSERT_TRUE(temporal);
    ASSERT_EQ(temporal->views.back().preparedDraws.size(), 1u);
    EXPECT_EQ(temporal->views.back().preparedDraws.front().entityIndex, 0u);
    EXPECT_TRUE(temporal->views.front().preparedDraws.empty());
}

TEST_F(PreparedSceneTest, VisibilityDistanceBandsSelectActiveLodEntityPerView)
{
    auto lod0                       = Entity({a, {0, 1}}, 0.f, 0.5f);
    lod0.visibility.minDrawDistance = 0.f;
    lod0.visibility.maxDrawDistance = 2.f;

    auto lod1                       = Entity({a, {1, 1}}, 0.f, 0.5f);
    lod1.visibility.minDrawDistance = 2.f;
    lod1.visibility.maxDrawDistance = 0.f;

    Apply({lod0, lod1});

    auto frame = Run();
    ASSERT_TRUE(frame);
    ASSERT_EQ(frame->views[0].preparedDraws.size(), 1u);
    EXPECT_EQ(frame->views[0].preparedDraws[0].entityIndex, 0u);

    Matrix4 shifted = RenderIdentityMatrix();
    shifted.v[12]   = 4.f;
    shifted.v[14]   = 0.5f;
    Apply({SetRenderTransform{{a, {0, 1}}, shifted, 1}, SetRenderTransform{{a, {1, 1}}, shifted, 1}});
    frame = Run();
    ASSERT_TRUE(frame);
    ASSERT_EQ(frame->views[1].preparedDraws.size(), 1u);
    EXPECT_EQ(frame->views[1].preparedDraws[0].entityIndex, 0u);

    Matrix4 atOrigin = RenderIdentityMatrix();
    atOrigin.v[14]   = 0.5f;
    RenderVisibilityDesc v0{};
    v0.minDrawDistance = 0.f;
    v0.maxDrawDistance = 0.25f;
    RenderVisibilityDesc v1{};
    v1.minDrawDistance = 0.25f;
    v1.maxDrawDistance = 0.f;
    Apply({SetRenderTransform{{a, {0, 1}}, atOrigin, 2}, SetRenderTransform{{a, {1, 1}}, atOrigin, 2},
           SetRenderVisibility{{a, {0, 1}}, v0, 3}, SetRenderVisibility{{a, {1, 1}}, v1, 3}});
    frame = Run();
    ASSERT_TRUE(frame);
    ASSERT_EQ(frame->views[0].preparedDraws.size(), 1u);
    EXPECT_EQ(frame->views[0].preparedDraws[0].entityIndex, 1u);

    auto bad                       = Entity({a, {2, 1}});
    bad.visibility.minDrawDistance = 10.f;
    bad.visibility.maxDrawDistance = 5.f;
    FramePacket packet;
    packet.sequence = ++sequence;
    packet.commands.emplace_back(bad);
    EXPECT_FALSE(store.Apply(packet).Succeeded());
}

TEST_F(PreparedSceneTest, InstancedEntityComputesUnionBoundsAndUpdatesIncrementally)
{
    auto batch      = std::make_shared<RenderInstanceData>();
    batch->revision = 1;
    Matrix4 m0      = RenderIdentityMatrix();
    m0.v[12]        = -0.25f;
    m0.v[14]        = 0.5f;
    Matrix4 m1      = RenderIdentityMatrix();
    m1.v[12]        = 0.25f;
    m1.v[14]        = 0.5f;
    batch->transforms = {m0, m1};

    auto ent      = Entity({a, {0, 1}}, 0.f, 0.f);
    ent.instances = batch;
    Apply({ent});

    auto frame = Run();
    ASSERT_TRUE(frame);
    ASSERT_EQ(frame->views[0].preparedDraws.size(), 1u);
    const auto &draw = frame->views[0].preparedDraws[0];
    EXPECT_NE(draw.drawFlags & PREPARED_DRAW_INSTANCED, 0u);
    ASSERT_NE(draw.auxIndex, UINT32_MAX);
    ASSERT_TRUE(frame->views[0].instances);
    ASSERT_LT(draw.auxIndex, frame->views[0].instances->size());
    EXPECT_EQ(frame->views[0].instances->at(draw.auxIndex)->transforms.size(), 2u);
    const auto &obj0 = frame->views[0].preparedObjects[draw.objectIndex];
    ASSERT_TRUE(obj0.worldBounds.has_value());
    EXPECT_LT(obj0.worldBounds->min.x, -0.2f);
    EXPECT_GT(obj0.worldBounds->max.x, 0.2f);

    auto nextBatch        = std::make_shared<RenderInstanceData>(*batch);
    nextBatch->revision   = 2;
    Matrix4 m2            = RenderIdentityMatrix();
    m2.v[12]              = 0.5f;
    m2.v[14]              = 0.5f;
    nextBatch->transforms.push_back(m2);
    Apply({SetRenderInstances{{a, {0, 1}}, nextBatch, 1}});
    frame = Run();
    ASSERT_TRUE(frame);
    ASSERT_EQ(frame->views[0].preparedDraws.size(), 1u);
    const auto &updated = frame->views[0].preparedDraws[0];
    ASSERT_NE(updated.auxIndex, UINT32_MAX);
    EXPECT_EQ(frame->views[0].instances->at(updated.auxIndex)->transforms.size(), 3u);
    EXPECT_GT(frame->views[0].preparedObjects[updated.objectIndex].worldBounds->max.x, 0.45f);

    auto emptyBatch = std::make_shared<RenderInstanceData>();
    FramePacket badPacket;
    badPacket.sequence = ++sequence;
    badPacket.commands.emplace_back(SetRenderInstances{{a, {0, 1}}, emptyBatch, 2});
    EXPECT_FALSE(store.Apply(badPacket).Succeeded());
}

TEST_F(PreparedSceneTest, FreezeDeduplicatesManyInstancedEntitiesInOrderAndZeroCopyChunksMatchSerial)
{
    constexpr uint32_t kBatchCount  = 128;
    constexpr uint32_t kEntityCount = 512;
    std::vector<std::shared_ptr<const RenderInstanceData>> batches;
    batches.reserve(kBatchCount);
    for (uint32_t i = 0; i < kBatchCount; ++i) {
        auto batch        = std::make_shared<RenderInstanceData>();
        batch->revision   = i + 1;
        Matrix4 m         = RenderIdentityMatrix();
        m.v[14]           = 0.5f;
        batch->transforms = {m};
        batches.push_back(std::move(batch));
    }

    std::vector<RenderCommand> cmds;
    cmds.reserve(kEntityCount);
    for (uint32_t i = 0; i < kEntityCount; ++i) {
        auto cmd      = Entity({a, {i, 1}}, 0.f, 0.f);
        cmd.instances = batches[i % kBatchCount];
        cmds.emplace_back(std::move(cmd));
    }
    Apply(std::move(cmds));

    const auto serial   = Run(1, 32, true, false);
    const auto parallel = Run(4, 32, false, true);
    ASSERT_TRUE(serial);
    ASSERT_TRUE(parallel);
    ASSERT_EQ(serial->views[0].instances->size(), kBatchCount);
    for (uint32_t i = 0; i < kBatchCount; ++i) {
        EXPECT_EQ((*serial->views[0].instances)[i], batches[i]);
    }
    ASSERT_EQ(serial->views[0].preparedDraws.size(), kEntityCount);
    ASSERT_EQ(parallel->views[0].preparedDraws.size(), kEntityCount);
    for (uint32_t i = 0; i < kEntityCount; ++i) {
        EXPECT_EQ(parallel->views[0].preparedDraws[i].entityIndex, serial->views[0].preparedDraws[i].entityIndex);
        EXPECT_EQ(parallel->views[0].preparedDraws[i].auxIndex, serial->views[0].preparedDraws[i].auxIndex);
    }
}
