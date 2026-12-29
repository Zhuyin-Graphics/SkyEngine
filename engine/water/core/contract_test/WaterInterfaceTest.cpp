//
// Created on 2026/12/17.
//

#include <algorithm>
#include <array>
#include <cmath>
#include <core/math/MathUtil.h>
#include <core/math/Transform.h>
#include <gtest/gtest.h>
#include <limits>
#include <vector>
#include <water/WaterIntegration.h>
#include <water/WaterPhysics.h>
#include <water/WaterRendering.h>
#include <water/WaterSnapshot.h>
#include <water/WaterSync.h>
#include <water/WaterTypes.h>
#include <water/body/LakeWaterBody.h>
#include <water/body/OceanWaterBody.h>
#include <water/body/RiverWaterBody.h>
#include <water/body/WaterfallWaterBody.h>
#include <water/geometry/CustomMeshGeometry.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/geometry/SimpleMeshGeometry.h>
#include <water/wave/CompositeWaveSimulator.h>
#include <water/wave/GerstnerWaveSimulator.h>
#include <water/wave/WaveParticleSimulator.h>

#if __has_include(<water/WaterSession.h>) || __has_include(<framework/world/World.h>) || \
    __has_include(<water/geometry/VatMeshGeometry.h>)
    #error Water.Interface must not expose concrete WaterSession, Framework, or removed VatMeshGeometry headers.
#endif

using namespace sky;
using namespace sky::water;

namespace {
    void ExpectMatrixNear(const Matrix4 &a, const Matrix4 &b, float eps = 1e-5f)
    {
        for (uint32_t col = 0; col < 4u; ++col) {
            for (uint32_t row = 0; row < 4u; ++row) {
                EXPECT_NEAR(a[col][row], b[col][row], eps);
            }
        }
    }

    void ExpectPatchValid(const WaterMeshPatch &patch)
    {
        EXPECT_FALSE(patch.vertices.empty());
        EXPECT_FALSE(patch.indices.empty());
        EXPECT_EQ(patch.indices.size() % 3u, 0u);
        for (const auto &v : patch.vertices) {
            EXPECT_TRUE(std::isfinite(v.positionAndU.x));
            EXPECT_TRUE(std::isfinite(v.positionAndU.y));
            EXPECT_TRUE(std::isfinite(v.positionAndU.z));
            EXPECT_TRUE(std::isfinite(v.positionAndU.w));
            EXPECT_TRUE(std::isfinite(v.normalAndV.x));
            EXPECT_TRUE(std::isfinite(v.normalAndV.y));
            EXPECT_TRUE(std::isfinite(v.normalAndV.z));
            EXPECT_TRUE(std::isfinite(v.normalAndV.w));
        }
        for (const uint32_t idx : patch.indices) {
            EXPECT_LT(idx, patch.vertices.size());
        }
    }

    bool Overlap1D(float minA, float maxA, float minB, float maxB, float eps)
    {
        return std::min(maxA, maxB) - std::max(minA, minB) > eps;
    }

    uint8_t ComputeExpectedStitchMask(const std::vector<OceanQuadtreeNode> &nodes, size_t idx)
    {
        const auto &a       = nodes[idx];
        const float halfA   = a.size * 0.5f;
        const float aMinX   = a.centerXZ.x - halfA;
        const float aMaxX   = a.centerXZ.x + halfA;
        const float aMinZ   = a.centerXZ.y - halfA;
        const float aMaxZ   = a.centerXZ.y + halfA;
        const float eps     = 1e-3f;
        uint8_t     mask    = 0;

        for (size_t j = 0; j < nodes.size(); ++j) {
            if (j == idx)
                continue;
            const auto &b     = nodes[j];
            const float halfB = b.size * 0.5f;
            const float bMinX = b.centerXZ.x - halfB;
            const float bMaxX = b.centerXZ.x + halfB;
            const float bMinZ = b.centerXZ.y - halfB;
            const float bMaxZ = b.centerXZ.y + halfB;

            if (Overlap1D(aMinZ, aMaxZ, bMinZ, bMaxZ, eps)) {
                if (std::abs(aMinX - bMaxX) <= eps) {
                    EXPECT_LE(std::abs(static_cast<int32_t>(a.depth) - static_cast<int32_t>(b.depth)), 1);
                    if (b.depth < a.depth)
                        mask |= 0x1u;
                }
                if (std::abs(aMaxX - bMinX) <= eps) {
                    EXPECT_LE(std::abs(static_cast<int32_t>(a.depth) - static_cast<int32_t>(b.depth)), 1);
                    if (b.depth < a.depth)
                        mask |= 0x2u;
                }
            }
            if (Overlap1D(aMinX, aMaxX, bMinX, bMaxX, eps)) {
                if (std::abs(aMinZ - bMaxZ) <= eps) {
                    EXPECT_LE(std::abs(static_cast<int32_t>(a.depth) - static_cast<int32_t>(b.depth)), 1);
                    if (b.depth < a.depth)
                        mask |= 0x4u;
                }
                if (std::abs(aMaxZ - bMinZ) <= eps) {
                    EXPECT_LE(std::abs(static_cast<int32_t>(a.depth) - static_cast<int32_t>(b.depth)), 1);
                    if (b.depth < a.depth)
                        mask |= 0x8u;
                }
            }
        }
        return mask;
    }
} // namespace

TEST(WaterInterface, GerstnerAndWaveParticleSimulatorsOperateIndependently)
{
    GerstnerWaveConfig gerstnerCfg;
    gerstnerCfg.waveCount = 2;
    GerstnerWaveSimulator gerstner(gerstnerCfg);
    gerstner.Step(0.1, 1.25);
    const auto gField = gerstner.CaptureField();
    ASSERT_NE(gField, nullptr);
    EXPECT_EQ(gField->GetKind(), WaterWaveSimulatorKind::GERSTNER);

    WaterWaveSample gSample;
    ASSERT_FALSE(gField->SampleWave({8.f, -3.f}, gSample));
    EXPECT_NEAR(gSample.normal.Length(), 1.f, 1e-4f);

    WaveParticleSimulatorConfig wpCfg;
    wpCfg.globalDamping = 0.05f;
    WaveParticleSimulator wpSim(wpCfg);
    WaveDisturbance             impulse;
    impulse.originXZ        = {0.f, 0.f};
    impulse.amplitude       = 0.6f;
    impulse.radius          = 4.f;
    impulse.dispersionSpeed = 2.f;
    impulse.lifetimeSeconds = 3.f;
    ASSERT_FALSE(wpSim.ApplyDisturbance(impulse));
    wpSim.Step(0.5, 0.5);
    EXPECT_EQ(wpSim.GetActiveParticleCount(), 1u);

    const auto wpField = wpSim.CaptureField();
    ASSERT_NE(wpField, nullptr);
    EXPECT_EQ(wpField->GetKind(), WaterWaveSimulatorKind::WAVE_PARTICLE);
    WaterWaveSample wpSample;
    ASSERT_FALSE(wpField->SampleWave({1.f, 0.f}, wpSample));
    EXPECT_GT(wpSample.displacement.y, 0.2f);

    CompositeWaveSimulator composite;
    composite.AddSimulator(gerstner.Clone());
    composite.AddSimulator(wpSim.Clone());
    const auto compField = composite.CaptureField();
    EXPECT_EQ(compField->GetKind(), WaterWaveSimulatorKind::COMPOSITE);
    WaterWaveSample compSample;
    ASSERT_FALSE(compField->SampleWave({1.f, 0.f}, compSample));
    WaterWaveSample gAtOrigin;
    ASSERT_FALSE(gField->SampleWave({1.f, 0.f}, gAtOrigin));
    EXPECT_NEAR(compSample.displacement.y, gAtOrigin.displacement.y + wpSample.displacement.y, 1e-4f);
}

TEST(WaterInterface, GeometriesGeneratePatchesWithoutWaveSimulators)
{
    InfiniteOceanMeshSettings infSettings;
    infSettings.worldExtent       = 512.f;
    infSettings.lodLevels         = 2;
    infSettings.patchSubdivisions = 8;
    infSettings.lodSplitRatio     = 2.0f;
    infSettings.followCameraXZ    = true;
    InfiniteOceanGeometry infGeom(infSettings);
    const auto            infNodes = infGeom.BuildQuadtreeNodes({100.f, 20.f, -50.f}, {-500.f, 0.f, -500.f}, {500.f, 0.f, 500.f});
    const auto            infPatch = infGeom.GeneratePatch({100.f, 20.f, -50.f}, {-500.f, 0.f, -500.f}, {500.f, 0.f, 500.f});
    EXPECT_EQ(infGeom.GetType(), WaterGeometryType::INFINITE_OCEAN_MESH);
    EXPECT_FALSE(infNodes.empty());
    EXPECT_EQ(infPatch.vertices.size(), infNodes.size() * 81u);
    ExpectPatchValid(infPatch);

    SimpleMeshGeometry simpleGeom(SimpleMeshSettings{4, 4, false});
    const auto         simplePatch = simpleGeom.GeneratePatch({999.f, 0.f, 999.f}, {-20.f, 2.f, -20.f}, {20.f, 2.f, 20.f});
    EXPECT_EQ(simpleGeom.GetType(), WaterGeometryType::SIMPLE_MESH);
    EXPECT_EQ(simplePatch.vertices.size(), 25u);
    EXPECT_EQ(simplePatch.indices.size(), 4u * 4u * 6u);
    EXPECT_FLOAT_EQ(simplePatch.vertices.front().positionAndU.x, -20.f);

    CustomMeshGeometry customGeom;
    EXPECT_EQ(customGeom.GetType(), WaterGeometryType::CUSTOM_MESH);
    EXPECT_FALSE(customGeom.Validate().has_value());
}

