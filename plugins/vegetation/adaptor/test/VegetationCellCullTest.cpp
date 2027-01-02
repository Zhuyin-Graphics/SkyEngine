//
// Created on 2026/12/22.
//

#include <aurora/shader/ShaderFileSystem.h>
#include <core/async/Task.h>
#include <framework/world/World.h>
#include <vegetation/VegetationRenderAdaptor.h>
#include <vegetation/VegetationSystem.h>
#include <vegetation/adaptor/VegetationCellManager.h>
#include <vegetation/adaptor/VegetationGeometry.h>
#include <vegetation/adaptor/VegetationRenderFeature.h>
#include <vegetation/adaptor/VegetationRenderSource.h>

#include <cmath>
#include <gtest/gtest.h>
#include <memory>
#include <vector>

using namespace sky;
using namespace sky::vegetation;

namespace {
    Matrix4 LookAtMatrix(const Vector3 &eye, const Vector3 &target, const Vector3 &up)
    {
        Vector3 z = eye - target;
        z.Normalize();
        Vector3 x = up.Cross(z);
        x.Normalize();
        Vector3 y = z.Cross(x);

        Matrix4 view = Matrix4::Identity();
        view[0]      = Vector4(x.x, y.x, z.x, 0.f);
        view[1]      = Vector4(x.y, y.y, z.y, 0.f);
        view[2]      = Vector4(x.z, y.z, z.z, 0.f);
        view[3]      = Vector4(-x.Dot(eye), -y.Dot(eye), -z.Dot(eye), 1.f);
        return view;
    }

    Matrix4 PerspectiveMatrix(float fovYDeg, float aspect, float nearZ, float farZ)
    {
        const float f   = 1.f / std::tan(fovYDeg * 3.14159265f / 360.f);
        Matrix4     out = {};
        out[0][0]       = f / aspect;
        out[1][1]       = f;
        out[2][2]       = farZ / (nearZ - farZ);
        out[2][3]       = -1.f;
        out[3][2]       = (nearZ * farZ) / (nearZ - farZ);
        return out;
    }

    class FlatSyntheticSurface final : public IVegetationSurfaceProvider {
    public:
        bool SampleSurface(const Vector3 &worldPos, VegetationSurfaceSample &out) const override
        {
            out.height          = 2.f + 0.5f * std::sin(worldPos.x * 0.05f);
            out.normal          = Vector3(0.f, 1.f, 0.f);
            out.layerWeights[0] = 1.f;
            out.valid           = true;
            return true;
        }
        float GetCellSize() const override { return 32.f; }
        AABB  GetCellBounds(int32_t cellX, int32_t cellY) const override
        {
            const float x0 = static_cast<float>(cellX) * 32.f;
            const float z0 = static_cast<float>(cellY) * 32.f;
            return AABB(Vector3(x0, 0.f, z0), Vector3(x0 + 32.f, 4.f, z0 + 32.f));
        }
        void GetCellRange(const AABB &region, int32_t &minX, int32_t &minY, int32_t &maxX, int32_t &maxY) const override
        {
            minX = static_cast<int32_t>(std::floor(region.min.x / 32.f));
            minY = static_cast<int32_t>(std::floor(region.min.z / 32.f));
            maxX = static_cast<int32_t>(std::floor(region.max.x / 32.f));
            maxY = static_cast<int32_t>(std::floor(region.max.z / 32.f));
        }
        void AddSurfaceListener(IVegetationSurfaceListener *) override {}
        void RemoveSurfaceListener(IVegetationSurfaceListener *) override {}
    };
} // namespace

