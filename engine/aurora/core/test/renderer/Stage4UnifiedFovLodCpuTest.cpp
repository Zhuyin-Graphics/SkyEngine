// Stage 4 blind CPU tests for unified FOV-aware LOD selection (lodChain + single-mesh multi-LOD + draw distance culling).

#include "RenderThreadSystem.h"
#include "prepare/PreparedScene.h"
#include "prepare/ScenePrepareScheduler.h"
#include "resource/RenderResourceManager.h"
#include "scene/CpuSceneStore.h"

#include <aurora/renderer/PreparedFrameTypes.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/resource/LodGroup.h>
#include <aurora/resource/MeshBuilder.h>
#include <common/MockRenderBackend.h>
#include <common/SerialRetirementQueue.h>
#include <core/math/Vector3.h>
#include <core/shapes/Bounds.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    constexpr float kPi = 3.14159265358979323846f;

    Matrix4 MakePerspectiveProj(float fovYDeg, float aspect, float nearZ, float farZ)
    {
        const float f   = 1.f / std::tan(fovYDeg * 0.5f * kPi / 180.f);
        Matrix4     out = {};
        out.m[0][0]     = f / aspect;
        out.m[1][1]     = f;
        out.m[2][2]     = farZ / (nearZ - farZ);
        out.m[2][3]     = -1.f;
        out.m[3][2]     = (nearZ * farZ) / (nearZ - farZ);
        return out;
    }

    template <class Pred>
    bool PumpUntil(RenderResourceManager &mgr,
                   MockRenderBackend     &backend,
                   RenderThreadSystem    &threads,
                   uint64_t              &submitSerial,
                   Pred                 &&pred,
                   std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!pred()) {
            threads.BackgroundPool().WaitIdle();
            threads.AsyncCompletions().Drain();
            ++submitSerial;
            (void)mgr.BeginFrameBoundary(submitSerial, backend.PollCompletedSerial());
            const uint64_t last = backend.GetLastSubmittedSerial();
            if (last > backend.PollCompletedSerial()) {
                backend.CompleteUpTo(last);
            }
            (void)mgr.BeginFrameBoundary(submitSerial, backend.PollCompletedSerial());
            if (pred()) {
                return true;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    // Unit cube [-1, 1]^3 with configurable submesh count (1..3) so subMeshIndex 0/1/2 are valid.
    MeshGeometryData BuildUnitCubeMesh(uint32_t subMeshCount = 1u)
    {
        const std::array<Vector3, 8> positions = {
            Vector3{-1.f, -1.f, -1.f}, Vector3{1.f, -1.f, -1.f}, Vector3{1.f, 1.f, -1.f}, Vector3{-1.f, 1.f, -1.f},
            Vector3{-1.f, -1.f, 1.f},  Vector3{1.f, -1.f, 1.f},  Vector3{1.f, 1.f, 1.f},  Vector3{-1.f, 1.f, 1.f},
        };
        const std::array<uint32_t, 9> indices = {0u, 1u, 2u, 0u, 2u, 3u, 4u, 5u, 6u};
        MeshBuilder                   builder;
        builder.SetPositions(positions).SetIndices(indices);
        const uint32_t clamped = std::max(1u, std::min(3u, subMeshCount));
        for (uint32_t s = 0u; s < clamped; ++s) {
            builder.AddSubMesh(s * 3u, 3u, 0u, s);
        }
        auto built = builder.Build();
        EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
        return std::get<MeshGeometryData>(std::move(built));
    }

    // Single mesh [-1, 1]^3 with 3 descending screenSizeThreshold LODs: 1.0 (LOD0), 0.4 (LOD1), 0.15 (LOD2).
    MeshGeometryData BuildMultiLodUnitCubeMesh()
    {
        const std::array<Vector3, 8> positions = {
            Vector3{-1.f, -1.f, -1.f}, Vector3{1.f, -1.f, -1.f}, Vector3{1.f, 1.f, -1.f}, Vector3{-1.f, 1.f, -1.f},
            Vector3{-1.f, -1.f, 1.f},  Vector3{1.f, -1.f, 1.f},  Vector3{1.f, 1.f, 1.f},  Vector3{-1.f, 1.f, 1.f},
        };
        const std::array<uint32_t, 12> lod0Idx = {0u, 1u, 2u, 0u, 2u, 3u, 4u, 5u, 6u, 4u, 6u, 7u};
        const std::array<uint32_t, 6>  lod1Idx = {0u, 1u, 2u, 4u, 5u, 6u};
        const std::array<uint32_t, 3>  lod2Idx = {0u, 1u, 2u};
        auto                           built =
            MeshBuilder().SetPositions(positions).SetIndices(lod0Idx).AddLod(lod1Idx, 0.4f).AddLod(lod2Idx, 0.15f).Build();
        EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
        return std::get<MeshGeometryData>(std::move(built));
    }

    uint32_t ExpectedLodIndex(const AABB &worldBounds, const Vector3 &viewOrigin, const Matrix4 &proj, std::span<const float> thresholds)
    {
        const BoundingBoxSphere sphere(worldBounds);
        const float             screenSize = LodGroup::CalculateScreenSize(sphere, viewOrigin, proj);
        uint32_t                selected   = 0u;
        for (int32_t i = static_cast<int32_t>(thresholds.size()) - 1; i >= 0; --i) {
            if (thresholds[static_cast<size_t>(i)] >= screenSize) {
                selected = static_cast<uint32_t>(i);
                break;
            }
        }
        return selected;
    }

    struct ResourceHarness {
        MockRenderBackend                      backend;
        std::unique_ptr<RenderThreadSystem>    threads;
        SerialRetirementQueue                  retirement;
        std::unique_ptr<RenderResourceManager> mgr;
        std::shared_ptr<RenderResourceHost>    host;
        uint64_t                               submitSerial = 0u;

        bool Init()
        {
            auto tRes = RenderThreadSystem::Create({2u, 2u});
            if (!std::holds_alternative<std::unique_ptr<RenderThreadSystem>>(tRes)) {
                return false;
            }
            threads = std::move(std::get<std::unique_ptr<RenderThreadSystem>>(tRes));
            auto mRes = RenderResourceManager::Create(backend, *threads, retirement);
            if (!std::holds_alternative<std::unique_ptr<RenderResourceManager>>(mRes)) {
                return false;
            }
            mgr  = std::move(std::get<std::unique_ptr<RenderResourceManager>>(mRes));
            host = RenderResourceHost::Create();
            mgr->SetResourceHost(host);
            return true;
        }

        void FlushOps()
        {
            const auto ops = host->DrainPendingOps();
            if (!ops.empty()) {
                ++submitSerial;
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mgr->ApplyResourceOps(ops, submitSerial)));
            }
        }

        void WaitMeshResident(MeshResHandle handle)
        {
            FlushOps();
            ASSERT_TRUE(PumpUntil(*mgr, backend, *threads, submitSerial, [&]() {
                const auto *slot = mgr->FindMeshReadOnly(handle);
                return slot != nullptr && slot->state == ResidencyState::RESIDENT;
            }));
        }

        void Shutdown()
        {
            if (mgr) {
                mgr->Shutdown();
            }
            retirement.FlushAll();
            if (threads) {
                threads->Shutdown();
            }
        }
    };

    std::shared_ptr<const PreparedFrame> RunPrepare(CpuSceneStore                                              &store,
                                                    std::shared_ptr<const std::vector<ResolvedResourceBinding>> resolved,
                                                    const RenderResourceManager                                *resourceManager,
                                                    uint32_t                                                    workers     = 2u,
                                                    bool                                                        forceSerial = false)
    {
        auto frame = store.Freeze();
        EXPECT_TRUE(frame);
        auto built = BuildPreparedSceneProgram(*frame, std::move(resolved), /*rowsPerChunk=*/4u, {}, {}, {}, resourceManager);
        if (const auto *err = std::get_if<RendererError>(&built)) {
            ADD_FAILURE() << err->message;
            return {};
        }
        auto             program = std::move(std::get<PreparedSceneProgram>(built));
        ScenePrepareInit init;
        init.workers          = workers;
        init.maxParallelNodes = forceSerial ? 0u : 256u;
        auto schedRes         = ScenePrepareScheduler::Create(init);
        EXPECT_NE(schedRes.scheduler, nullptr);
        auto sub = schedRes.scheduler->Submit(*frame, program.work.systems, program.work.kernel, program.work.partitions, program.work.outputs);
        EXPECT_TRUE(sub.Accepted());
        const auto &res = sub.group->Wait();
        EXPECT_TRUE(res.Succeeded()) << res.error;
        auto collected = CollectPreparedScene(program, res);
        EXPECT_TRUE(std::holds_alternative<std::shared_ptr<const PreparedFrame>>(collected));
        return std::holds_alternative<std::shared_ptr<const PreparedFrame>>(collected) ? std::get<std::shared_ptr<const PreparedFrame>>(collected)
                                                                                       : nullptr;
    }

    RenderMeshLodEntry MakeLodEntry(const RenderResourceKey  &meshKey,
                                    const RenderResourceKey  &matKey,
                                    uint32_t                  subMesh,
                                    uint32_t                  lodIndex,
                                    float                     threshold,
                                    MeshResHandle             meshHandle,
                                    MaterialInstanceResHandle matHandle)
    {
        RenderMeshLodEntry e{};
        e.mesh                = {meshKey, 1u};
        e.material            = {matKey, 1u};
        e.subMesh             = subMesh;
        e.lodIndex            = lodIndex;
        e.screenSizeThreshold = threshold;
        e.meshHandle          = meshHandle;
        e.materialHandle      = matHandle;
        return e;
    }

} // namespace