TEST(WaterInterface, AbstractWaterBodiesResolveByPriorityAndSampleDistinctBehaviors)
{
    OceanBodyParams oceanParams;
    oceanParams.procedural.whirlpool.enabled         = true;
    oceanParams.procedural.whirlpool.outerRadius     = 10.f;
    oceanParams.procedural.whirlpool.coreRadius      = 2.f;
    oceanParams.procedural.whirlpool.drawdownDepth   = 3.f;
    oceanParams.procedural.whirlpool.tangentialSpeed = 5.f;
    OceanWaterBody ocean(Uuid::Create(), oceanParams, std::make_unique<GerstnerWaveSimulator>(),
                         std::make_unique<InfiniteOceanGeometry>());

    RiverBodyParams riverParams;
    riverParams.surfaceElevation = 4.f;
    riverParams.flowVelocity     = {3.5f, 1.f};
    riverParams.boundsMin        = {-20.f, -5.f, -20.f};
    riverParams.boundsMax        = {20.f, 5.f, 20.f};
    RiverWaterBody river(Uuid::Create(), riverParams, std::make_unique<WaveParticleSimulator>(),
                         std::make_unique<SimpleMeshGeometry>());

    LakeBodyParams lakeParams;
    lakeParams.surfaceElevation = 12.f;
    lakeParams.depth            = 15.f;
    lakeParams.boundsMin        = {40.f, -10.f, -20.f};
    lakeParams.boundsMax        = {80.f, 10.f, 20.f};
    LakeWaterBody lake(Uuid::Create(), lakeParams, std::make_unique<WaveParticleSimulator>(),
                       std::make_unique<SimpleMeshGeometry>());

    WaterfallBodyParams wfParams;
    wfParams.topElevation = 20.f;
    wfParams.dropHeight   = 15.f;
    wfParams.boundsMin    = {100.f, 0.f, 0.f};
    wfParams.boundsMax    = {110.f, 20.f, 10.f};
    WaterfallWaterBody waterfall(Uuid::Create(), wfParams, std::make_unique<WaveParticleSimulator>(),
                                 std::make_unique<SimpleMeshGeometry>());

    ocean.Step(0.1, 1.25);
    river.Step(0.1, 1.25);
    lake.Step(0.1, 1.25);
    waterfall.Step(0.1, 1.25);

    WaterSnapshot snapshot;
    snapshot.bodies = {ocean.CaptureSurface(), lake.CaptureSurface(), river.CaptureSurface(), waterfall.CaptureSurface()};

    WaterSurfaceSample sample;
    ASSERT_FALSE(snapshot.SampleSurface({0.f, 0.f, 0.f}, sample));
    EXPECT_EQ(sample.bodyType, WaterBodyType::RIVER);
    EXPECT_NEAR(sample.surfaceHeight, 4.f, 0.1f);

    ASSERT_FALSE(snapshot.SampleSurface({50.f, 0.f, 0.f}, sample));
    EXPECT_EQ(sample.bodyType, WaterBodyType::LAKE);
    EXPECT_FLOAT_EQ(sample.waterDepth, 15.f);

    ASSERT_FALSE(snapshot.SampleSurface({105.f, 10.f, 5.f}, sample));
    EXPECT_EQ(sample.bodyType, WaterBodyType::WATERFALL);
    EXPECT_NEAR(sample.surfaceHeight, 12.5f, 0.01f);

    ASSERT_FALSE(snapshot.SampleSurface({200.f, 0.f, 0.f}, sample));
    EXPECT_EQ(sample.bodyType, WaterBodyType::OCEAN);

    WaterRenderFrame frame;
    ASSERT_FALSE(snapshot.BuildRenderFrame(nullptr, frame));
    EXPECT_EQ(frame.drawCount, 4u);
    EXPECT_EQ(frame.draws[0].bodyType, WaterBodyType::WATERFALL);
    EXPECT_EQ(frame.draws[1].bodyType, WaterBodyType::RIVER);
    EXPECT_EQ(frame.draws[2].bodyType, WaterBodyType::LAKE);
    EXPECT_EQ(frame.draws[3].bodyType, WaterBodyType::OCEAN);
}

TEST(WaterInterface, BuoyancySwimmingDriftersAndBoundsOperateOnSnapshot)
{
    OceanBodyParams oceanParams;
    oceanParams.procedural.shoreline.enabled = false;
    GerstnerWaveConfig zeroWaves;
    zeroWaves.waveCount = 0;
    OceanWaterBody ocean(Uuid::Create(), oceanParams, std::make_unique<GerstnerWaveSimulator>(zeroWaves),
                         std::make_unique<InfiniteOceanGeometry>());

    WaterSnapshot snapshot;
    snapshot.state.ambientCurrent = {2.f, 0.f};
    snapshot.bodies.push_back(ocean.CaptureSurface());

    WaterSubmersionResult sub;
    ASSERT_FALSE(EvaluateWaterSubmersion(snapshot, {{0.f, -0.5f, 0.f}, 0.5f}, sub));
    EXPECT_TRUE(sub.submerged);
    EXPECT_FLOAT_EQ(sub.submergedRatio, 1.f);

    WaterRigidBodyState body;
    body.position = {0.f, -1.f, 0.f};
    body.mass     = 100.f;
    const std::array<BuoyancyPontoon, 2> pontoons = {{
        {{-1.f, 0.f, 0.f}, 0.5f, 1.f},
        {{1.f, 0.f, 0.f}, 0.5f, 1.f},
    }};
    BuoyancyForceResult force;
    ASSERT_FALSE(EvaluateBuoyancy(snapshot, body, BuoyancySettings{}, pontoons, force));
    EXPECT_EQ(force.submergedPontoons, 2u);
    EXPECT_GT(force.netForce.y, 100.f * 9.81f);

    SwimmingEvaluation swim;
    ASSERT_FALSE(EvaluateSwimming(snapshot, {{0.f, -1.3f, 0.f}, {0.f, -0.2f, 0.f}, {0.f, 0.4f, 0.f}}, SwimmingSettings{}, swim));
    EXPECT_EQ(swim.phase, SwimmingPhase::SURFACE_SWIMMING);

    const std::array<SurfaceDrifterInput, 2> drifterIn = {{
        {{3.f, 0.5f, 1.f}, 1.f, 1.f},
        {{4.f, 10.f, 1.f}, 1.f, 1.f},
    }};
    std::array<SurfaceDrifterState, 2> drifterOut;
    ASSERT_FALSE(EvaluateSurfaceDrifters(snapshot, drifterIn, drifterOut));
    EXPECT_TRUE(drifterOut[0].onWater);
    EXPECT_FALSE(drifterOut[1].onWater);

    WaterRenderBodyDraw badDraw;
    badDraw.bodyType = WaterBodyType::END;
    EXPECT_TRUE(ValidateWaterRenderBodyDraw(badDraw).has_value());

    const std::array<Vector3, 2> badPositions = {{
        {0.f, 0.f, 0.f},
        {std::numeric_limits<float>::quiet_NaN(), 0.f, 0.f},
    }};
    std::array<WaterSurfaceSample, 2> batchOut;
    batchOut[0].surfaceHeight = 77.f;
    EXPECT_TRUE(snapshot.SampleSurfaceBatch(badPositions, batchOut).has_value());
    EXPECT_FLOAT_EQ(batchOut[0].surfaceHeight, 77.f);
}