TEST(VegetationGeometryTest, BuildsValidNearTuftAndFarBillboardMeshes)
{
    const auto nearMesh = BuildNearFoliageTuftMesh();
    const auto farMesh  = BuildFarBillboardPatchMesh();

    EXPECT_GT(nearMesh.vertices.size(), farMesh.vertices.size());
    EXPECT_GT(nearMesh.indices.size(), farMesh.indices.size());
    EXPECT_EQ(farMesh.vertices.size(), 8u);
    EXPECT_EQ(farMesh.indices.size(), 12u);

    for (const auto &v : nearMesh.vertices) {
        EXPECT_GE(v.uvMeta.y, 0.f);
        EXPECT_LE(v.uvMeta.y, 1.f);
        EXPECT_FLOAT_EQ(v.uvMeta.w, 0.f);
    }
    for (const uint32_t idx : nearMesh.indices) {
        EXPECT_LT(idx, nearMesh.vertices.size());
    }
    for (const auto &v : farMesh.vertices) {
        EXPECT_FLOAT_EQ(v.uvMeta.w, 1.f);
    }
    for (const uint32_t idx : farMesh.indices) {
        EXPECT_LT(idx, farMesh.vertices.size());
    }
}

TEST(VegetationCellManagerTest, ConservativeCellCullSkipsEmptyFrustumCulledAndFarCells)
{
    VegetationCellManager mgr;

    // Cell (0,0): directly in front of camera at z=20..52 (visible).
    VegetationRenderCell nearCell;
    nearCell.cellX        = 0;
    nearCell.cellY        = 0;
    nearCell.bounds       = AABB(Vector3(-16.f, 0.f, 20.f), Vector3(16.f, 1.f, 52.f));
    nearCell.densityScale = 1.f;
    for (int i = 0; i < 20; ++i) {
        nearCell.instances.push_back(VegetationInstance{Vector3(-8.f + static_cast<float>(i), 0.5f, 34.f), static_cast<float>(i * 17), 1.f, 0u,
                                                        static_cast<uint32_t>(i % 4)});
    }
    mgr.UpsertCell(nearCell);

    // Cell (1,0): empty cell in view -> must be skipped.
    VegetationRenderCell emptyCell;
    emptyCell.cellX  = 1;
    emptyCell.cellY  = 0;
    emptyCell.bounds = AABB(Vector3(16.f, 0.f, 20.f), Vector3(48.f, 1.f, 52.f));
    mgr.UpsertCell(emptyCell);

    // Cell (0,-3): strictly behind camera at z=-90..-60 -> frustum culled while remaining resident.
    VegetationRenderCell behindCell;
    behindCell.cellX  = 0;
    behindCell.cellY  = -3;
    behindCell.bounds = AABB(Vector3(-16.f, 0.f, -90.f), Vector3(16.f, 1.f, -60.f));
    behindCell.instances.push_back(VegetationInstance{Vector3(0.f, 0.5f, -75.f), 0.f, 1.f, 0u, 0u});
    mgr.UpsertCell(behindCell);

    // Cell (0,10): in front but beyond maxDrawDistance (z=400..432 > 220m) -> distance culled.
    VegetationRenderCell farCell;
    farCell.cellX  = 0;
    farCell.cellY  = 10;
    farCell.bounds = AABB(Vector3(-16.f, 0.f, 400.f), Vector3(16.f, 1.f, 432.f));
    farCell.instances.push_back(VegetationInstance{Vector3(0.f, 0.5f, 416.f), 0.f, 1.f, 0u, 0u});
    mgr.UpsertCell(farCell);

    const Vector3 eye(0.f, 6.f, 0.f);
    const Matrix4 vp      = PerspectiveMatrix(55.f, 16.f / 9.f, 0.5f, 500.f) * LookAtMatrix(eye, Vector3(0.f, 2.f, 40.f), Vector3(0.f, 1.f, 0.f));
    const auto    frustum = ExtractVegetationFrustumPlanes(vp);

    VegetationRenderConfig cfg;
    cfg.maxDrawDistance     = 220.f;
    cfg.maxVegetationHeight = 4.f;

    VegetationCellCullResult res;
    mgr.GatherVisibleCellCandidates(frustum, eye, cfg, res);
    EXPECT_EQ(res.totalCells, 4u);
    EXPECT_EQ(res.visibleCells, 1u);
    EXPECT_EQ(res.skippedEmptyCells, 1u);
    EXPECT_EQ(res.culledCells, 2u);
    EXPECT_EQ(res.candidates.size(), 20u);

    // Culling must never evict resident cells.
    EXPECT_EQ(mgr.GetResidentCellCount(), 4u);
    EXPECT_TRUE(mgr.HasCell(0, -3));
    EXPECT_TRUE(mgr.HasCell(0, 10));
}