TEST(Stage4UnifiedFovLodCpuTest, RenderMeshLodEntryAndDescEqualityInvariants)
{
    RenderResourceHandlePool pool;
    const RenderResourceKey  meshKeyA{Uuid::CreateWithSeed(10u), 1u, 1u, 1u};
    const RenderResourceKey  meshKeyB{Uuid::CreateWithSeed(11u), 1u, 1u, 1u};
    const RenderResourceKey  matKeyA{Uuid::CreateWithSeed(12u), 1u, 1u, 1u};

    RenderMeshLodEntry a{};
    a.mesh                = {meshKeyA, 1u};
    a.material            = {matKeyA, 1u};
    a.subMesh             = 0u;
    a.lodIndex            = 0u;
    a.screenSizeThreshold = 1.0f;
    a.meshHandle          = pool.AllocateMesh();
    a.materialHandle      = pool.AllocateMaterialInstance();

    RenderMeshLodEntry b = a;
    EXPECT_EQ(a, b);

    b.screenSizeThreshold = 0.4f;
    EXPECT_NE(a, b);
    b = a;
    b.subMesh = 2u;
    EXPECT_NE(a, b);
    b = a;
    b.lodIndex = 1u;
    EXPECT_NE(a, b);
    b = a;
    b.mesh.resource = meshKeyB;
    EXPECT_NE(a, b);
    b = a;
    b.meshHandle = pool.AllocateMesh();
    EXPECT_NE(a, b);
    b = a;
    b.materialHandle = pool.AllocateMaterialInstance();
    EXPECT_NE(a, b);

    RenderMeshDesc desc1{};
    desc1.mesh           = a.mesh;
    desc1.material       = a.material;
    desc1.meshHandle     = a.meshHandle;
    desc1.materialHandle = a.materialHandle;
    desc1.lodChain       = {a};

    RenderMeshDesc desc2 = desc1;
    EXPECT_EQ(desc1, desc2);
    desc2.lodChain.push_back(b);
    EXPECT_NE(desc1, desc2);
}