TEST(WaterInterface, CoreContractsAndEnumEndValidationAreEnforced)
{
    EXPECT_EQ(static_cast<uint32_t>(WaterGeometryType::INFINITE_OCEAN_MESH), 0u);
    EXPECT_EQ(static_cast<uint32_t>(WaterGeometryType::SIMPLE_MESH), 1u);
    EXPECT_EQ(static_cast<uint32_t>(WaterGeometryType::CUSTOM_MESH), 2u);
    EXPECT_EQ(static_cast<uint32_t>(WaterGeometryType::END), 3u);

    const std::array<WaterGeometryType, 3> validGeomTypes = {{
        WaterGeometryType::INFINITE_OCEAN_MESH,
        WaterGeometryType::SIMPLE_MESH,
        WaterGeometryType::CUSTOM_MESH,
    }};
    for (const auto type : validGeomTypes) {
        WaterGeometryRenderDesc desc;
        desc.type = type;
        EXPECT_FALSE(ValidateWaterGeometryRenderDesc(desc).has_value());
    }
    for (const uint32_t raw : {static_cast<uint32_t>(WaterGeometryType::END), 99u}) {
        WaterGeometryRenderDesc desc;
        desc.type = static_cast<WaterGeometryType>(raw);
        EXPECT_TRUE(ValidateWaterGeometryRenderDesc(desc).has_value());
    }

    EXPECT_EQ(static_cast<uint32_t>(WaterDebugView::NONE), 0u);
    EXPECT_EQ(static_cast<uint32_t>(WaterDebugView::WATER_DEPTH), 1u);
    EXPECT_EQ(static_cast<uint32_t>(WaterDebugView::SURFACE_NORMAL), 2u);
    EXPECT_EQ(static_cast<uint32_t>(WaterDebugView::FLOW_VELOCITY), 3u);
    EXPECT_EQ(static_cast<uint32_t>(WaterDebugView::FOAM_MASK), 4u);
    EXPECT_EQ(static_cast<uint32_t>(WaterDebugView::QUADTREE_LOD), 5u);
    EXPECT_EQ(static_cast<uint32_t>(WaterDebugView::WIREFRAME), 6u);
    EXPECT_EQ(static_cast<uint32_t>(WaterDebugView::OCTREE_SPATIAL), 7u);
    EXPECT_EQ(static_cast<uint32_t>(WaterDebugView::WAVE_VELOCITY), 8u);
    EXPECT_EQ(static_cast<uint32_t>(WaterDebugView::WAVE_ENERGY), 9u);
    EXPECT_EQ(static_cast<uint32_t>(WaterDebugView::WAVE_PARTICLES), 10u);
    EXPECT_EQ(static_cast<uint32_t>(WaterDebugView::FFT_CASCADES), 11u);
    EXPECT_EQ(static_cast<uint32_t>(WaterDebugView::ANOMALY_PATCHES), 12u);
    EXPECT_EQ(static_cast<uint32_t>(WaterDebugView::END), 13u);

    const std::array<WaterDebugView, 13> validDebugViews = {{
        WaterDebugView::NONE,
        WaterDebugView::WATER_DEPTH,
        WaterDebugView::SURFACE_NORMAL,
        WaterDebugView::FLOW_VELOCITY,
        WaterDebugView::FOAM_MASK,
        WaterDebugView::QUADTREE_LOD,
        WaterDebugView::WIREFRAME,
        WaterDebugView::OCTREE_SPATIAL,
        WaterDebugView::WAVE_VELOCITY,
        WaterDebugView::WAVE_ENERGY,
        WaterDebugView::WAVE_PARTICLES,
        WaterDebugView::FFT_CASCADES,
        WaterDebugView::ANOMALY_PATCHES,
    }};
    for (const auto view : validDebugViews) {
        WaterShadingSettings shading;
        shading.debugView = view;
        EXPECT_FALSE(ValidateWaterShading(shading).has_value());
        EXPECT_NE(std::string_view(WaterDebugViewLabel(view)), "Unknown");
    }
    EXPECT_EQ(std::string_view(WaterDebugViewLabel(WaterDebugView::END)), "Unknown");
    EXPECT_EQ(ParseWaterDebugViewName("shaded"), WaterDebugView::NONE);
    EXPECT_EQ(ParseWaterDebugViewName("DEPTH"), WaterDebugView::WATER_DEPTH);
    EXPECT_EQ(ParseWaterDebugViewName("wireframe"), WaterDebugView::WIREFRAME);
    EXPECT_EQ(ParseWaterDebugViewName("Octree"), WaterDebugView::OCTREE_SPATIAL);
    EXPECT_EQ(ParseWaterDebugViewName("spatial"), WaterDebugView::OCTREE_SPATIAL);
    EXPECT_EQ(ParseWaterDebugViewName("Velocity"), WaterDebugView::WAVE_VELOCITY);
    EXPECT_EQ(ParseWaterDebugViewName("wave_energy"), WaterDebugView::WAVE_ENERGY);
    EXPECT_EQ(ParseWaterDebugViewName("WaveParticle"), WaterDebugView::WAVE_PARTICLES);
    EXPECT_EQ(ParseWaterDebugViewName("fft_cascades"), WaterDebugView::FFT_CASCADES);
    EXPECT_FALSE(ParseWaterDebugViewName("nonexistent").has_value());

    auto *overrideState = WaterDebugViewOverride::Get();
    overrideState->ClearOverride();
    EXPECT_FALSE(overrideState->GetOverride().has_value());
    overrideState->SetOverride(WaterDebugView::WAVE_ENERGY);
    EXPECT_EQ(overrideState->GetOverride(), WaterDebugView::WAVE_ENERGY);
    overrideState->SetOverride(WaterDebugView::END);
    EXPECT_EQ(overrideState->GetOverride(), WaterDebugView::WAVE_ENERGY);
    overrideState->SetOverride(static_cast<WaterDebugView>(99u));
    EXPECT_EQ(overrideState->GetOverride(), WaterDebugView::WAVE_ENERGY);
    overrideState->SetOverride(std::nullopt);
    EXPECT_FALSE(overrideState->GetOverride().has_value());
    overrideState->SetOverride(WaterDebugView::WIREFRAME);
    EXPECT_EQ(overrideState->GetOverride(), WaterDebugView::WIREFRAME);
    overrideState->ClearOverride();
    EXPECT_FALSE(overrideState->GetOverride().has_value());

    for (const uint32_t raw : {static_cast<uint32_t>(WaterDebugView::END), 42u}) {
        WaterShadingSettings shading;
        shading.debugView = static_cast<WaterDebugView>(raw);
        EXPECT_TRUE(ValidateWaterShading(shading).has_value());
    }

    WaterRenderBodyDraw badDraw;
    badDraw.bodyType = static_cast<WaterBodyType>(99u);
    EXPECT_TRUE(ValidateWaterRenderBodyDraw(badDraw).has_value());

    WaterRenderFrame badFrame;
    badFrame.drawCount = WaterStateLimits::MAX_RENDER_WATER_BODIES + 1u;
    EXPECT_TRUE(ValidateWaterRenderFrame(badFrame).has_value());

    InfiniteOceanMeshSettings oddSubdiv;
    oddSubdiv.patchSubdivisions = 5u;
    EXPECT_TRUE(ValidateInfiniteOceanMeshSettings(oddSubdiv).has_value());
}

TEST(WaterInterface, CustomMeshGeometryDescribesRenderAndGeneratesFallbackPatch)
{
    const Uuid         meshId = Uuid::Create();
    CustomMeshSettings settings;
    settings.meshAsset = meshId;
    settings.fallback  = SimpleMeshSettings{6u, 8u, false};
    CustomMeshGeometry geom(settings);

    EXPECT_EQ(geom.GetType(), WaterGeometryType::CUSTOM_MESH);
    EXPECT_FALSE(geom.Validate().has_value());

    const Vector3 boundsMin{-15.f, 3.f, -25.f};
    const Vector3 boundsMax{25.f, 9.f, 15.f};
    const auto    desc = geom.DescribeRender(boundsMin, boundsMax, 5.5f);
    EXPECT_EQ(desc.type, WaterGeometryType::CUSTOM_MESH);
    EXPECT_EQ(desc.customMeshAsset, meshId);
    EXPECT_EQ(desc.subdivX, 6u);
    EXPECT_EQ(desc.subdivZ, 8u);
    EXPECT_FALSE(desc.doubleSided);
    EXPECT_FLOAT_EQ(desc.elevation, 5.5f);
    EXPECT_FLOAT_EQ(desc.centerOffset.x, 5.f);
    EXPECT_FLOAT_EQ(desc.centerOffset.z, -5.f);
    EXPECT_FLOAT_EQ(desc.extentX, 40.f);
    EXPECT_FLOAT_EQ(desc.extentZ, 40.f);
    EXPECT_FALSE(ValidateWaterGeometryRenderDesc(desc).has_value());

    const auto patch = geom.GeneratePatch({0.f, 10.f, 0.f}, boundsMin, boundsMax);
    ExpectPatchValid(patch);
    EXPECT_EQ(patch.vertices.size(), 7u * 9u);
    EXPECT_EQ(patch.indices.size(), 6u * 8u * 6u);
    EXPECT_FLOAT_EQ(patch.vertices.front().positionAndU.x, boundsMin.x);
    EXPECT_FLOAT_EQ(patch.vertices.front().positionAndU.z, boundsMin.z);
    EXPECT_FLOAT_EQ(patch.vertices.back().positionAndU.x, boundsMax.x);
    EXPECT_FLOAT_EQ(patch.vertices.back().positionAndU.z, boundsMax.z);

    const auto fromDesc = BuildWaterMeshFromRenderDesc(desc, {0.f, 10.f, 0.f});
    EXPECT_EQ(fromDesc.vertices.size(), patch.vertices.size());
    EXPECT_EQ(fromDesc.indices.size(), patch.indices.size());

    CustomMeshGeometry invalidGeom(CustomMeshSettings{meshId, SimpleMeshSettings{0u, 4u, true}});
    EXPECT_TRUE(invalidGeom.Validate().has_value());
}