TEST(VegetationCellManagerTest, CpuInstanceCullSplitsNearInstancedAndFarBillboardWithFade)
{
    VegetationRenderConfig cfg;
    cfg.nearTierDistance    = 40.f;
    cfg.farTierDistance     = 100.f;
    cfg.maxDrawDistance     = 140.f;
    cfg.fadeWidth           = 16.f;
    cfg.maxVegetationHeight = 4.f;

    std::vector<GpuVegetationInstance> cands;
    // Near instance (z = 20m < 40m): near tier only, fade = 1.
    cands.push_back(GpuVegetationInstance{Vector4(0.f, 0.f, 20.f, 1.f), Vector4(0.f, 0.f, 1.f, 0.05f)});
    // Transition instance (z = 48m in [40, 56]): present in BOTH near and far tiers with blended fade in (0, 1).
    cands.push_back(GpuVegetationInstance{Vector4(0.f, 0.f, 48.f, 1.f), Vector4(0.f, 1.f, 1.f, 0.05f)});
    // Far instance (z = 85m in [56, 100]): far billboard tier only.
    cands.push_back(GpuVegetationInstance{Vector4(0.f, 0.f, 85.f, 1.f), Vector4(0.f, 2.f, 1.f, 0.05f)});
    // Behind camera instance (z = -25m): culled from both tiers.
    cands.push_back(GpuVegetationInstance{Vector4(0.f, 0.f, -25.f, 1.f), Vector4(0.f, 0.f, 1.f, 0.05f)});

    const Vector3 eye(0.f, 4.f, 0.f);
    const Matrix4 vp      = PerspectiveMatrix(60.f, 16.f / 9.f, 0.5f, 300.f) * LookAtMatrix(eye, Vector3(0.f, 1.f, 50.f), Vector3(0.f, 1.f, 0.f));
    const auto    frustum = ExtractVegetationFrustumPlanes(vp);

    std::vector<GpuVegetationInstance> nearVis;
    std::vector<GpuVegetationInstance> farVis;
    VegetationCellManager::CullInstancesCpu(cands, frustum, eye, cfg, nearVis, farVis);

    ASSERT_EQ(nearVis.size(), 2u);
    EXPECT_FLOAT_EQ(nearVis[0].inst1.z, 1.f);
    EXPECT_GT(nearVis[1].inst1.z, 0.05f);
    EXPECT_LT(nearVis[1].inst1.z, 0.95f);

    ASSERT_EQ(farVis.size(), 2u);
    EXPECT_GT(farVis[0].inst1.z, 0.05f);
    EXPECT_LT(farVis[0].inst1.z, 0.95f);
    EXPECT_FLOAT_EQ(farVis[1].inst1.z, 1.f);
}