TEST(Stage4UnifiedFovLodCpuTest, LodChainSelectsDistinctLevelsAcrossNarrowMediumAndWideFovAtIdenticalDistance)
{
    ResourceHarness harness;
    ASSERT_TRUE(harness.Init());

    const uint64_t epoch = harness.backend.GetDeviceEpoch();
    const Uuid     m0Id  = Uuid::CreateWithSeed(1001u);
    const Uuid     m1Id  = Uuid::CreateWithSeed(1002u);
    const Uuid     m2Id  = Uuid::CreateWithSeed(1003u);
    const Uuid     mat0Id = Uuid::CreateWithSeed(2001u);
    const Uuid     mat1Id = Uuid::CreateWithSeed(2002u);
    const Uuid     mat2Id = Uuid::CreateWithSeed(2003u);

    RenderMesh     mesh0 = harness.host->CreateMeshWithMetadata(BuildUnitCubeMesh(1u), m0Id, 1u, 1u, epoch);
    RenderMesh     mesh1 = harness.host->CreateMeshWithMetadata(BuildUnitCubeMesh(2u), m1Id, 1u, 1u, epoch);
    RenderMesh     mesh2 = harness.host->CreateMeshWithMetadata(BuildUnitCubeMesh(3u), m2Id, 1u, 1u, epoch);
    RenderMaterial tpl0  = harness.host->CreateMaterialWithData({}, mat0Id, 1u, 1u, epoch);
    RenderMaterial tpl1  = harness.host->CreateMaterialWithData({}, mat1Id, 1u, 1u, epoch);
    RenderMaterial tpl2  = harness.host->CreateMaterialWithData({}, mat2Id, 1u, 1u, epoch);
    auto           inst0 = tpl0.GetDefaultInstance();
    auto           inst1 = tpl1.GetDefaultInstance();
    auto           inst2 = tpl2.GetDefaultInstance();

    harness.WaitMeshResident(mesh0.GetHandle());
    harness.WaitMeshResident(mesh1.GetHandle());
    harness.WaitMeshResident(mesh2.GetHandle());

    constexpr SceneId    kScene{0u, 1u};
    constexpr ViewportId kVpNarrow{0u, 1u};
    constexpr ViewportId kVpMedium{1u, 1u};
    constexpr ViewportId kVpWide{2u, 1u};

    const Matrix4 projNarrow = MakePerspectiveProj(20.f, 1.f, 0.5f, 200.f);
    const Matrix4 projMedium = MakePerspectiveProj(60.f, 1.f, 0.5f, 200.f);
    const Matrix4 projWide   = MakePerspectiveProj(120.f, 1.f, 0.5f, 200.f);

    const std::array<float, 3> kThresholds{1.0f, 0.4f, 0.15f};
    const AABB                 worldBox{Vector3{-1.f, -1.f, -11.f}, Vector3{1.f, 1.f, -9.f}};
    const Vector3              origin{0.f, 0.f, 0.f};

    // Sanity check math contract against LodGroup::CalculateScreenSize / SelectLod.
    ASSERT_EQ(ExpectedLodIndex(worldBox, origin, projNarrow, kThresholds), 0u);
    ASSERT_EQ(ExpectedLodIndex(worldBox, origin, projMedium, kThresholds), 1u);
    ASSERT_EQ(ExpectedLodIndex(worldBox, origin, projWide, kThresholds), 2u);

    auto makeView = [&](ViewportId vp, const Matrix4 &proj) {
        ViewDesc vd{};
        vd.scene          = kScene;
        vd.output         = vp;
        vd.view           = RenderIdentityMatrix();
        vd.projection     = proj;
        vd.cameraPosition = origin;
        return vd;
    };

    const RenderResourceKey mk0{m0Id, 1u, 1u, epoch};
    const RenderResourceKey mk1{m1Id, 1u, 1u, epoch};
    const RenderResourceKey mk2{m2Id, 1u, 1u, epoch};
    const RenderResourceKey tk0{mat0Id, 1u, 1u, epoch};
    const RenderResourceKey tk1{mat1Id, 1u, 1u, epoch};
    const RenderResourceKey tk2{mat2Id, 1u, 1u, epoch};

    CreateRenderEntity ent{};
    ent.id           = {kScene, {0u, 1u}};
    ent.world        = RenderIdentityMatrix();
    ent.world.v[14]  = -10.f; // World distance = 10.0m, strictly inside frustum for all 3 FOVs.
    RenderMeshDesc meshDesc{};
    meshDesc.mesh           = {mk0, 1u};
    meshDesc.material       = {tk0, 1u};
    meshDesc.subMesh        = 0u;
    meshDesc.castShadow     = true;
    meshDesc.receiveShadow  = true;
    meshDesc.meshHandle     = mesh0.GetHandle();
    meshDesc.materialHandle = inst0.GetHandle();
    meshDesc.lodChain       = {
        MakeLodEntry(mk0, tk0, 0u, 0u, 1.0f, mesh0.GetHandle(), inst0.GetHandle()),
        MakeLodEntry(mk1, tk1, 1u, 1u, 0.4f, mesh1.GetHandle(), inst1.GetHandle()),
        MakeLodEntry(mk2, tk2, 2u, 2u, 0.15f, mesh2.GetHandle(), inst2.GetHandle()),
    };
    ent.mesh = std::move(meshDesc);

    CpuSceneStore store;
    FramePacket   pkt;
    pkt.sequence = 1u;
    pkt.commands = {
        CreateScene{kScene, {}},
        CreateViewport{kVpNarrow, {ViewportKind::OFFSCREEN, {64u, 64u}, PixelFormat::RGBA8_UNORM, 0u}},
        CreateViewport{kVpMedium, {ViewportKind::OFFSCREEN, {64u, 64u}, PixelFormat::RGBA8_UNORM, 0u}},
        CreateViewport{kVpWide, {ViewportKind::OFFSCREEN, {64u, 64u}, PixelFormat::RGBA8_UNORM, 0u}},
        CreateView{{0u, 1u}, makeView(kVpNarrow, projNarrow)},
        CreateView{{1u, 1u}, makeView(kVpMedium, projMedium)},
        CreateView{{2u, 1u}, makeView(kVpWide, projWide)},
        ent,
    };
    const auto applied = store.Apply(pkt);
    ASSERT_TRUE(applied.Succeeded()) << (applied.error ? applied.error->message : "");

    auto resolved = std::make_shared<std::vector<ResolvedResourceBinding>>();
    auto meshVer0 = std::make_shared<const ResourceVersionData>(
        ResourceVersionData{mk0, Name("lod0"), {.bounds = AABB{Vector3{-1.f}, Vector3{1.f}}}});
    auto matVer0 = std::make_shared<const ResourceVersionData>(ResourceVersionData{tk0, Name("mat0"), {}});
    resolved->push_back(ResolvedResourceBinding{{ent.id, ResourceBindingSlot::MESH, 1u, 1u}, mk0, meshVer0});
    resolved->push_back(ResolvedResourceBinding{{ent.id, ResourceBindingSlot::MATERIAL, 1u, 1u}, tk0, matVer0});

    // Verify both serial (1 worker) and parallel (4 workers) produce identical FOV-aware LOD selections.
    const auto serialFrame   = RunPrepare(store, resolved, harness.mgr.get(), 1u, true);
    const auto parallelFrame = RunPrepare(store, resolved, harness.mgr.get(), 4u, false);
    ASSERT_TRUE(serialFrame && parallelFrame);
    ASSERT_EQ(serialFrame->views.size(), 3u);
    ASSERT_EQ(parallelFrame->views.size(), 3u);

    const std::array<MeshResHandle, 3>             expectedMeshes{mesh0.GetHandle(), mesh1.GetHandle(), mesh2.GetHandle()};
    const std::array<MaterialInstanceResHandle, 3> expectedMats{inst0.GetHandle(), inst1.GetHandle(), inst2.GetHandle()};

    for (const auto &frame : {serialFrame, parallelFrame}) {
        for (size_t v = 0u; v < 3u; ++v) {
            SCOPED_TRACE(v);
            ASSERT_EQ(frame->views[v].preparedDraws.size(), 1u);
            const auto &item = frame->views[v].preparedDraws[0];
            EXPECT_EQ(item.mesh, expectedMeshes[v]);
            EXPECT_EQ(item.material, expectedMats[v]);
            EXPECT_EQ(item.subMeshIndex, static_cast<uint32_t>(v));
            EXPECT_EQ(item.lodIndex, static_cast<uint32_t>(v));
        }
    }

    inst0 = {};
    inst1 = {};
    inst2 = {};
    tpl0  = {};
    tpl1  = {};
    tpl2  = {};
    mesh0 = {};
    mesh1 = {};
    mesh2 = {};
    harness.Shutdown();
}