TEST(WaterInterface, InfiniteOceanQuadtreeBalancesStitchesAndCullsPostBalance)
{
    InfiniteOceanMeshSettings settings;
    settings.worldExtent       = 512.f;
    settings.lodLevels         = 4u;
    settings.patchSubdivisions = 4u;
    settings.lodSplitRatio     = 1.5f;
    settings.followCameraXZ    = false;

    const Vector3 boundsMin{-256.f, 0.f, -256.f};
    const Vector3 boundsMax{256.f, 0.f, 256.f};
    const Vector3 cameraPos{18.f, 6.f, -14.f};

    InfiniteOceanGeometry geom(settings);
    const auto            nodes = geom.BuildQuadtreeNodes(cameraPos, boundsMin, boundsMax);
    ASSERT_GT(nodes.size(), 4u);

    uint32_t minDepth     = 100u;
    uint32_t maxDepth     = 0u;
    bool     foundStitched = false;
    for (size_t i = 0; i < nodes.size(); ++i) {
        minDepth = std::min(minDepth, nodes[i].depth);
        maxDepth = std::max(maxDepth, nodes[i].depth);
        EXPECT_EQ(nodes[i].lodLevel, settings.lodLevels - nodes[i].depth);
        const uint8_t expectedMask = ComputeExpectedStitchMask(nodes, i);
        EXPECT_EQ(nodes[i].edgeStitchMask, expectedMask);
        if (expectedMask != 0u)
            foundStitched = true;
    }
    EXPECT_GT(maxDepth, minDepth);
    EXPECT_TRUE(foundStitched);

    // Finer nodes sit closer to the camera than coarser nodes.
    float maxFinestDist = 0.f;
    float minCoarsestDist = std::numeric_limits<float>::max();
    for (const auto &node : nodes) {
        const float dx = node.centerXZ.x - cameraPos.x;
        const float dz = node.centerXZ.y - cameraPos.z;
        const float d  = std::sqrt(dx * dx + dz * dz);
        if (node.depth == maxDepth)
            maxFinestDist = std::max(maxFinestDist, d);
        if (node.depth == minDepth)
            minCoarsestDist = std::min(minCoarsestDist, d);
    }
    EXPECT_LT(maxFinestDist, minCoarsestDist);

    // Verify camera-following root snapping prevents vertex swimming on sub-grid moves.
    InfiniteOceanMeshSettings snapSettings = settings;
    snapSettings.followCameraXZ            = true;
    InfiniteOceanGeometry snapGeom(snapSettings);
    const auto            snapA = snapGeom.BuildQuadtreeNodes({100.f, 10.f, -50.f}, boundsMin, boundsMax);
    const auto            snapB = snapGeom.BuildQuadtreeNodes({100.01f, 10.f, -50.01f}, boundsMin, boundsMax);
    ASSERT_EQ(snapA.size(), snapB.size());
    for (size_t i = 0; i < snapA.size(); ++i) {
        EXPECT_FLOAT_EQ(snapA[i].centerXZ.x, snapB[i].centerXZ.x);
        EXPECT_FLOAT_EQ(snapA[i].centerXZ.y, snapB[i].centerXZ.y);
    }
    const auto snapFar = snapGeom.BuildQuadtreeNodes({2000.f, 10.f, -1500.f}, boundsMin, boundsMax);
    ASSERT_FALSE(snapFar.empty());
    float meanX = 0.f;
    for (const auto &n : snapFar) {
        meanX += n.centerXZ.x;
    }
    meanX /= static_cast<float>(snapFar.size());
    EXPECT_GT(meanX, 1500.f);

    // Post-balance [0, w] frustum culling keeps exact edgeStitchMask values from balanced tree.
    const Matrix4 halfSpaceProj = MakeOrthogonal(-128.f, 128.f, 64.f, -64.f, 10.f, 200.f);
    const auto    culledNodes   = geom.BuildQuadtreeNodes(cameraPos, boundsMin, boundsMax, &halfSpaceProj, 4.f);
    ASSERT_FALSE(culledNodes.empty());
    EXPECT_LT(culledNodes.size(), nodes.size());
    for (const auto &kept : culledNodes) {
        EXPECT_LE(kept.centerXZ.x - kept.size * 0.5f, 128.f + 1e-3f);
        EXPECT_GE(kept.centerXZ.x + kept.size * 0.5f, -128.f - 1e-3f);
        EXPECT_LE(kept.centerXZ.y - kept.size * 0.5f, -10.f + 1e-3f);
        EXPECT_GE(kept.centerXZ.y + kept.size * 0.5f, -200.f - 1e-3f);
        auto it = std::find_if(nodes.begin(), nodes.end(), [&](const OceanQuadtreeNode &full) {
            return std::abs(full.centerXZ.x - kept.centerXZ.x) < 1e-3f &&
                   std::abs(full.centerXZ.y - kept.centerXZ.y) < 1e-3f && full.depth == kept.depth;
        });
        ASSERT_NE(it, nodes.end());
        EXPECT_EQ(kept.edgeStitchMask, it->edgeStitchMask);
    }

    // Displacement-aware vertical AABB padding keeps nodes whose displaced crest enters the frustum.
    const Matrix4 elevatedProj = MakeOrthogonal(-128.f, 128.f, 40.f, 6.f, 10.f, 200.f);
    EXPECT_TRUE(geom.BuildQuadtreeNodes(cameraPos, boundsMin, boundsMax, &elevatedProj, 1.f).empty());
    EXPECT_FALSE(geom.BuildQuadtreeNodes(cameraPos, boundsMin, boundsMax, &elevatedProj, 12.f).empty());
}

TEST(WaterInterface, InfiniteOceanPatchStitchingEliminatesTJunctions)
{
    InfiniteOceanMeshSettings settings;
    settings.worldExtent       = 512.f;
    settings.lodLevels         = 3u;
    settings.patchSubdivisions = 4u;
    settings.lodSplitRatio     = 1.5f;
    settings.followCameraXZ    = false;

    const Vector3 boundsMin{-256.f, 2.f, -256.f};
    const Vector3 boundsMax{256.f, 2.f, 256.f};
    const Vector3 cameraPos{10.f, 5.f, 10.f};

    InfiniteOceanGeometry geom(settings);
    const auto            nodes = geom.BuildQuadtreeNodes(cameraPos, boundsMin, boundsMax);
    const auto            patch = geom.GeneratePatch(cameraPos, boundsMin, boundsMax);
    ExpectPatchValid(patch);

    const uint32_t stride         = settings.patchSubdivisions + 1u;
    const uint32_t vertsPerNode   = stride * stride;
    EXPECT_EQ(patch.vertices.size(), nodes.size() * vertsPerNode);
    EXPECT_LT(patch.indices.size(), nodes.size() * settings.patchSubdivisions * settings.patchSubdivisions * 6u);

    const auto patchForView = geom.GeneratePatchForView(cameraPos, boundsMin, boundsMax, nullptr, 32.f);
    EXPECT_EQ(patchForView.vertices.size(), patch.vertices.size());
    EXPECT_EQ(patchForView.indices.size(), patch.indices.size());

    // Verify no odd boundary vertices remain referenced on any stitched edge.
    const float eps = 1e-3f;
    for (size_t k = 0; k < nodes.size(); ++k) {
        const auto &node = nodes[k];
        if (node.edgeStitchMask == 0u)
            continue;
        const float half  = node.size * 0.5f;
        const float minX  = node.centerXZ.x - half;
        const float maxX  = node.centerXZ.x + half;
        const float minZ  = node.centerXZ.y - half;
        const float maxZ  = node.centerXZ.y + half;
        const float hCoarse = (node.size / static_cast<float>(settings.patchSubdivisions)) * 2.f;

        const uint32_t vStart = static_cast<uint32_t>(k) * vertsPerNode;
        const uint32_t vEnd   = vStart + vertsPerNode;
        for (const uint32_t idx : patch.indices) {
            if (idx < vStart || idx >= vEnd)
                continue;
            const auto &pos = patch.vertices[idx].positionAndU;
            if ((node.edgeStitchMask & 0x1u) && std::abs(pos.x - minX) < eps) {
                const float step = (pos.z - minZ) / hCoarse;
                EXPECT_NEAR(step, std::round(step), 1e-3f);
            }
            if ((node.edgeStitchMask & 0x2u) && std::abs(pos.x - maxX) < eps) {
                const float step = (pos.z - minZ) / hCoarse;
                EXPECT_NEAR(step, std::round(step), 1e-3f);
            }
            if ((node.edgeStitchMask & 0x4u) && std::abs(pos.z - minZ) < eps) {
                const float step = (pos.x - minX) / hCoarse;
                EXPECT_NEAR(step, std::round(step), 1e-3f);
            }
            if ((node.edgeStitchMask & 0x8u) && std::abs(pos.z - maxZ) < eps) {
                const float step = (pos.x - minX) / hCoarse;
                EXPECT_NEAR(step, std::round(step), 1e-3f);
            }
        }
    }

    auto desc            = geom.DescribeRender(boundsMin, boundsMax, 2.f);
    desc.lodLevels       = settings.lodLevels;
    desc.lodSplitRatio   = settings.lodSplitRatio;
    desc.verticalBoundsPadding = 12.f;
    const Matrix4 proj   = MakeOrthogonal(-128.f, 128.f, 40.f, 6.f, 10.f, 200.f);
    const auto    culled = BuildWaterMeshFromRenderDesc(desc, cameraPos, &proj);
    ExpectPatchValid(culled);
    EXPECT_LT(culled.vertices.size(), patch.vertices.size());
}