TEST(VegetationRenderFeatureTest, CoreFactorySeamDrivesSourceAndPayloadRoundTrip)
{
    auto source = std::make_shared<VegetationRenderSource>(aurora::RenderFeatureId{aurora::BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR, 1u});
    VegetationRenderFactory::Get()->Register(std::make_shared<AuroraSceneVegetationRenderFactory>(source));

    WorldPtr             world = World::CreateWorld();
    FlatSyntheticSurface surface;
    auto                *sys = new VegetationSystem();
    world->AddSubSystem(Name(VegetationSystem::NAME.data()), sys);
    ASSERT_NE(sys, nullptr);
    sys->SetSurfaceProvider(&surface);

    VegetationBiome biome;
    biome.id      = 1u;
    biome.density = 1.f;
    biome.species.push_back(VegetationSpecies{Uuid::Create(), 1.f, 0.8f, 1.2f, 360.f, 1.f});
    VegetationPalette palette;
    palette.biomes.push_back(biome);
    sys->SetPalette(palette);

    VegetationPlacementConfig placement;
    placement.seed                 = 42u;
    placement.pointsPerSquareMeter = 0.04f;
    sys->SetPlacementConfig(placement);

    VegetationWindConfig wind;
    wind.strength = 0.75f;
    sys->SetWindConfig(wind);
    sys->SetInteractors({VegetationInteractor{Vector3(16.f, 2.f, 16.f), 3.f, 1.2f}});

    sys->SetStreamingEnabled(true);
    sys->SetStreamingRadii(40.f, 64.f);
    sys->SetLoadBudget(16u);
    sys->SetStreamingFocus(Vector3(16.f, 2.f, 16.f));

    for (int i = 0; i < 8; ++i) {
        world->Tick(0.016f);
        TaskExecutor::Get()->WaitForAll();
        world->Tick(0.016f);
        if (sys->GetPendingCellCount() == 0u && sys->GetLoadedCellCount() > 0u) {
            break;
        }
    }
    ASSERT_GT(sys->GetLoadedCellCount(), 0u);
    EXPECT_TRUE(source->HasPendingSync());

    aurora::FramePacket                 packet;
    packet.timeSeconds = 2.5;
    aurora::SceneExtensionSourceView    view{world->GetRuntimeId(), {0u, 1u}, Vector3(16.f, 6.f, 16.f)};
    aurora::SceneExtensionSourceContext ctx;
    ctx.scene                = {0u, 1u};
    ctx.hostEpoch            = 1u;
    ctx.views                = std::span(&view, 1u);
    ctx.shaders.sources      = std::make_shared<aurora::ShaderFileSystem>();

    ASSERT_FALSE(source->Append(packet, ctx).has_value());
    ASSERT_EQ(packet.featureCommands.size(), 1u);
    ASSERT_EQ(packet.extensions.size(), 1u);

    auto feature = source->GetFeature();
    ASSERT_NE(feature, nullptr);
    EXPECT_FALSE(feature->Validate(packet.extensions[0]).has_value());

    auto decoded = DecodeVegetationRenderPayload(packet.extensions[0]);
    ASSERT_TRUE(std::holds_alternative<const VegetationRenderSnapshot *>(decoded));
    const auto *snap = std::get<const VegetationRenderSnapshot *>(decoded);
    ASSERT_NE(snap, nullptr);
    EXPECT_TRUE(packet.extensions[0].bytes.empty());
    EXPECT_TRUE(snap->resetAll);
    EXPECT_FLOAT_EQ(snap->timeSeconds, 2.5f);
    EXPECT_FLOAT_EQ(snap->wind.strength, 0.75f);
    ASSERT_EQ(snap->interactors.size(), 1u);
    EXPECT_EQ(snap->addedOrUpdated.size(), sys->GetLoadedCellCount());

    // Steady-state frame omits redundant idle heartbeat payload when viewport is already bound.
    aurora::FramePacket steadyPacket;
    steadyPacket.timeSeconds = 3.0;
    ASSERT_FALSE(source->Append(steadyPacket, ctx).has_value());
    EXPECT_TRUE(steadyPacket.extensions.empty());

    // Corrupted / trailing-bytes payload is cleanly rejected by Validate().
    aurora::FrameExtensionPayload bad = packet.extensions[0];
    bad.bytes.resize(8u);
    EXPECT_TRUE(feature->Validate(bad).has_value());

    world.Reset(nullptr);
    VegetationRenderFactory::Get()->UnRegister();
}