TEST(Stage4UnifiedFovLodCpuTest, SingleMeshMultiLodSelectsFovAwareLodIndexFromMeshResourceSlot)
{
    ResourceHarness harness;
    ASSERT_TRUE(harness.Init());

    const uint64_t epoch   = harness.backend.GetDeviceEpoch();
    const Uuid     meshId  = Uuid::CreateWithSeed(3001u);
    const Uuid     matId   = Uuid::CreateWithSeed(3002u);
    RenderMesh     lodMesh = harness.host->CreateMeshWithMetadata(BuildMultiLodUnitCubeMesh(), meshId, 1u, 1u, epoch);
    RenderMaterial tpl     = harness.host->CreateMaterialWithData({}, matId, 1u, 1u, epoch);
    auto           inst    = tpl.GetDefaultInstance();
    harness.WaitMeshResident(lodMesh.GetHandle());

    const auto *slot = harness.mgr->FindMeshReadOnly(lodMesh.GetHandle());
    ASSERT_NE(slot, nullptr);
    ASSERT_EQ(slot->lods.size(), 3u);
    EXPECT_GT(slot->lods[0].screenSizeThreshold, slot->lods[1].screenSizeThreshold);
    EXPECT_GT(slot->lods[1].screenSizeThreshold, slot->lods[2].screenSizeThreshold);
    EXPECT_NEAR(slot->lods[1].screenSizeThreshold, 0.4f, 1e-5f);
    EXPECT_NEAR(slot->lods[2].screenSizeThreshold, 0.15f, 1e-5f);

    constexpr SceneId    kScene{0u, 1u};
    constexpr ViewportId kVpNarrow{0u, 1u};
    constexpr ViewportId kVpMedium{1u, 1u};
    constexpr ViewportId kVpWide{2u, 1u};

    auto makeView = [&](ViewportId vp, float fovDeg) {
        ViewDesc vd{};
        vd.scene          = kScene;
        vd.output         = vp;
        vd.view           = RenderIdentityMatrix();
        vd.projection     = MakePerspectiveProj(fovDeg, 1.f, 0.5f, 200.f);
        vd.cameraPosition = {0.f, 0.f, 0.f};
        return vd;
    };

    const RenderResourceKey mk{meshId, 1u, 1u, epoch};
    const RenderResourceKey tk{matId, 1u, 1u, epoch};

    CreateRenderEntity ent{};
    ent.id          = {kScene, {0u, 1u}};
    ent.world       = RenderIdentityMatrix();
    ent.world.v[14] = -10.f;
    ent.mesh        = RenderMeshDesc{
        .mesh           = {mk, 1u},
        .material       = {tk, 1u},
        .subMesh        = 0u,
        .meshHandle     = lodMesh.GetHandle(),
        .materialHandle = inst.GetHandle(),
    };

    CpuSceneStore store;
    FramePacket   pkt;
    pkt.sequence = 1u;
    pkt.commands = {
        CreateScene{kScene, {}},
        CreateViewport{kVpNarrow, {ViewportKind::OFFSCREEN, {64u, 64u}, PixelFormat::RGBA8_UNORM, 0u}},
        CreateViewport{kVpMedium, {ViewportKind::OFFSCREEN, {64u, 64u}, PixelFormat::RGBA8_UNORM, 0u}},
        CreateViewport{kVpWide, {ViewportKind::OFFSCREEN, {64u, 64u}, PixelFormat::RGBA8_UNORM, 0u}},
        CreateView{{0u, 1u}, makeView(kVpNarrow, 20.f)},
        CreateView{{1u, 1u}, makeView(kVpMedium, 60.f)},
        CreateView{{2u, 1u}, makeView(kVpWide, 120.f)},
        ent,
    };
    ASSERT_TRUE(store.Apply(pkt).Succeeded());

    auto resolved = std::make_shared<std::vector<ResolvedResourceBinding>>();
    auto meshVer  = std::make_shared<const ResourceVersionData>(
        ResourceVersionData{mk, Name("multilod"), {.bounds = AABB{Vector3{-1.f}, Vector3{1.f}}}});
    auto matVer = std::make_shared<const ResourceVersionData>(ResourceVersionData{tk, Name("mat"), {}});
    resolved->push_back(ResolvedResourceBinding{{ent.id, ResourceBindingSlot::MESH, 1u, 1u}, mk, meshVer});
    resolved->push_back(ResolvedResourceBinding{{ent.id, ResourceBindingSlot::MATERIAL, 1u, 1u}, tk, matVer});

    const auto prepared = RunPrepare(store, resolved, harness.mgr.get(), 3u, false);
    ASSERT_TRUE(prepared);
    ASSERT_EQ(prepared->views.size(), 3u);

    ASSERT_EQ(prepared->views[0].preparedDraws.size(), 1u);
    ASSERT_EQ(prepared->views[1].preparedDraws.size(), 1u);
    ASSERT_EQ(prepared->views[2].preparedDraws.size(), 1u);

    EXPECT_EQ(prepared->views[0].preparedDraws[0].mesh, lodMesh.GetHandle());
    EXPECT_EQ(prepared->views[0].preparedDraws[0].lodIndex, 0u);
    EXPECT_EQ(prepared->views[1].preparedDraws[0].lodIndex, 1u);
    EXPECT_EQ(prepared->views[2].preparedDraws[0].lodIndex, 2u);

    inst    = {};
    tpl     = {};
    lodMesh = {};
    harness.Shutdown();
}