TEST(WaterInterface, RiverAndWaterfallPropagateAssetsAndTransformLocalWorldSurfaces)
{
    RiverBodyParams badRiver;
    badRiver.modelMatrix = Matrix4(); // singular zero matrix
    EXPECT_TRUE(ValidateRiverBodyParams(badRiver).has_value());
    badRiver.modelMatrix = Matrix4::Identity();
    badRiver.flowMapStrength = -0.1f;
    EXPECT_TRUE(ValidateRiverBodyParams(badRiver).has_value());

    WaterfallBodyParams badWf;
    badWf.modelMatrix = Matrix4();
    EXPECT_TRUE(ValidateWaterfallBodyParams(badWf).has_value());
    badWf.modelMatrix = Matrix4::Identity();
    badWf.flowUvScale = 0.f;
    EXPECT_TRUE(ValidateWaterfallBodyParams(badWf).has_value());

    // River rotated +90 deg around Y (local +X -> world -Z), scaled (2, 1.5, 2), translated (100, 3, -50).
    Transform riverTrs;
    riverTrs.translation = {100.f, 3.f, -50.f};
    riverTrs.scale       = {2.f, 1.5f, 2.f};
    riverTrs.rotation    = Quaternion(PI * 0.5f, Vector3{0.f, 1.f, 0.f});

    const Uuid riverMeshId = Uuid::Create();
    const Uuid riverFlowId = Uuid::Create();
    RiverBodyParams riverParams;
    riverParams.surfaceElevation = 4.f;
    riverParams.channelDepth     = 6.f;
    riverParams.flowVelocity     = {5.f, 0.f};
    riverParams.flowMapStrength  = 0.75f;
    riverParams.flowUvScale      = 2.5f;
    riverParams.customMeshAsset  = riverMeshId;
    riverParams.flowMapAsset     = riverFlowId;
    riverParams.boundsMin        = {-10.f, -2.f, -3.f};
    riverParams.boundsMax        = {10.f, 2.f, 3.f};
    riverParams.modelMatrix      = riverTrs.ToMatrix();

    RiverWaterBody river(Uuid::Create(), riverParams, std::make_unique<WaveParticleSimulator>(),
                         std::make_unique<CustomMeshGeometry>(CustomMeshSettings{riverMeshId}));
    EXPECT_FALSE(river.Validate().has_value());
    const auto riverSurf = river.CaptureSurface();
    const auto riverDraw = riverSurf->BuildRenderDraw(WaterGlobalState{});

    EXPECT_EQ(riverDraw.customMeshAsset, riverMeshId);
    EXPECT_EQ(riverDraw.flowMapAsset, riverFlowId);
    EXPECT_FLOAT_EQ(riverDraw.flowMapStrength, 0.75f);
    EXPECT_FLOAT_EQ(riverDraw.flowUvScale, 2.5f);
    EXPECT_EQ(riverDraw.gerstner.waveCount, 0u);
    EXPECT_FLOAT_EQ(riverDraw.boundsMin.x, -10.f);
    EXPECT_FLOAT_EQ(riverDraw.boundsMax.x, 10.f);
    ExpectMatrixNear(riverDraw.modelMatrix, riverParams.modelMatrix);

    // Local +X [0..20 world along -Z], local Z [-6..6 world along X].
    EXPECT_TRUE(riverSurf->ContainsXZ({100.f, 0.f, -65.f}));
    EXPECT_FALSE(riverSurf->ContainsXZ({115.f, 0.f, -50.f}));
    EXPECT_FALSE(riverSurf->ContainsXZ({0.f, 0.f, 0.f}));

    WaterSurfaceSample riverSample;
    ASSERT_FALSE(riverSurf->SampleSurface({100.f, 0.f, -65.f}, WaterGlobalState{}, riverSample));
    EXPECT_TRUE(riverSample.insideWaterBody);
    EXPECT_NEAR(riverSample.surfaceHeight, 3.f + 1.5f * 4.f, 0.05f);
    EXPECT_NEAR(riverSample.velocity.x, 0.f, 1e-3f);
    EXPECT_NEAR(riverSample.velocity.z, -10.f, 1e-3f); // scaled by 2 along local X -> world -Z
    EXPECT_NEAR(riverSample.normal.Length(), 1.f, 1e-4f);

    // Waterfall translated to (-40, 2, 30) and rotated -90 deg around Y (local +Z -> world -X).
    Transform wfTrs;
    wfTrs.translation = {-40.f, 2.f, 30.f};
    wfTrs.rotation    = Quaternion(-PI * 0.5f, Vector3{0.f, 1.f, 0.f});
    const Uuid wfMeshId = Uuid::Create();
    const Uuid wfFlowId = Uuid::Create();
    WaterfallBodyParams wfParams;
    wfParams.topElevation    = 12.f;
    wfParams.dropHeight      = 10.f;
    wfParams.flowSpeed       = 8.f;
    wfParams.flowMapStrength = 0.9f;
    wfParams.flowUvScale     = 3.f;
    wfParams.customMeshAsset = wfMeshId;
    wfParams.flowMapAsset    = wfFlowId;
    wfParams.boundsMin       = {-4.f, 0.f, -5.f};
    wfParams.boundsMax       = {4.f, 12.f, 5.f};
    wfParams.modelMatrix     = wfTrs.ToMatrix();

    WaterfallWaterBody wf(Uuid::Create(), wfParams, std::make_unique<WaveParticleSimulator>(),
                          std::make_unique<CustomMeshGeometry>(CustomMeshSettings{wfMeshId}));
    EXPECT_FALSE(wf.Validate().has_value());
    const auto wfSurf = wf.CaptureSurface();
    const auto wfDraw = wfSurf->BuildRenderDraw(WaterGlobalState{});
    EXPECT_EQ(wfDraw.customMeshAsset, wfMeshId);
    EXPECT_EQ(wfDraw.flowMapAsset, wfFlowId);
    EXPECT_FLOAT_EQ(wfDraw.flowMapStrength, 0.9f);
    EXPECT_FLOAT_EQ(wfDraw.flowUvScale, 3.f);
    EXPECT_EQ(wfDraw.gerstner.waveCount, 0u);
    ExpectMatrixNear(wfDraw.modelMatrix, wfParams.modelMatrix);

    EXPECT_TRUE(wfSurf->ContainsXZ({-40.f, 0.f, 30.f}));
    EXPECT_FALSE(wfSurf->ContainsXZ({0.f, 0.f, 0.f}));
    WaterSurfaceSample wfSample;
    ASSERT_FALSE(wfSurf->SampleSurface({-40.f, 0.f, 30.f}, WaterGlobalState{}, wfSample));
    EXPECT_TRUE(wfSample.insideWaterBody);
    EXPECT_NEAR(wfSample.surfaceHeight, 2.f + (12.f - 5.f), 1e-3f);
    EXPECT_NEAR(wfSample.normal.Length(), 1.f, 1e-4f);
    EXPECT_LT(wfSample.velocity.y, -7.5f);

    // Ocean and Lake always keep Identity modelMatrix and non-Gerstner Lake resets gerstner.waveCount = 0.
    OceanWaterBody ocean(Uuid::Create(), OceanBodyParams{}, std::make_unique<GerstnerWaveSimulator>(),
                         std::make_unique<InfiniteOceanGeometry>());
    LakeWaterBody lake(Uuid::Create(), LakeBodyParams{}, std::make_unique<WaveParticleSimulator>(),
                       std::make_unique<SimpleMeshGeometry>());
    ExpectMatrixNear(ocean.CaptureSurface()->BuildRenderDraw(WaterGlobalState{}).modelMatrix, Matrix4::Identity());
    const auto lakeDraw = lake.CaptureSurface()->BuildRenderDraw(WaterGlobalState{});
    ExpectMatrixNear(lakeDraw.modelMatrix, Matrix4::Identity());
    EXPECT_EQ(lakeDraw.gerstner.waveCount, 0u);
}

TEST(WaterInterface, WaveParticleClosedFormAndDeterministicGpuImpulseOrdering)
{
    WaveParticleSimulatorConfig cfg;
    cfg.globalDamping = 0.1f;

    WaveDisturbance d0;
    d0.originXZ        = {0.f, 0.f};
    d0.amplitude       = 0.5f;
    d0.radius          = 5.f;
    d0.dispersionSpeed = 2.f;
    d0.lifetimeSeconds = 5.f;

    WaveParticleSimulator stepped(cfg);
    WaveParticleSimulator jumped(cfg);
    ASSERT_FALSE(stepped.ApplyDisturbance(d0));
    ASSERT_FALSE(jumped.ApplyDisturbance(d0));

    for (int i = 0; i < 15; ++i)
        stepped.Step(0.1, (i + 1) * 0.1);
    jumped.Step(0.0, 1.5);

    WaterWaveSample sStepped;
    WaterWaveSample sJumped;
    ASSERT_FALSE(stepped.CaptureField()->SampleWave({3.f, 0.f}, sStepped));
    ASSERT_FALSE(jumped.CaptureField()->SampleWave({3.f, 0.f}, sJumped));
    EXPECT_NEAR(sStepped.displacement.y, sJumped.displacement.y, 1e-6f);
    EXPECT_NEAR(sStepped.normal.x, sJumped.normal.x, 1e-6f);
    EXPECT_NEAR(sStepped.orbitalVelocity.x, sJumped.orbitalVelocity.x, 1e-6f);

    // Late-arriving event with explicit spawnWavePhaseSeconds matches authoritative age immediately.
    WaveParticleSimulator late(cfg);
    late.Step(0.0, 1.5);
    WaveDisturbance dLate      = d0;
    dLate.spawnWavePhaseSeconds = 0.0;
    ASSERT_FALSE(late.ApplyDisturbance(dLate));
    WaterWaveSample sLate;
    ASSERT_FALSE(late.CaptureField()->SampleWave({3.f, 0.f}, sLate));
    EXPECT_NEAR(sLate.displacement.y, sStepped.displacement.y, 1e-6f);

    // Deterministic GPU impulse ordering regardless of insertion order.
    WaveParticleSimulator orderA(cfg);
    WaveParticleSimulator orderB(cfg);
    std::array<double, 6> spawns = {{0.2, 0.8, 0.4, 1.1, 0.6, 0.9}};
    for (double tSpawn : spawns) {
        WaveDisturbance d      = d0;
        d.originXZ             = {static_cast<float>(tSpawn * 10.0), 0.f};
        d.spawnWavePhaseSeconds = tSpawn;
        ASSERT_FALSE(orderA.ApplyDisturbance(d));
    }
    for (int i = 5; i >= 0; --i) {
        WaveDisturbance d      = d0;
        d.originXZ             = {static_cast<float>(spawns[i] * 10.0), 0.f};
        d.spawnWavePhaseSeconds = spawns[i];
        ASSERT_FALSE(orderB.ApplyDisturbance(d));
    }
    orderA.Step(0.0, 1.5);
    orderB.Step(0.0, 1.5);

    std::array<Vector4, 4> origA{}, ampA{}, origB{}, ampB{};
    uint32_t countA = 0, countB = 0;
    orderA.CaptureField()->ExportGpuImpulses(origA, ampA, countA);
    orderB.CaptureField()->ExportGpuImpulses(origB, ampB, countB);
    ASSERT_EQ(countA, 4u);
    ASSERT_EQ(countB, 4u);
    for (uint32_t i = 0; i < 4u; ++i) {
        EXPECT_NEAR(origA[i].x, origB[i].x, 1e-5f);
        EXPECT_NEAR(origA[i].w, origB[i].w, 1e-5f);
        EXPECT_NEAR(ampA[i].x, ampB[i].x, 1e-5f);
    }
    // Newest spawn (1.1) must sort first.
    EXPECT_NEAR(origA[0].x, 11.0f, 1e-4f);
}

TEST(WaterInterface, SyncableCapabilityPropagatesUpwardFromNonSyncableSimulator)
{
    class NonSyncableField final : public IWaterWaveField {
    public:
        WaterWaveSimulatorKind  GetKind() const override { return WaterWaveSimulatorKind::GERSTNER; }
        WaterWaveSyncCapability GetSyncCapability() const override { return {false, true}; }
        WaterStatus             SampleWave(const Vector2 &, WaterWaveSample &out) const override
        {
            out = {};
            return {};
        }
    };
    class NonSyncableSimulator final : public IWaterWaveSimulator {
    public:
        WaterWaveSimulatorKind  GetKind() const override { return WaterWaveSimulatorKind::GERSTNER; }
        WaterWaveSyncCapability GetSyncCapability() const override { return {false, true}; }
        WaterStatus             Validate() const override { return {}; }
        void                    Step(double, double) override {}
        WaterStatus             ApplyDisturbance(const WaveDisturbance &) override { return {}; }
        void                    Reset() override {}
        std::shared_ptr<const IWaterWaveField> CaptureField() const override { return std::make_shared<NonSyncableField>(); }
        std::unique_ptr<IWaterWaveSimulator>   Clone() const override { return std::make_unique<NonSyncableSimulator>(); }
    };

    auto comp = std::make_unique<CompositeWaveSimulator>();
    comp->AddSimulator(std::make_unique<GerstnerWaveSimulator>());
    comp->AddSimulator(std::make_unique<NonSyncableSimulator>());

    EXPECT_FALSE(comp->IsSyncable());
    EXPECT_TRUE(comp->HasTimeIntegration());
    EXPECT_FALSE(comp->CaptureField()->IsSyncable());
    EXPECT_TRUE(comp->CaptureField()->HasTimeIntegration());

    WaterWaveSimulatorSyncState waveOut;
    const auto                  exportErr = comp->ExportSyncState(waveOut);
    ASSERT_TRUE(exportErr.has_value());
    EXPECT_EQ(exportErr->code, WaterErrorCode::INCOMPATIBLE);

    OceanWaterBody ocean(Uuid::Create(), OceanBodyParams{}, std::move(comp), std::make_unique<InfiniteOceanGeometry>());
    EXPECT_FALSE(ocean.IsSyncable());
    EXPECT_TRUE(ocean.HasTimeIntegration());

    const auto surface = ocean.CaptureSurface();
    EXPECT_FALSE(surface->IsSyncable());
    EXPECT_TRUE(surface->HasTimeIntegration());

    const auto draw = surface->BuildRenderDraw(WaterGlobalState{});
    EXPECT_FALSE(draw.syncable);
    EXPECT_TRUE(draw.hasTimeIntegration);

    WaterBodySyncState bodyOut;
    ASSERT_FALSE(ocean.ExportSyncState(bodyOut));
    EXPECT_FALSE(bodyOut.capability.syncable);
    EXPECT_TRUE(bodyOut.capability.hasTimeIntegration);
    EXPECT_FALSE(bodyOut.wave.has_value());
}

TEST(WaterInterface, ScreenSpaceQuadtreeRefinesSubMeterAndSetsComplementaryNeighborMasks)
{
    InfiniteOceanMeshSettings settings;
    settings.worldExtent       = 2048.f;
    settings.lodLevels         = 13u;
    settings.patchSubdivisions = 32u;
    settings.lodSplitRatio     = 2.2f;
    settings.followCameraXZ    = true;

    OceanScreenSpaceLod ssLod;
    ssLod.projScaleY       = 623.5f; // ~60 deg FOV at 720p
    ssLod.targetEdgePixels = 6.0f;
    ssLod.effectiveSubdiv  = 32u;
    ssLod.minNodeSize      = 0.25f;
    ssLod.maxSplitRatio    = 3.5f;
    ssLod.splitExponent    = 0.76f;

    const Vector3 boundsMin{-1024.f, 0.f, -1024.f};
    const Vector3 boundsMax{1024.f, 0.f, 1024.f};
    const Vector3 cameraPos{0.f, 2.0f, 0.f};

    const auto nodes = InfiniteOceanGeometry(settings).BuildQuadtreeNodes(cameraPos, boundsMin, boundsMax, nullptr, 8.f, &ssLod);
    ASSERT_FALSE(nodes.empty());

    float minSize     = 1e9f;
    float maxSize     = 0.f;
    bool  hasCoarser  = false;
    bool  hasFiner    = false;
    for (const auto &n : nodes) {
        minSize = std::min(minSize, n.size);
        maxSize = std::max(maxSize, n.size);
        if (n.edgeStitchMask != 0u)
            hasCoarser = true;
        if (n.finerNeighborMask != 0u)
            hasFiner = true;
        // Same edge must never simultaneously report both coarser and finer neighbors.
        EXPECT_EQ(n.edgeStitchMask & n.finerNeighborMask, 0u);
    }
    EXPECT_LE(minSize, 0.25f);
    EXPECT_GE(maxSize, 128.f);
    EXPECT_TRUE(hasCoarser);
    EXPECT_TRUE(hasFiner);
}

TEST(WaterInterface, ScreenSpaceQuadtreeWorldLocksVerticesAcrossXzMovementAndHidpi)
{
    InfiniteOceanMeshSettings settings;
    settings.worldExtent       = 2048.f;
    settings.lodLevels         = 12u;
    settings.patchSubdivisions = 32u;
    settings.lodSplitRatio     = 2.2f;
    settings.followCameraXZ    = true;

    OceanScreenSpaceLod ssLod;
    ssLod.projScaleY       = 623.5f;
    ssLod.targetEdgePixels = 6.0f;
    ssLod.effectiveSubdiv  = 32u;
    ssLod.minNodeSize      = 0.5f;
    ssLod.maxSplitRatio    = 4.0f;

    const Vector3 boundsMin{-1024.f, 0.f, -1024.f};
    const Vector3 boundsMax{1024.f, 0.f, 1024.f};
    const InfiniteOceanGeometry geom(settings);

    // Move across the 128 m coarse snap threshold; every leaf <= 128 m stays integer-aligned in world XZ.
    const std::array<float, 6> xPositions = {{0.f, 0.37f, 17.4f, 63.5f, 64.5f, 195.2f}};
    std::vector<OceanQuadtreeNode> nodesA;
    std::vector<OceanQuadtreeNode> nodesB;
    for (size_t i = 0; i < xPositions.size(); ++i) {
        const auto nodes = geom.BuildQuadtreeNodes({xPositions[i], 12.f, 14.3f}, boundsMin, boundsMax, nullptr, 8.f, &ssLod);
        ASSERT_FALSE(nodes.empty());
        for (const auto &n : nodes) {
            if (n.size <= 128.f) {
                const float minX = n.centerXZ.x - n.size * 0.5f;
                const float minZ = n.centerXZ.y - n.size * 0.5f;
                EXPECT_NEAR(minX, std::round(minX / n.size) * n.size, 1e-3f);
                EXPECT_NEAR(minZ, std::round(minZ / n.size) * n.size, 1e-3f);
            }
        }
        if (i == 0u)
            nodesA = nodes;
        else if (i == 1u)
            nodesB = nodes;
    }

    // Sub-meter XZ shift sharing the same snapped root preserves identical coordinates on all unchanged-size leaves.
    uint32_t matched = 0u;
    for (const auto &a : nodesA) {
        for (const auto &b : nodesB) {
            if (a.size == b.size && a.centerXZ.x == b.centerXZ.x && a.centerXZ.y == b.centerXZ.y) {
                ++matched;
                break;
            }
        }
    }
    EXPECT_GT(matched, static_cast<uint32_t>(nodesA.size() * 8u / 10u));

    // Extreme HiDPI projScaleY is capped by maxSplitRatio so BFS never hits node-budget truncation.
    OceanScreenSpaceLod hidpi = ssLod;
    hidpi.projScaleY          = 1800.f;
    const auto hidpiNodes     = geom.BuildQuadtreeNodes({4.f, 16.f, 44.f}, boundsMin, boundsMax, nullptr, 8.f, &hidpi);
    EXPECT_FALSE(hidpiNodes.empty());
    EXPECT_LT(hidpiNodes.size(), 1200u);
}