TEST(Stage4UnifiedFovLodCpuTest, ExplicitDrawDistanceCullingCoexistsWithFovAwareLodSelection)
{
    ResourceHarness harness;
    ASSERT_TRUE(harness.Init());

    const uint64_t epoch  = harness.backend.GetDeviceEpoch();
    const Uuid     m0Id   = Uuid::CreateWithSeed(4001u);
    const Uuid     m1Id   = Uuid::CreateWithSeed(4002u);
    const Uuid     m2Id   = Uuid::CreateWithSeed(4003u);
    const Uuid     matId  = Uuid::CreateWithSeed(4010u);

    RenderMesh     mesh0 = harness.host->CreateMeshWithMetadata(BuildUnitCubeMesh(1u), m0Id, 1u, 1u, epoch);
    RenderMesh     mesh1 = harness.host->CreateMeshWithMetadata(BuildUnitCubeMesh(1u), m1Id, 1u, 1u, epoch);
    RenderMesh     mesh2 = harness.host->CreateMeshWithMetadata(BuildUnitCubeMesh(1u), m2Id, 1u, 1u, epoch);
    RenderMaterial tpl   = harness.host->CreateMaterialWithData({}, matId, 1u, 1u, epoch);
    auto           inst  = tpl.GetDefaultInstance();

    harness.WaitMeshResident(mesh0.GetHandle());
    harness.WaitMeshResident(mesh1.GetHandle());
    harness.WaitMeshResident(mesh2.GetHandle());

    constexpr SceneId    kScene{0u, 1u};
    constexpr ViewportId kVp{0u, 1u};
    const Matrix4        proj = MakePerspectiveProj(60.f, 1.f, 0.5f, 200.f);

    ViewDesc vd{};
    vd.scene          = kScene;
    vd.output         = kVp;
    vd.view           = RenderIdentityMatrix();
    vd.projection     = proj;
    vd.cameraPosition = {0.f, 0.f, 0.f};

    const RenderResourceKey mk0{m0Id, 1u, 1u, epoch};
    const RenderResourceKey mk1{m1Id, 1u, 1u, epoch};
    const RenderResourceKey mk2{m2Id, 1u, 1u, epoch};
    const RenderResourceKey tk{matId, 1u, 1u, epoch};

    auto makeEntity = [&](uint32_t idx, float zPos, float minDist, float maxDist) {
        CreateRenderEntity cmd{};
        cmd.id                         = {kScene, {idx, 1u}};
        cmd.world                      = RenderIdentityMatrix();
        cmd.world.v[14]                = zPos;
        cmd.visibility.minDrawDistance = minDist;
        cmd.visibility.maxDrawDistance = maxDist;
        RenderMeshDesc desc{};
        desc.mesh           = {mk0, 1u};
        desc.material       = {tk, 1u};
        desc.subMesh        = 0u;
        desc.meshHandle     = mesh0.GetHandle();
        desc.materialHandle = inst.GetHandle();
        desc.lodChain       = {
            MakeLodEntry(mk0, tk, 0u, 0u, 1.0f, mesh0.GetHandle(), inst.GetHandle()),
            MakeLodEntry(mk1, tk, 0u, 1u, 0.4f, mesh1.GetHandle(), inst.GetHandle()),
            MakeLodEntry(mk2, tk, 0u, 2u, 0.15f, mesh2.GetHandle(), inst.GetHandle()),
        };
        cmd.mesh = std::move(desc);
        return cmd;
    };

    // Entity 0: dist 5m (< minDrawDistance 10m) -> culled.
    // Entity 1: dist 15m (in [10m, 25m)) -> visible, FOV 60 deg -> screenSize = 0.20 -> LOD 1.
    // Entity 2: dist 35m (>= maxDrawDistance 25m) -> culled.
    // Entity 3: dist 60m with min=0, max=0 (unbounded) -> visible, screenSize = 0.05 -> LOD 2.
    const auto e0 = makeEntity(0u, -5.f, 10.f, 25.f);
    const auto e1 = makeEntity(1u, -15.f, 10.f, 25.f);
    const auto e2 = makeEntity(2u, -35.f, 10.f, 25.f);
    const auto e3 = makeEntity(3u, -60.f, 0.f, 0.f);

    CpuSceneStore store;
    FramePacket   pkt;
    pkt.sequence = 1u;
    pkt.commands = {
        CreateScene{kScene, {}},
        CreateViewport{kVp, {ViewportKind::OFFSCREEN, {64u, 64u}, PixelFormat::RGBA8_UNORM, 0u}},
        CreateView{{0u, 1u}, vd},
        e0, e1, e2, e3,
    };
    ASSERT_TRUE(store.Apply(pkt).Succeeded());

    auto resolved = std::make_shared<std::vector<ResolvedResourceBinding>>();
    auto meshVer0 = std::make_shared<const ResourceVersionData>(
        ResourceVersionData{mk0, Name("lod0"), {.bounds = AABB{Vector3{-1.f}, Vector3{1.f}}}});
    auto matVer = std::make_shared<const ResourceVersionData>(ResourceVersionData{tk, Name("mat"), {}});
    for (uint32_t i = 0u; i < 4u; ++i) {
        const RenderEntityRef ref{kScene, {i, 1u}};
        resolved->push_back(ResolvedResourceBinding{{ref, ResourceBindingSlot::MESH, 1u, 1u}, mk0, meshVer0});
        resolved->push_back(ResolvedResourceBinding{{ref, ResourceBindingSlot::MATERIAL, 1u, 1u}, tk, matVer});
    }

    const auto prepared = RunPrepare(store, resolved, harness.mgr.get(), 2u, false);
    ASSERT_TRUE(prepared);
    ASSERT_EQ(prepared->views.size(), 1u);
    const auto &draws = prepared->views[0].preparedDraws;
    ASSERT_EQ(draws.size(), 2u);

    EXPECT_EQ(draws[0].entityIndex, 1u);
    EXPECT_EQ(draws[0].lodIndex, 1u);
    EXPECT_EQ(draws[0].mesh, mesh1.GetHandle());

    EXPECT_EQ(draws[1].entityIndex, 3u);
    EXPECT_EQ(draws[1].lodIndex, 2u);
    EXPECT_EQ(draws[1].mesh, mesh2.GetHandle());

    // Ultra-narrow FOV (screenSize > 1.0) defaults to LOD 0; SetRenderMesh replaces lodChain cleanly.
    ViewDesc zoomVd = vd;
    zoomVd.projection = MakePerspectiveProj(10.f, 1.f, 0.5f, 200.f);
    FramePacket zoomPkt;
    zoomPkt.sequence = 2u;
    zoomPkt.commands = {UpdateView{{0u, 1u}, zoomVd, 1u}};
    ASSERT_TRUE(store.Apply(zoomPkt).Succeeded());
    const auto zoomFrame = RunPrepare(store, resolved, harness.mgr.get(), 2u, false);
    ASSERT_TRUE(zoomFrame);
    ASSERT_EQ(zoomFrame->views[0].preparedDraws.size(), 2u);
    EXPECT_EQ(zoomFrame->views[0].preparedDraws[0].entityIndex, 1u);
    EXPECT_EQ(zoomFrame->views[0].preparedDraws[0].lodIndex, 0u);
    EXPECT_EQ(zoomFrame->views[0].preparedDraws[0].mesh, mesh0.GetHandle());

    // Replace entity 3's lodChain with a 2-level chain; wide view now clamps to level 1 (mesh1).
    RenderMeshDesc twoLevel{};
    twoLevel.mesh           = {mk0, 1u};
    twoLevel.material       = {tk, 1u};
    twoLevel.meshHandle     = mesh0.GetHandle();
    twoLevel.materialHandle = inst.GetHandle();
    twoLevel.lodChain       = {
        MakeLodEntry(mk0, tk, 0u, 0u, 1.0f, mesh0.GetHandle(), inst.GetHandle()),
        MakeLodEntry(mk1, tk, 0u, 1u, 0.5f, mesh1.GetHandle(), inst.GetHandle()),
    };
    FramePacket updateMeshPkt;
    updateMeshPkt.sequence = 3u;
    updateMeshPkt.commands = {
        UpdateView{{0u, 1u}, vd, 2u},
        SetRenderMesh{{kScene, {3u, 1u}}, std::move(twoLevel), 1u},
    };
    ASSERT_TRUE(store.Apply(updateMeshPkt).Succeeded());
    const auto updatedFrame = RunPrepare(store, resolved, harness.mgr.get(), 2u, false);
    ASSERT_TRUE(updatedFrame);
    ASSERT_EQ(updatedFrame->views[0].preparedDraws.size(), 2u);
    EXPECT_EQ(updatedFrame->views[0].preparedDraws[1].entityIndex, 3u);
    EXPECT_EQ(updatedFrame->views[0].preparedDraws[1].lodIndex, 1u);
    EXPECT_EQ(updatedFrame->views[0].preparedDraws[1].mesh, mesh1.GetHandle());

    inst  = {};
    tpl   = {};
    mesh0 = {};
    mesh1 = {};
    mesh2 = {};
    harness.Shutdown();
}