TEST(WaterInterface, OctreeTopDownCullingRespectsLeafBudgetAndWatertightSeams)
{
    InfiniteOceanMeshSettings settings;
    settings.worldExtent       = 2048.f;
    settings.lodLevels         = 10u;
    settings.patchSubdivisions = 32u;
    settings.lodSplitRatio     = 2.2f;
    settings.followCameraXZ    = true;

    OceanScreenSpaceLod ssLod;
    ssLod.projScaleY       = 623.5f;
    ssLod.targetEdgePixels = 8.0f;
    ssLod.effectiveSubdiv  = 32u;
    ssLod.minNodeSize      = 2.0f;
    ssLod.maxSplitRatio    = 2.8f;
    ssLod.splitExponent    = 0.74f;
    ssLod.maxActiveLeaves  = 512u;

    const Vector3 boundsMin{-1024.f, 0.f, -1024.f};
    const Vector3 boundsMax{1024.f, 0.f, 1024.f};
    const Vector3 cameraPos{0.f, 1.5f, 0.f};

    // Build a forward-looking perspective frustum (clip depth [0, w]).
    const Vector3 target{0.f, 0.f, 60.f};
    Vector3       f = target - cameraPos;
    f.Normalize();
    Vector3 r = Vector3{0.f, 1.f, 0.f}.Cross(f);
    r.Normalize();
    const Vector3 u = f.Cross(r);
    Matrix4       v = Matrix4::Identity();
    v.v[0] = r.x; v.v[1] = u.x; v.v[2]  = f.x;
    v.v[4] = r.y; v.v[5] = u.y; v.v[6]  = f.y;
    v.v[8] = r.z; v.v[9] = u.z; v.v[10] = f.z;
    v.v[12] = -r.Dot(cameraPos); v.v[13] = -u.Dot(cameraPos); v.v[14] = -f.Dot(cameraPos);
    const Matrix4 viewProj = MakePerspectiveReverseZFinite(0.95f, 16.f / 9.f, 0.2f, 2000.f) * v;

    const InfiniteOceanGeometry geom(settings);
    const auto fullNodes   = geom.BuildOctreeNodes(cameraPos, boundsMin, boundsMax, nullptr, 8.f, &ssLod);
    const auto culledNodes = geom.BuildOctreeNodes(cameraPos, boundsMin, boundsMax, &viewProj, 8.f, &ssLod);
    ASSERT_FALSE(fullNodes.empty());
    ASSERT_FALSE(culledNodes.empty());
    EXPECT_LE(fullNodes.size(), ssLod.maxActiveLeaves);
    EXPECT_LE(culledNodes.size(), ssLod.maxActiveLeaves);

    bool foundStitched = false;
    for (const auto &n : culledNodes) {
        EXPECT_TRUE(std::isfinite(n.center.x) && std::isfinite(n.center.y) && std::isfinite(n.center.z));
        EXPECT_GE(n.size, ssLod.minNodeSize - 1e-4f);
        EXPECT_LE(n.boundsMinY, n.boundsMaxY);
        EXPECT_LE(n.octantY, 1u);
        EXPECT_EQ(n.edgeStitchMask & n.finerNeighborMask, 0u);
        if (n.edgeStitchMask != 0u)
            foundStitched = true;
    }
    EXPECT_TRUE(foundStitched);

    const float eps = 1e-3f;
    for (size_t i = 0; i < culledNodes.size(); ++i) {
        const auto   &a        = culledNodes[i];
        const float   halfA    = a.size * 0.5f;
        const int32_t dA       = static_cast<int32_t>(a.depth);
        uint8_t       expected = 0u;
        for (size_t j = 0; j < culledNodes.size(); ++j) {
            if (i == j)
                continue;
            const auto   &b     = culledNodes[j];
            const float   halfB = b.size * 0.5f;
            const int32_t dB    = static_cast<int32_t>(b.depth);
            if (Overlap1D(a.center.z - halfA, a.center.z + halfA, b.center.z - halfB, b.center.z + halfB, eps)) {
                if (std::abs((a.center.x - halfA) - (b.center.x + halfB)) <= eps) {
                    EXPECT_LE(std::abs(dA - dB), 1);
                    if (dB < dA)
                        expected |= 0x1u;
                }
                if (std::abs((a.center.x + halfA) - (b.center.x - halfB)) <= eps) {
                    EXPECT_LE(std::abs(dA - dB), 1);
                    if (dB < dA)
                        expected |= 0x2u;
                }
            }
            if (Overlap1D(a.center.x - halfA, a.center.x + halfA, b.center.x - halfB, b.center.x + halfB, eps)) {
                if (std::abs((a.center.z - halfA) - (b.center.z + halfB)) <= eps) {
                    EXPECT_LE(std::abs(dA - dB), 1);
                    if (dB < dA)
                        expected |= 0x4u;
                }
                if (std::abs((a.center.z + halfA) - (b.center.z - halfB)) <= eps) {
                    EXPECT_LE(std::abs(dA - dB), 1);
                    if (dB < dA)
                        expected |= 0x8u;
                }
            }
        }
        EXPECT_EQ(a.edgeStitchMask & expected, expected);
    }

    // Elevated frustum strictly above wave band culls all octree nodes cleanly.
    const Matrix4 elevatedProj = MakeOrthogonal(-128.f, 128.f, 40.f, 6.f, 10.f, 200.f);
    EXPECT_TRUE(geom.BuildOctreeNodes(cameraPos, boundsMin, boundsMax, &elevatedProj, 1.f, &ssLod).empty());
    const auto upperBandNodes = geom.BuildOctreeNodes(cameraPos, boundsMin, boundsMax, &elevatedProj, 12.f, &ssLod);
    ASSERT_FALSE(upperBandNodes.empty());
    for (const auto &n : upperBandNodes)
        EXPECT_EQ(n.octantY, 1u);
}

TEST(WaterInterface, OctreeIsStrictlyInvariantAcrossCameraPitchAndYawAtFixedPosition)
{
    InfiniteOceanMeshSettings settings;
    settings.worldExtent       = 2048.f;
    settings.lodLevels         = 10u;
    settings.patchSubdivisions = 32u;
    settings.lodSplitRatio     = 2.2f;
    settings.followCameraXZ    = true;

    OceanScreenSpaceLod ssLod;
    ssLod.projScaleY       = 623.5f;
    ssLod.targetEdgePixels = 8.0f;
    ssLod.effectiveSubdiv  = 32u;
    ssLod.minNodeSize      = 2.0f;
    ssLod.maxSplitRatio    = 2.8f;
    ssLod.splitExponent    = 0.74f;
    ssLod.maxActiveLeaves  = 512u;

    const Vector3               boundsMin{-1024.f, 0.f, -1024.f};
    const Vector3               boundsMax{1024.f, 0.f, 1024.f};
    const Vector3               cameraPos{12.f, 4.f, -8.f};
    const InfiniteOceanGeometry geom(settings);

    const float degToRad = 3.14159265359f / 180.f;
    const std::array<std::pair<float, float>, 6> angles = {{
        {0.f, -80.f},
        {0.f, -25.f},
        {0.f, -2.f},
        {45.f, -20.f},
        {135.f, -35.f},
        {-60.f, -60.f},
    }};
    const Matrix4 proj = MakePerspectiveReverseZFinite(0.95f, 16.f / 9.f, 0.2f, 2000.f);

    std::vector<std::vector<OceanOctreeNode>> views;
    views.reserve(angles.size());
    for (const auto &[yawDeg, pitchDeg] : angles) {
        const float yaw   = yawDeg * degToRad;
        const float pitch = pitchDeg * degToRad;
        Vector3     f{std::sin(yaw) * std::cos(pitch), std::sin(pitch), -std::cos(yaw) * std::cos(pitch)};
        f.Normalize();
        Vector3 r = f.Cross(Vector3{0.f, 1.f, 0.f});
        r.Normalize();
        const Vector3 u = r.Cross(f);
        Matrix4       v = Matrix4::Identity();
        v.v[0] = r.x; v.v[1] = u.x; v.v[2]  = -f.x;
        v.v[4] = r.y; v.v[5] = u.y; v.v[6]  = -f.y;
        v.v[8] = r.z; v.v[9] = u.z; v.v[10] = -f.z;
        v.v[12] = -r.Dot(cameraPos); v.v[13] = -u.Dot(cameraPos); v.v[14] = f.Dot(cameraPos);
        const Matrix4 viewProj = proj * v;

        auto nodes = geom.BuildOctreeNodes(cameraPos, boundsMin, boundsMax, &viewProj, 8.f, &ssLod);
        ASSERT_FALSE(nodes.empty());
        EXPECT_LE(nodes.size(), ssLod.maxActiveLeaves);
        for (const auto &n : nodes)
            EXPECT_GE(n.size, ssLod.minNodeSize - 1e-4f);
        views.push_back(std::move(nodes));
    }

    uint32_t totalOverlaps = 0u;
    const float eps        = 1e-3f;
    for (size_t i = 0; i < views.size(); ++i) {
        for (size_t j = i + 1u; j < views.size(); ++j) {
            for (const auto &a : views[i]) {
                const float halfA = a.size * 0.5f;
                for (const auto &b : views[j]) {
                    const float halfB = b.size * 0.5f;
                    if (Overlap1D(a.center.x - halfA, a.center.x + halfA, b.center.x - halfB, b.center.x + halfB, eps) &&
                        Overlap1D(a.center.z - halfA, a.center.z + halfA, b.center.z - halfB, b.center.z + halfB, eps)) {
                        ++totalOverlaps;
                        EXPECT_EQ(a.center.x, b.center.x);
                        EXPECT_EQ(a.center.z, b.center.z);
                        EXPECT_EQ(a.size, b.size);
                        EXPECT_EQ(a.depth, b.depth);
                        EXPECT_EQ(a.edgeStitchMask, b.edgeStitchMask);
                        EXPECT_EQ(a.finerNeighborMask, b.finerNeighborMask);
                    }
                }
            }
        }
    }
    EXPECT_GT(totalOverlaps, 0u);
}

TEST(WaterInterface, BuoyancyDetailedWakeEmitterAndBedHeightProviderContracts)
{
    class StaticBedProvider final : public IWaterBedHeightProvider {
    public:
        bool QueryBedHeight(const Vector3 &pos, float &outBedHeight) const override
        {
            if (pos.x < -10.f)
                return false;
            if (pos.x > 10.f) {
                outBedHeight = 2.f; // dry island above sea level 0
                return true;
            }
            outBedHeight = -0.25f; // shallow 0.25 m bed
            return true;
        }
    };

    OceanBodyParams oceanParams;
    oceanParams.seaLevel                     = 0.f;
    oceanParams.bedElevation                 = -40.f;
    oceanParams.procedural.shoreline.enabled = false;
    GerstnerWaveConfig zeroWaves;
    zeroWaves.waveCount = 0;
    OceanWaterBody ocean(Uuid::Create(), oceanParams, std::make_unique<GerstnerWaveSimulator>(zeroWaves),
                         std::make_unique<InfiniteOceanGeometry>());
    WaterfallBodyParams wfParams;
    wfParams.topElevation = 20.f;
    wfParams.dropHeight   = 10.f;
    wfParams.boundsMin    = {50.f, 0.f, -5.f};
    wfParams.boundsMax    = {60.f, 20.f, 5.f};
    WaterfallWaterBody waterfall(Uuid::Create(), wfParams, std::make_unique<WaveParticleSimulator>(),
                                 std::make_unique<SimpleMeshGeometry>());

    WaterSnapshot snapshot;
    snapshot.bodies            = {ocean.CaptureSurface(), waterfall.CaptureSurface()};
    snapshot.wavePhaseSeconds  = 2.5;
    snapshot.bedHeightProvider = std::make_shared<StaticBedProvider>();

    WaterSurfaceSample s;
    ASSERT_FALSE(snapshot.SampleSurface({0.f, 0.f, 0.f}, s));
    EXPECT_TRUE(s.insideWaterBody);
    EXPECT_NEAR(s.waterDepth, 0.25f, 1e-4f);

    // Dry land protrudes above surface.
    ASSERT_FALSE(snapshot.SampleSurface({15.f, 0.f, 0.f}, s));
    EXPECT_FALSE(s.insideWaterBody);
    EXPECT_FLOAT_EQ(s.waterDepth, 0.f);

    // Missing query falls back to authored depth.
    ASSERT_FALSE(snapshot.SampleSurface({-15.f, 0.f, 0.f}, s));
    EXPECT_TRUE(s.insideWaterBody);
    EXPECT_NEAR(s.waterDepth, 40.f, 1e-3f);

    // Waterfall keeps its authored depth regardless of terrain bed query.
    ASSERT_FALSE(snapshot.SampleSurface({55.f, 10.f, 0.f}, s));
    EXPECT_TRUE(s.insideWaterBody);
    EXPECT_EQ(s.bodyType, WaterBodyType::WATERFALL);
    EXPECT_FLOAT_EQ(s.waterDepth, 0.5f);

    // Shallow bed clamps submersion depth to real water column depth (0.25 m).
    WaterSubmersionResult sub;
    ASSERT_FALSE(EvaluateWaterSubmersion(snapshot, {{0.f, -0.5f, 0.f}, 0.5f}, sub));
    EXPECT_TRUE(sub.submerged);
    EXPECT_NEAR(sub.immersionDepth, 0.25f, 1e-4f);
    EXPECT_NEAR(sub.submergedRatio, 0.25f, 1e-4f);

    // Detailed pontoon forces conserve net force and torque, including under maxAcceleration clamp.
    snapshot.bedHeightProvider.reset();
    WaterRigidBodyState body;
    body.position        = {0.f, -2.f, 0.f};
    body.linearVelocity  = {4.f, -2.f, 0.f};
    body.angularVelocity = {0.f, 0.f, 0.f};
    body.mass            = 100.f;
    const std::array<BuoyancyPontoon, 2> pontoons = {{
        {{-1.f, 0.f, 0.f}, 0.5f, 1.f},
        {{1.f, 0.f, 0.f}, 0.5f, 3.f},
    }};
    std::array<BuoyancyPontoonForce, 1> wrongSize;
    BuoyancyForceResult                 detailed;
    EXPECT_TRUE(EvaluateBuoyancyDetailed(snapshot, body, BuoyancySettings{}, pontoons, detailed, wrongSize).has_value());

    std::array<BuoyancyPontoonForce, 2> pf;
    BuoyancySettings                    clampedSettings;
    clampedSettings.maxAcceleration = 5.f;
    ASSERT_FALSE(EvaluateBuoyancyDetailed(snapshot, body, clampedSettings, pontoons, detailed, pf));
    EXPECT_EQ(detailed.submergedPontoons, 2u);
    const Vector3 sumForce = pf[0].force + pf[1].force;
    EXPECT_NEAR(sumForce.x, detailed.netForce.x, 1e-3f);
    EXPECT_NEAR(sumForce.y, detailed.netForce.y, 1e-3f);
    EXPECT_NEAR(sumForce.z, detailed.netForce.z, 1e-3f);
    EXPECT_LE(detailed.netForce.Length(), clampedSettings.maxAcceleration * body.mass + 1e-2f);

    // Wake disturbance emitter contracts: validation, threshold, splash entry, cooldown, amplitude clamp.
    WaterWakeSettings badWake;
    badWake.emitIntervalSeconds = 0.f;
    WaterWakeEmitterState wakeState;
    WaveDisturbance       dist;
    bool                  emitted = false;
    EXPECT_TRUE(EvaluateWakeDisturbance(snapshot, body, detailed, badWake, 0.1, wakeState, dist, emitted).has_value());

    WaterWakeSettings wakeCfg;
    wakeCfg.minRelativeSpeed    = 1.0f;
    wakeCfg.emitIntervalSeconds = 0.5f;
    wakeCfg.amplitudeScale      = 0.2f;
    wakeCfg.maxAmplitude        = 0.35f;

    WaterRigidBodyState slowBody = body;
    slowBody.linearVelocity      = {0.2f, -0.1f, 0.f};
    ASSERT_FALSE(EvaluateWakeDisturbance(snapshot, slowBody, detailed, wakeCfg, 0.1, wakeState, dist, emitted));
    EXPECT_FALSE(emitted);
    EXPECT_EQ(wakeState.emittedCount, 0u);

    // Splash entry from unsubmerged state fires immediately and clamps to maxAmplitude.
    wakeState.wasSubmerged = false;
    WaterRigidBodyState splashBody = body;
    splashBody.linearVelocity      = {0.f, -10.f, 0.f};
    ASSERT_FALSE(EvaluateWakeDisturbance(snapshot, splashBody, detailed, wakeCfg, 0.1, wakeState, dist, emitted));
    EXPECT_TRUE(emitted);
    EXPECT_EQ(wakeState.emittedCount, 1u);
    EXPECT_FLOAT_EQ(dist.amplitude, 0.35f);
    ASSERT_TRUE(dist.spawnWavePhaseSeconds.has_value());
    EXPECT_DOUBLE_EQ(*dist.spawnWavePhaseSeconds, 2.5);

    // Cooldown suppresses repeated emission while moving.
    ASSERT_FALSE(EvaluateWakeDisturbance(snapshot, body, detailed, wakeCfg, 0.1, wakeState, dist, emitted));
    EXPECT_FALSE(emitted);
    ASSERT_FALSE(EvaluateWakeDisturbance(snapshot, body, detailed, wakeCfg, 0.45, wakeState, dist, emitted));
    EXPECT_TRUE(emitted);
    EXPECT_EQ(wakeState.emittedCount, 2u);
}

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
