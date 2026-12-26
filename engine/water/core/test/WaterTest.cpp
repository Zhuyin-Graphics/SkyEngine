//
// Created on 2026/12/17.
//

#include <atomic>
#include <cmath>
#include <core/math/MathUtil.h>
#include <core/math/Transform.h>
#include <gtest/gtest.h>
#include <limits>
#include <thread>
#include <water/WaterIntegration.h>
#include <water/WaterPhysics.h>
#include <water/WaterSession.h>
#include <water/WaterSync.h>
#include <water/body/LakeWaterBody.h>
#include <water/body/OceanWaterBody.h>
#include <water/body/RiverWaterBody.h>
#include <water/body/WaterfallWaterBody.h>
#include <water/geometry/CustomMeshGeometry.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/geometry/SimpleMeshGeometry.h>
#include <water/wave/CompositeWaveSimulator.h>
#include <water/wave/GerstnerWaveSimulator.h>
#include <water/wave/WaterFftSpectrum.h>
#include <water/wave/WaveParticleSimulator.h>

using namespace sky;
using namespace sky::water;

TEST(Water, InitAndInvalidInputsAreTransactional)
{
    WaterSession session;
    WaterConfig  invalid;
    invalid.stepSeconds = 0.0;
    EXPECT_TRUE(session.Init(invalid, Uuid::Create(), 1).has_value());
    EXPECT_FALSE(session.GetDiagnostics().ready);

    WaterConfig valid;
    const Uuid  world = Uuid::Create();
    ASSERT_FALSE(session.Init(valid, world, 1));
    EXPECT_TRUE(session.Init(valid, world, 2).has_value());

    const auto snap = session.AcquireSnapshot();
    ASSERT_NE(snap, nullptr);
    EXPECT_EQ(snap->stamp.world, world);
    EXPECT_EQ(snap->stamp.generation, 1u);
}

TEST(Water, FixedStepDebtAndSmoothTransitionInterruptionWorkCorrectly)
{
    WaterSession session;
    WaterConfig  config;
    config.stepSeconds              = 0.1;
    config.maxSteps                 = 2;
    config.initial.waterLevelOffset = 0.f;
    ASSERT_FALSE(session.Init(config, Uuid::Create(), 1));

    WaterCommand transition;
    transition.type                    = WaterCommandType::TRANSITION;
    transition.value                   = 1.0;
    transition.target.waterLevelOffset = 10.f;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(session.Enqueue(transition)));

    ASSERT_FALSE(session.Advance(0.55));
    EXPECT_EQ(session.AcquireSnapshot()->stamp.tick, 2u);
    EXPECT_NEAR(session.GetDiagnostics().timeDebt, 0.35, 1e-6);

    const auto oldSnap = session.AcquireSnapshot();
    ASSERT_FALSE(session.Advance(0.35));
    EXPECT_EQ(session.AcquireSnapshot()->stamp.tick, 4u);
    EXPECT_NEAR(oldSnap->state.waterLevelOffset, 1.04f, 0.01f);

    WaterCommand interrupt;
    interrupt.type                    = WaterCommandType::TRANSITION;
    interrupt.value                   = 1.0;
    interrupt.target.waterLevelOffset = 0.f;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(session.Enqueue(interrupt)));
    ASSERT_FALSE(session.Advance(0.0, false));
    EXPECT_NEAR(session.AcquireSnapshot()->state.waterLevelOffset, 3.52f, 1e-4f);
    ASSERT_FALSE(session.Advance(0.0));
    EXPECT_NEAR(session.AcquireSnapshot()->state.waterLevelOffset, 3.15392f, 1e-4f);
}

TEST(Water, WaveClockSyncMatchesClientAndServerGerstnerSurfaces)
{
    WaterSession server;
    WaterSession client;
    WaterConfig  cfg;
    cfg.stepSeconds = 0.1;
    ASSERT_FALSE(server.Init(cfg, Uuid::Create(), 1));
    ASSERT_FALSE(client.Init(cfg, Uuid::Create(), 1));

    ASSERT_FALSE(server.Advance(0.4));
    ASSERT_FALSE(client.Advance(0.1));

    WaterCommand syncCmd;
    syncCmd.type                    = WaterCommandType::SYNC_WAVE_CLOCK;
    syncCmd.sync.serverWaveSeconds  = server.AcquireSnapshot()->wavePhaseSeconds;
    syncCmd.sync.phaseOffsetSeconds = 0.0;
    syncCmd.sync.authorityTick      = server.AcquireSnapshot()->stamp.tick;
    syncCmd.sync.synchronized       = true;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(client.Enqueue(syncCmd)));

    ASSERT_FALSE(server.Advance(0.2));
    ASSERT_FALSE(client.Advance(0.2));

    WaterSurfaceSample serverSample;
    WaterSurfaceSample clientSample;
    ASSERT_FALSE(server.AcquireSnapshot()->SampleSurface({12.f, 0.f, -5.f}, serverSample));
    ASSERT_FALSE(client.AcquireSnapshot()->SampleSurface({12.f, 0.f, -5.f}, clientSample));
    EXPECT_NEAR(serverSample.surfaceHeight, clientSample.surfaceHeight, 1e-4f);
    EXPECT_NEAR(serverSample.normal.y, clientSample.normal.y, 1e-4f);
}

TEST(Water, SessionRoutesDisturbanceToBodySimulatorAndPreservesStateAcrossSync)
{
    WaterSession session;
    WaterConfig  cfg;
    cfg.stepSeconds        = 0.25;
    cfg.maxSteps           = 8;
    cfg.enableDefaultOcean = false;
    ASSERT_FALSE(session.Init(cfg, Uuid::Create(), 1));

    const Uuid     lakeId = Uuid::Create();
    LakeBodyParams lakeParams;
    lakeParams.surfaceElevation    = 0.f;
    lakeParams.windRippleAmplitude = 0.f;
    lakeParams.boundsMin           = {-20.f, -5.f, -20.f};
    lakeParams.boundsMax           = {20.f, 5.f, 20.f};

    std::array<SyncedWaterBodyInput, 1> synced = {{
        {lakeId, 1,
         std::make_unique<LakeWaterBody>(lakeId, lakeParams, std::make_unique<WaveParticleSimulator>(),
                                         std::make_unique<SimpleMeshGeometry>())},
    }};
    session.SyncBodies(synced);

    WaterCommand disturb;
    disturb.type                        = WaterCommandType::APPLY_WAVE_DISTURBANCE;
    disturb.targetBodyId                = lakeId;
    disturb.disturbance.originXZ        = {0.f, 0.f};
    disturb.disturbance.amplitude       = 0.5f;
    disturb.disturbance.radius          = 3.f;
    disturb.disturbance.dispersionSpeed = 2.f;
    disturb.disturbance.lifetimeSeconds = 1.f;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(session.Enqueue(disturb)));

    ASSERT_FALSE(session.Advance(0.5));
    WaterSurfaceSample sample;
    ASSERT_FALSE(session.AcquireSnapshot()->SampleSurface({1.f, 0.f, 0.f}, sample));
    EXPECT_GT(sample.surfaceHeight, 0.1f);

    // Resync with same (id, revision) must preserve live WaveParticleSimulator state.
    std::array<SyncedWaterBodyInput, 1> resync = {{
        {lakeId, 1,
         std::make_unique<LakeWaterBody>(lakeId, lakeParams, std::make_unique<WaveParticleSimulator>(),
                                         std::make_unique<SimpleMeshGeometry>())},
    }};
    session.SyncBodies(resync);
    ASSERT_FALSE(session.Advance(0.25));
    ASSERT_FALSE(session.AcquireSnapshot()->SampleSurface({1.5f, 0.f, 0.f}, sample));
    EXPECT_GT(sample.surfaceHeight, 0.05f);

    ASSERT_FALSE(session.Advance(1.0));
    ASSERT_FALSE(session.AcquireSnapshot()->SampleSurface({1.5f, 0.f, 0.f}, sample));
    EXPECT_NEAR(sample.surfaceHeight, 0.f, 1e-4f);

    const auto drained = session.DrainCompletions();
    EXPECT_EQ(drained.size(), 1u);

    WaterCheckpoint checkpoint;
    ASSERT_FALSE(session.Save(checkpoint));

    WaterSession restored;
    ASSERT_FALSE(restored.Init(cfg, Uuid::Create(), 5));
    ASSERT_FALSE(restored.Restore(checkpoint));
    EXPECT_DOUBLE_EQ(restored.AcquireSnapshot()->simulationSeconds, session.AcquireSnapshot()->simulationSeconds);
    EXPECT_EQ(restored.AcquireSnapshot()->stamp.generation, 5u);
}

TEST(Water, ShutdownCancelsPendingAndSnapshotsRemainThreadSafe)
{
    WaterSession session;
    WaterConfig  cfg;
    cfg.commandCapacity = 2;
    ASSERT_FALSE(session.Init(cfg, Uuid::Create(), 1));

    WaterCommand cmd;
    cmd.type = WaterCommandType::PAUSE;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(session.Enqueue(cmd)));
    ASSERT_TRUE(std::holds_alternative<uint64_t>(session.Enqueue(cmd)));
    EXPECT_TRUE(std::holds_alternative<WaterError>(session.Enqueue(cmd)));

    std::atomic<bool> stopReader{false};
    std::thread       reader([&] {
        while (!stopReader.load()) {
            const auto snap = session.AcquireSnapshot();
            if (snap) {
                WaterSurfaceSample sample;
                snap->SampleSurface({0.f, 0.f, 0.f}, sample);
            }
        }
    });

    session.Stop();
    stopReader.store(true);
    reader.join();

    EXPECT_TRUE(session.AcquireSnapshot()->stopped);
    const auto completions = session.DrainCompletions();
    ASSERT_EQ(completions.size(), 2u);
    EXPECT_EQ(completions[0].outcome, WaterCommandOutcome::CANCELLED);
    EXPECT_TRUE(std::holds_alternative<WaterError>(session.Enqueue(cmd)));
}

TEST(Water, WaveSimulatorsOperateIndependentlyAndComposeThroughSession)
{
    // Standalone GerstnerWaveSimulator.
    GerstnerWaveConfig gCfg;
    gCfg.waveCount = 2u;
    GerstnerWaveSimulator gerstner(gCfg);
    gerstner.Step(0.1, 0.75);
    const auto gField = gerstner.CaptureField();
    ASSERT_NE(gField, nullptr);
    GerstnerWaveConfig extracted;
    EXPECT_TRUE(gField->ExtractGerstnerConfig(extracted));
    EXPECT_EQ(extracted.waveCount, 2u);
    WaterWaveSample gSample;
    ASSERT_FALSE(gField->SampleWave({4.f, -2.f}, gSample));

    // Standalone WaveParticleSimulator with GPU impulse export and lifetime pruning.
    WaveParticleSimulatorConfig wpCfg;
    wpCfg.globalDamping = 0.1f;
    WaveParticleSimulator wp(wpCfg);
    for (uint32_t i = 0; i < 6u; ++i) {
        WaveDisturbance d;
        d.originXZ        = {static_cast<float>(i), 0.f};
        d.amplitude       = 0.2f * static_cast<float>(i + 1u);
        d.radius          = 3.f;
        d.dispersionSpeed = 2.f;
        d.lifetimeSeconds = 1.f;
        ASSERT_FALSE(wp.ApplyDisturbance(d));
    }
    EXPECT_EQ(wp.GetActiveParticleCount(), 6u);
    wp.Step(0.25, 0.25);
    std::array<Vector4, WaterStateLimits::MAX_GPU_WAVE_IMPULSES> origins{};
    std::array<Vector4, WaterStateLimits::MAX_GPU_WAVE_IMPULSES> amps{};
    uint32_t                                                    gpuCount = 0;
    wp.CaptureField()->ExportGpuImpulses(origins, amps, gpuCount);
    EXPECT_EQ(gpuCount, WaterStateLimits::MAX_GPU_WAVE_IMPULSES);
    wp.Step(1.0, 1.25);
    EXPECT_EQ(wp.GetActiveParticleCount(), 0u);

    // WaterSession operates decoupled from WaveParticleSimulator and routes disturbances polymorphically.
    WaterSession session;
    WaterConfig  cfg;
    cfg.stepSeconds        = 0.1;
    cfg.enableDefaultOcean = false;
    ASSERT_FALSE(session.Init(cfg, Uuid::Create(), 1));

    auto composite = std::make_unique<CompositeWaveSimulator>();
    composite->AddSimulator(std::make_unique<GerstnerWaveSimulator>(gCfg));
    composite->AddSimulator(std::make_unique<WaveParticleSimulator>());

    const Uuid      oceanId = Uuid::Create();
    OceanBodyParams oceanParams;
    oceanParams.procedural.shoreline.enabled = false;
    std::array<SyncedWaterBodyInput, 1> synced = {{
        {oceanId, 1u,
         std::make_unique<OceanWaterBody>(oceanId, oceanParams, std::move(composite),
                                          std::make_unique<InfiniteOceanGeometry>())},
    }};
    session.SyncBodies(synced);

    WaterCommand disturb;
    disturb.type                        = WaterCommandType::APPLY_WAVE_DISTURBANCE;
    disturb.targetBodyId                = oceanId;
    disturb.disturbance.originXZ        = {0.f, 0.f};
    disturb.disturbance.amplitude       = 0.6f;
    disturb.disturbance.radius          = 4.f;
    disturb.disturbance.dispersionSpeed = 2.f;
    disturb.disturbance.lifetimeSeconds = 2.f;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(session.Enqueue(disturb)));

    ASSERT_FALSE(session.Advance(0.2));
    WaterRenderFrame frame;
    ASSERT_FALSE(session.AcquireSnapshot()->BuildRenderFrame(nullptr, frame));
    ASSERT_EQ(frame.drawCount, 1u);
    EXPECT_EQ(frame.draws[0].gerstner.waveCount, 2u);
    EXPECT_EQ(frame.draws[0].gpuImpulseCount, 1u);
}

TEST(Water, AllBodyTypesSimulateThroughSessionAndBuildValidRenderFrame)
{
    WaterSession session;
    WaterConfig  cfg;
    cfg.stepSeconds        = 0.1;
    cfg.enableDefaultOcean = false;
    ASSERT_FALSE(session.Init(cfg, Uuid::Create(), 1));

    const Uuid oceanId     = Uuid::Create();
    const Uuid lakeId      = Uuid::Create();
    const Uuid riverId     = Uuid::Create();
    const Uuid waterfallId = Uuid::Create();
    const Uuid riverMeshId = Uuid::Create();
    const Uuid riverFlowId = Uuid::Create();
    const Uuid wfMeshId    = Uuid::Create();
    const Uuid wfFlowId    = Uuid::Create();

    OceanBodyParams oceanParams;
    oceanParams.seaLevel                     = 0.f;
    oceanParams.procedural.shoreline.enabled = false;
    GerstnerWaveConfig oceanWaves;
    oceanWaves.waveCount = 2u;

    LakeBodyParams lakeParams;
    lakeParams.surfaceElevation = 8.f;
    lakeParams.depth            = 14.f;
    lakeParams.boundsMin        = {40.f, -5.f, -15.f};
    lakeParams.boundsMax        = {70.f, 5.f, 15.f};

    Transform riverTrs;
    riverTrs.translation = {120.f, 2.f, 0.f};
    riverTrs.rotation    = Quaternion(PI * 0.5f, Vector3{0.f, 1.f, 0.f});
    RiverBodyParams riverParams;
    riverParams.surfaceElevation = 3.f;
    riverParams.flowVelocity     = {4.f, 0.f};
    riverParams.flowMapStrength  = 0.8f;
    riverParams.flowUvScale      = 2.f;
    riverParams.customMeshAsset  = riverMeshId;
    riverParams.flowMapAsset     = riverFlowId;
    riverParams.boundsMin        = {-10.f, -3.f, -4.f};
    riverParams.boundsMax        = {10.f, 3.f, 4.f};
    riverParams.modelMatrix      = riverTrs.ToMatrix();

    Transform wfTrs;
    wfTrs.translation = {-80.f, 1.f, 20.f};
    WaterfallBodyParams wfParams;
    wfParams.topElevation    = 16.f;
    wfParams.dropHeight      = 12.f;
    wfParams.flowSpeed       = 10.f;
    wfParams.flowMapStrength = 0.65f;
    wfParams.flowUvScale     = 1.5f;
    wfParams.customMeshAsset = wfMeshId;
    wfParams.flowMapAsset    = wfFlowId;
    wfParams.boundsMin       = {-4.f, 0.f, -5.f};
    wfParams.boundsMax       = {4.f, 16.f, 5.f};
    wfParams.modelMatrix     = wfTrs.ToMatrix();

    std::array<SyncedWaterBodyInput, 4> bodies = {{
        {oceanId, 1u,
         std::make_unique<OceanWaterBody>(oceanId, oceanParams, std::make_unique<GerstnerWaveSimulator>(oceanWaves),
                                          std::make_unique<InfiniteOceanGeometry>())},
        {lakeId, 1u,
         std::make_unique<LakeWaterBody>(lakeId, lakeParams, std::make_unique<WaveParticleSimulator>(),
                                         std::make_unique<SimpleMeshGeometry>())},
        {riverId, 1u,
         std::make_unique<RiverWaterBody>(riverId, riverParams, std::make_unique<WaveParticleSimulator>(),
                                          std::make_unique<CustomMeshGeometry>(CustomMeshSettings{riverMeshId}))},
        {waterfallId, 1u,
         std::make_unique<WaterfallWaterBody>(waterfallId, wfParams, std::make_unique<WaveParticleSimulator>(),
                                              std::make_unique<CustomMeshGeometry>(CustomMeshSettings{wfMeshId}))},
    }};
    session.SyncBodies(bodies);
    session.SetExternalWind(Vector3{3.f, 0.f, -1.f});
    ASSERT_FALSE(session.Advance(0.3));

    const auto snap = session.AcquireSnapshot();
    ASSERT_NE(snap, nullptr);
    EXPECT_EQ(snap->bodies.size(), 4u);

    WaterSurfaceSample s;
    ASSERT_FALSE(snap->SampleSurface({-80.f, 0.f, 20.f}, s));
    EXPECT_EQ(s.bodyType, WaterBodyType::WATERFALL);
    EXPECT_NEAR(s.surfaceHeight, 11.f, 0.1f);

    ASSERT_FALSE(snap->SampleSurface({120.f, 0.f, -5.f}, s));
    EXPECT_EQ(s.bodyType, WaterBodyType::RIVER);
    EXPECT_NEAR(s.surfaceHeight, 5.f, 0.1f);
    EXPECT_LT(s.velocity.z, -3.5f);

    ASSERT_FALSE(snap->SampleSurface({55.f, 0.f, 0.f}, s));
    EXPECT_EQ(s.bodyType, WaterBodyType::LAKE);
    EXPECT_FLOAT_EQ(s.waterDepth, 14.f);

    ASSERT_FALSE(snap->SampleSurface({300.f, 0.f, 300.f}, s));
    EXPECT_EQ(s.bodyType, WaterBodyType::OCEAN);

    WaterRenderFrame frame;
    const Vector3    extWind{5.f, 0.f, 0.f};
    ASSERT_FALSE(snap->BuildRenderFrame(&extWind, frame));
    EXPECT_FALSE(ValidateWaterRenderFrame(frame).has_value());
    ASSERT_EQ(frame.drawCount, 4u);
    EXPECT_EQ(frame.draws[0].bodyType, WaterBodyType::WATERFALL);
    EXPECT_EQ(frame.draws[1].bodyType, WaterBodyType::RIVER);
    EXPECT_EQ(frame.draws[2].bodyType, WaterBodyType::LAKE);
    EXPECT_EQ(frame.draws[3].bodyType, WaterBodyType::OCEAN);

    EXPECT_EQ(frame.draws[0].customMeshAsset, wfMeshId);
    EXPECT_EQ(frame.draws[0].flowMapAsset, wfFlowId);
    EXPECT_EQ(frame.draws[0].gerstner.waveCount, 0u);
    EXPECT_EQ(frame.draws[1].customMeshAsset, riverMeshId);
    EXPECT_EQ(frame.draws[1].flowMapAsset, riverFlowId);
    EXPECT_EQ(frame.draws[1].gerstner.waveCount, 0u);
    EXPECT_EQ(frame.draws[2].gerstner.waveCount, 0u);
    EXPECT_EQ(frame.draws[3].gerstner.waveCount, 2u);
    EXPECT_FLOAT_EQ(frame.wind.x, 5.f);

    // Changing revision replaces the body parameters in the next snapshot while keeping old snapshot immutable.
    RiverBodyParams updatedRiver = riverParams;
    updatedRiver.surfaceElevation = 9.f;
    std::array<SyncedWaterBodyInput, 1> updatedSync = {{
        {riverId, 2u,
         std::make_unique<RiverWaterBody>(riverId, updatedRiver, std::make_unique<WaveParticleSimulator>(),
                                          std::make_unique<CustomMeshGeometry>(CustomMeshSettings{riverMeshId}))},
    }};
    session.SyncBodies(updatedSync);
    ASSERT_FALSE(session.Advance(0.1));
    const auto nextSnap = session.AcquireSnapshot();
    ASSERT_FALSE(nextSnap->SampleSurface({120.f, 0.f, -5.f}, s));
    EXPECT_NEAR(s.surfaceHeight, 11.f, 0.1f);
    // Old snapshot remains unchanged.
    EXPECT_EQ(snap->bodies.size(), 4u);
    ASSERT_FALSE(snap->SampleSurface({120.f, 0.f, -5.f}, s));
    EXPECT_NEAR(s.surfaceHeight, 5.f, 0.1f);
}

TEST(Water, CheckpointSaveRestoreAndSnapshotConsistencyAreTransactional)
{
    WaterSession session;
    WaterConfig  cfg;
    cfg.stepSeconds              = 0.1;
    cfg.timeScale                = 1.5;
    cfg.initial.waterLevelOffset = 1.f;
    ASSERT_FALSE(session.Init(cfg, Uuid::Create(), 2));

    WaterCommand transition;
    transition.type                    = WaterCommandType::TRANSITION;
    transition.value                   = 2.0;
    transition.target.waterLevelOffset = 5.f;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(session.Enqueue(transition)));
    ASSERT_FALSE(session.Advance(0.4));
    ASSERT_EQ(session.DrainCompletions().size(), 1u);

    WaterCheckpoint cp;
    ASSERT_FALSE(session.Save(cp));
    EXPECT_FALSE(ValidateWaterCheckpoint(cp).has_value());

    const auto origSnap = session.AcquireSnapshot();
    const auto evalState = EvaluateWater(cp);
    EXPECT_NEAR(evalState.waterLevelOffset, origSnap->state.waterLevelOffset, 1e-5f);
    EXPECT_NEAR(ComputeWavePhaseSeconds(cp), origSnap->wavePhaseSeconds, 1e-9);

    WaterSession restored;
    ASSERT_FALSE(restored.Init(cfg, Uuid::Create(), 9));
    ASSERT_FALSE(restored.Restore(cp));
    const auto restoredSnap = restored.AcquireSnapshot();
    EXPECT_DOUBLE_EQ(restoredSnap->simulationSeconds, origSnap->simulationSeconds);
    EXPECT_DOUBLE_EQ(restoredSnap->wavePhaseSeconds, origSnap->wavePhaseSeconds);
    EXPECT_EQ(restoredSnap->stamp.tick, origSnap->stamp.tick);
    EXPECT_NEAR(restoredSnap->state.waterLevelOffset, origSnap->state.waterLevelOffset, 1e-5f);

    // Invalid checkpoint must fail without mutating active session state.
    WaterCheckpoint badCp = cp;
    badCp.config.stepSeconds = 0.0;
    EXPECT_TRUE(restored.Restore(badCp).has_value());
    EXPECT_DOUBLE_EQ(restored.AcquireSnapshot()->simulationSeconds, origSnap->simulationSeconds);
}

TEST(Water, SessionExportAndApplySyncStateReconstructsMultiBodySurfaceIdentically)
{
    const Uuid worldId = Uuid::Create();
    const Uuid oceanId = Uuid::Create();
    const Uuid lakeId  = Uuid::Create();

    WaterConfig serverCfg;
    serverCfg.stepSeconds        = 0.1;
    serverCfg.maxSteps           = 16;
    serverCfg.enableDefaultOcean = false;

    WaterSession server;
    ASSERT_FALSE(server.Init(serverCfg, worldId, 1));

    GerstnerWaveConfig serverGerstner;
    serverGerstner.waveCount = 2;
    serverGerstner.waves[0]  = {36.f, 0.72f, 0.42f, 0.35f, 1.05f, 0.4f};
    serverGerstner.waves[1]  = {15.f, 0.28f, 0.32f, -0.9f, 1.2f, 1.2f};

    auto serverOceanSim = std::make_unique<CompositeWaveSimulator>();
    serverOceanSim->AddSimulator(std::make_unique<GerstnerWaveSimulator>(serverGerstner));
    serverOceanSim->AddSimulator(std::make_unique<WaveParticleSimulator>());

    OceanBodyParams oceanParams;
    oceanParams.seaLevel = 0.f;
    LakeBodyParams lakeParams;
    lakeParams.surfaceElevation    = 2.f;
    lakeParams.windRippleAmplitude = 0.03f;
    lakeParams.boundsMin           = {-30.f, -5.f, -30.f};
    lakeParams.boundsMax           = {30.f, 5.f, 30.f};

    std::array<SyncedWaterBodyInput, 2> serverBodies = {{
        {oceanId, 1,
         std::make_unique<OceanWaterBody>(oceanId, oceanParams, std::move(serverOceanSim), std::make_unique<InfiniteOceanGeometry>())},
        {lakeId, 1,
         std::make_unique<LakeWaterBody>(lakeId, lakeParams, std::make_unique<WaveParticleSimulator>(),
                                         std::make_unique<SimpleMeshGeometry>())},
    }};
    server.SyncBodies(serverBodies);
    server.SetExternalWind(Vector3{6.f, 0.f, -2.5f});

    WaterCommand transition;
    transition.type                    = WaterCommandType::TRANSITION;
    transition.value                   = 2.0;
    transition.target.waterLevelOffset = 1.6f;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(server.Enqueue(transition)));
    ASSERT_FALSE(server.Advance(0.5));

    WaterCommand dOcean;
    dOcean.type                        = WaterCommandType::APPLY_WAVE_DISTURBANCE;
    dOcean.targetBodyId                = oceanId;
    dOcean.disturbance.originXZ        = {100.f, 20.f};
    dOcean.disturbance.amplitude       = 0.8f;
    dOcean.disturbance.radius          = 6.f;
    dOcean.disturbance.dispersionSpeed = 3.f;
    dOcean.disturbance.lifetimeSeconds = 5.f;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(server.Enqueue(dOcean)));

    WaterCommand dLake;
    dLake.type                        = WaterCommandType::APPLY_WAVE_DISTURBANCE;
    dLake.targetBodyId                = lakeId;
    dLake.disturbance.originXZ        = {1.f, -1.f};
    dLake.disturbance.amplitude       = 0.45f;
    dLake.disturbance.radius          = 4.f;
    dLake.disturbance.dispersionSpeed = 2.f;
    dLake.disturbance.lifetimeSeconds = 4.f;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(server.Enqueue(dLake)));
    ASSERT_FALSE(server.Advance(0.6));

    WaterSessionSyncState syncState;
    ASSERT_FALSE(server.ExportSyncState(syncState));
    EXPECT_TRUE(syncState.capability.syncable);
    EXPECT_FALSE(syncState.capability.hasTimeIntegration);

    // Fresh client with different Gerstner config and zero particles reconstructs identically.
    WaterSession client;
    ASSERT_FALSE(client.Init(serverCfg, worldId, 2));
    auto clientOceanSim = std::make_unique<CompositeWaveSimulator>();
    GerstnerWaveConfig defaultGerstner;
    defaultGerstner.waveCount = 1;
    defaultGerstner.waves[0]  = {10.f, 0.1f, 0.2f, 0.f, 1.f, 0.f};
    clientOceanSim->AddSimulator(std::make_unique<GerstnerWaveSimulator>(defaultGerstner));
    clientOceanSim->AddSimulator(std::make_unique<WaveParticleSimulator>());

    std::array<SyncedWaterBodyInput, 2> clientBodies = {{
        {oceanId, 1,
         std::make_unique<OceanWaterBody>(oceanId, oceanParams, std::move(clientOceanSim), std::make_unique<InfiniteOceanGeometry>())},
        {lakeId, 1,
         std::make_unique<LakeWaterBody>(lakeId, lakeParams, std::make_unique<WaveParticleSimulator>(),
                                         std::make_unique<SimpleMeshGeometry>())},
    }};
    client.SyncBodies(clientBodies);
    ASSERT_FALSE(client.ApplySyncState(syncState));

    const Vector3 pOcean{102.f, 0.f, 20.f};
    const Vector3 pLake{2.f, 0.f, -1.f};
    WaterSurfaceSample srvO, cliO, srvL, cliL;
    ASSERT_FALSE(server.AcquireSnapshot()->SampleSurface(pOcean, srvO));
    ASSERT_FALSE(client.AcquireSnapshot()->SampleSurface(pOcean, cliO));
    ASSERT_FALSE(server.AcquireSnapshot()->SampleSurface(pLake, srvL));
    ASSERT_FALSE(client.AcquireSnapshot()->SampleSurface(pLake, cliL));
    EXPECT_NEAR(srvO.surfaceHeight, cliO.surfaceHeight, 1e-4f);
    EXPECT_NEAR(srvO.normal.x, cliO.normal.x, 1e-4f);
    EXPECT_NEAR(srvL.surfaceHeight, cliL.surfaceHeight, 1e-4f);
    EXPECT_NEAR(srvL.normal.z, cliL.normal.z, 1e-4f);

    // Advance with different dt chunking (6 x 0.1 vs 2 x 0.3) and confirm zero drift.
    for (int i = 0; i < 6; ++i)
        ASSERT_FALSE(server.Advance(0.1));
    ASSERT_FALSE(client.Advance(0.3));
    ASSERT_FALSE(client.Advance(0.3));

    ASSERT_FALSE(server.AcquireSnapshot()->SampleSurface(pOcean, srvO));
    ASSERT_FALSE(client.AcquireSnapshot()->SampleSurface(pOcean, cliO));
    ASSERT_FALSE(server.AcquireSnapshot()->SampleSurface(pLake, srvL));
    ASSERT_FALSE(client.AcquireSnapshot()->SampleSurface(pLake, cliL));
    EXPECT_NEAR(srvO.surfaceHeight, cliO.surfaceHeight, 1e-4f);
    EXPECT_NEAR(srvL.surfaceHeight, cliL.surfaceHeight, 1e-4f);
}

TEST(Water, SessionSyncPropagatesNonSyncableFlagAndPreservesTransactionality)
{
    class LocalHistoryField final : public IWaterWaveField {
    public:
        WaterWaveSimulatorKind  GetKind() const override { return WaterWaveSimulatorKind::WAVE_PARTICLE; }
        WaterWaveSyncCapability GetSyncCapability() const override { return {false, true}; }
        WaterStatus             SampleWave(const Vector2 &, WaterWaveSample &out) const override
        {
            out = {};
            return {};
        }
    };
    class LocalHistorySimulator final : public IWaterWaveSimulator {
    public:
        WaterWaveSimulatorKind  GetKind() const override { return WaterWaveSimulatorKind::WAVE_PARTICLE; }
        WaterWaveSyncCapability GetSyncCapability() const override { return {false, true}; }
        WaterStatus             Validate() const override { return {}; }
        void                    Step(double, double) override {}
        WaterStatus             ApplyDisturbance(const WaveDisturbance &) override { return {}; }
        void                    Reset() override {}
        std::shared_ptr<const IWaterWaveField> CaptureField() const override { return std::make_shared<LocalHistoryField>(); }
        std::unique_ptr<IWaterWaveSimulator>   Clone() const override { return std::make_unique<LocalHistorySimulator>(); }
    };

    const Uuid  worldId = Uuid::Create();
    const Uuid  oceanId = Uuid::Create();
    const Uuid  lakeId  = Uuid::Create();
    WaterConfig cfg;
    cfg.stepSeconds        = 0.1;
    cfg.enableDefaultOcean = false;

    WaterSession session;
    ASSERT_FALSE(session.Init(cfg, worldId, 1));
    std::array<SyncedWaterBodyInput, 2> bodies = {{
        {oceanId, 1,
         std::make_unique<OceanWaterBody>(oceanId, OceanBodyParams{}, std::make_unique<GerstnerWaveSimulator>(),
                                          std::make_unique<InfiniteOceanGeometry>())},
        {lakeId, 1,
         std::make_unique<LakeWaterBody>(lakeId, LakeBodyParams{}, std::make_unique<LocalHistorySimulator>(),
                                         std::make_unique<SimpleMeshGeometry>())},
    }};
    session.SyncBodies(bodies);
    ASSERT_FALSE(session.Advance(0.5));

    const auto diag = session.GetDiagnostics();
    EXPECT_FALSE(diag.allBodiesSyncable);
    EXPECT_TRUE(diag.hasTimeIntegration);

    const auto snap = session.AcquireSnapshot();
    EXPECT_FALSE(snap->IsSyncable());
    EXPECT_TRUE(snap->HasTimeIntegration());

    WaterRenderFrame frame;
    ASSERT_FALSE(snap->BuildRenderFrame(nullptr, frame));
    EXPECT_FALSE(frame.allBodiesSyncable);
    EXPECT_TRUE(frame.hasTimeIntegration);

    WaterSessionSyncState syncState;
    ASSERT_FALSE(session.ExportSyncState(syncState));
    EXPECT_FALSE(syncState.capability.syncable);
    EXPECT_TRUE(syncState.capability.hasTimeIntegration);

    // Invalid sync payload (forging syncable=true with non-syncable body) must fail without mutating state.
    const double beforePhase = session.AcquireSnapshot()->wavePhaseSeconds;
    WaterSessionSyncState bad = syncState;
    bad.capability.syncable   = true;
    bad.clock.wavePhaseSeconds = 42.0;
    EXPECT_TRUE(session.ApplySyncState(bad).has_value());
    EXPECT_DOUBLE_EQ(session.AcquireSnapshot()->wavePhaseSeconds, beforePhase);
}

TEST(Water, OceanFftSettingsValidateComposeWithParticlesAndSync)
{
    OceanFftSettings valid;
    EXPECT_FALSE(ValidateOceanFftSettings(valid));

    OceanFftSettings badOrder = valid;
    badOrder.cascadeLengths   = {100.f, 120.f, 20.f};
    EXPECT_TRUE(ValidateOceanFftSettings(badOrder).has_value());

    OceanFftSettings badAmp = valid;
    badAmp.amplitudeScale   = -0.5f;
    EXPECT_TRUE(ValidateOceanFftSettings(badAmp).has_value());

    OceanFftSettings badFetch = valid;
    badFetch.fetchMeters      = 10.f;
    EXPECT_TRUE(ValidateOceanFftSettings(badFetch).has_value());

    // Default and scaled FFT CPU sampling must differ proportionally and respect fft.enabled = false.
    GerstnerWaveConfig gerstner;
    gerstner.waveCount = 2;
    gerstner.waves[0]  = {30.f, 0.45f, 0.35f, 0.25f, 1.f, 0.f};
    gerstner.waves[1]  = {14.f, 0.20f, 0.30f, -0.7f, 1.1f, 0.5f};

    OceanBodyParams defaultParams;
    OceanBodyParams scaledParams;
    scaledParams.fft.amplitudeScale = 1.8f;
    OceanBodyParams gerstnerOnlyParams;
    gerstnerOnlyParams.fft.enabled = false;

    const Uuid oceanId = Uuid::Create();
    OceanWaterBody defaultOcean(oceanId, defaultParams, std::make_unique<GerstnerWaveSimulator>(gerstner),
                                std::make_unique<InfiniteOceanGeometry>());
    OceanWaterBody scaledOcean(oceanId, scaledParams, std::make_unique<GerstnerWaveSimulator>(gerstner),
                               std::make_unique<InfiniteOceanGeometry>());
    OceanWaterBody gerstnerOcean(oceanId, gerstnerOnlyParams, std::make_unique<GerstnerWaveSimulator>(gerstner),
                                 std::make_unique<InfiniteOceanGeometry>());

    defaultOcean.Step(0.0, 1.25);
    scaledOcean.Step(0.0, 1.25);
    gerstnerOcean.Step(0.0, 1.25);

    WaterSurfaceSample sDef, sScaled, sGerst, sDirectGerst;
    ASSERT_FALSE(defaultOcean.CaptureSurface()->SampleSurface({12.f, 0.f, -8.f}, WaterGlobalState{}, sDef));
    ASSERT_FALSE(scaledOcean.CaptureSurface()->SampleSurface({12.f, 0.f, -8.f}, WaterGlobalState{}, sScaled));
    ASSERT_FALSE(gerstnerOcean.CaptureSurface()->SampleSurface({12.f, 0.f, -8.f}, WaterGlobalState{}, sGerst));
    WaterWaveSample rawGerst;
    ASSERT_FALSE(GerstnerWaveField(gerstner, 1.25).SampleWave({12.f, -8.f}, rawGerst));
    EXPECT_NEAR(sGerst.surfaceHeight, rawGerst.displacement.y, 1e-4f);
    EXPECT_NE(std::abs(sDef.surfaceHeight - sScaled.surfaceHeight), 0.f);
    EXPECT_NE(std::abs(sDef.surfaceHeight - sGerst.surfaceHeight), 0.f);

    // Composite FFT + WaveParticle must preserve disturbance impulse without double-counting Gerstner.
    auto compSim = std::make_unique<CompositeWaveSimulator>();
    compSim->AddSimulator(std::make_unique<GerstnerWaveSimulator>(gerstner));
    compSim->AddSimulator(std::make_unique<WaveParticleSimulator>());
    OceanWaterBody compOcean(oceanId, defaultParams, std::move(compSim), std::make_unique<InfiniteOceanGeometry>());
    compOcean.Step(0.0, 1.25);
    WaterSurfaceSample beforeImp, afterImp;
    ASSERT_FALSE(compOcean.CaptureSurface()->SampleSurface({0.f, 0.f, 0.f}, WaterGlobalState{}, beforeImp));
    // With zero impulses, composite FFT surface matches Gerstner-only FFT ocean identically.
    WaterSurfaceSample baseAtOrigin;
    ASSERT_FALSE(defaultOcean.CaptureSurface()->SampleSurface({0.f, 0.f, 0.f}, WaterGlobalState{}, baseAtOrigin));
    EXPECT_NEAR(beforeImp.surfaceHeight, baseAtOrigin.surfaceHeight, 1e-4f);

    WaveDisturbance imp;
    imp.originXZ              = {0.f, 0.f};
    imp.amplitude             = 0.75f;
    imp.radius                = 5.f;
    imp.dispersionSpeed       = 4.f;
    imp.lifetimeSeconds       = 3.f;
    imp.spawnWavePhaseSeconds = 1.25;
    ASSERT_FALSE(compOcean.ApplyDisturbance(imp));
    ASSERT_FALSE(compOcean.CaptureSurface()->SampleSurface({0.f, 0.f, 0.f}, WaterGlobalState{}, afterImp));
    EXPECT_NEAR(afterImp.surfaceHeight - beforeImp.surfaceHeight, 0.75f, 1e-3f);

    // ExportSyncState / ApplySyncState propagates custom OceanFftSettings cleanly.
    WaterSession srv, cli;
    WaterConfig  cfg;
    cfg.stepSeconds        = 0.1;
    cfg.enableDefaultOcean = false;
    ASSERT_FALSE(srv.Init(cfg, Uuid::Create(), 1));
    ASSERT_FALSE(cli.Init(cfg, Uuid::Create(), 1));
    std::array<SyncedWaterBodyInput, 1> srvBodies = {{
        {oceanId, 1,
         std::make_unique<OceanWaterBody>(oceanId, scaledParams, std::make_unique<GerstnerWaveSimulator>(gerstner),
                                          std::make_unique<InfiniteOceanGeometry>())},
    }};
    std::array<SyncedWaterBodyInput, 1> cliBodies = {{
        {oceanId, 1,
         std::make_unique<OceanWaterBody>(oceanId, defaultParams, std::make_unique<GerstnerWaveSimulator>(gerstner),
                                          std::make_unique<InfiniteOceanGeometry>())},
    }};
    srv.SyncBodies(srvBodies);
    cli.SyncBodies(cliBodies);
    ASSERT_FALSE(srv.Advance(0.5));
    WaterSessionSyncState sync;
    ASSERT_FALSE(srv.ExportSyncState(sync));
    ASSERT_TRUE(sync.bodies[0].oceanFft.has_value());
    EXPECT_FLOAT_EQ(sync.bodies[0].oceanFft->amplitudeScale, 1.8f);
    ASSERT_FALSE(cli.ApplySyncState(sync));

    WaterSurfaceSample srvS, cliS;
    ASSERT_FALSE(srv.AcquireSnapshot()->SampleSurface({18.f, 0.f, 9.f}, srvS));
    ASSERT_FALSE(cli.AcquireSnapshot()->SampleSurface({18.f, 0.f, 9.f}, cliS));
    EXPECT_NEAR(srvS.surfaceHeight, cliS.surfaceHeight, 1e-5f);
    EXPECT_NEAR(srvS.normal.x, cliS.normal.x, 1e-5f);
    EXPECT_NEAR(srvS.normal.z, cliS.normal.z, 1e-5f);
}

TEST(Water, BedHeightProviderPropagatesToPublishedSnapshots)
{
    class FlatBed final : public IWaterBedHeightProvider {
    public:
        explicit FlatBed(float h) : height(h) {}
        bool QueryBedHeight(const Vector3 &, float &outBedHeight) const override
        {
            outBedHeight = height;
            return true;
        }
        float height = -5.f;
    };

    WaterConfig cfg;
    cfg.stepSeconds = 0.1;
    WaterSession session;
    ASSERT_FALSE(session.Init(cfg, Uuid::Create(), 1));

    WaterSurfaceSample sample;
    ASSERT_FALSE(session.AcquireSnapshot()->SampleSurface({0.f, 0.f, 0.f}, sample));
    EXPECT_GT(sample.waterDepth, 10.f);

    session.SetBedHeightProvider(std::make_shared<FlatBed>(-3.f));
    ASSERT_FALSE(session.AcquireSnapshot()->SampleSurface({0.f, 0.f, 0.f}, sample));
    EXPECT_TRUE(sample.insideWaterBody);
    EXPECT_NEAR(sample.waterDepth, sample.surfaceHeight + 3.f, 1e-4f);

    session.SetBedHeightProvider(nullptr);
    ASSERT_FALSE(session.AcquireSnapshot()->SampleSurface({0.f, 0.f, 0.f}, sample));
    EXPECT_GT(sample.waterDepth, 10.f);
}

TEST(Water, ValidateWaterSessionSyncStateHardening)
{
    auto makeGerstnerLeaf = []() {
        WaterWaveSimulatorSyncState leaf;
        leaf.kind       = WaterWaveSimulatorKind::GERSTNER;
        leaf.capability = {true, false};
        leaf.gerstner   = GerstnerWaveConfig{};
        return leaf;
    };

    auto makeValidBody = [&](const Uuid &id) {
        WaterBodySyncState b;
        b.bodyId     = id;
        b.bodyType   = WaterBodyType::LAKE;
        b.capability = {true, false};
        b.wave       = makeGerstnerLeaf();
        return b;
    };

    auto makeBaseSession = [&]() {
        WaterSessionSyncState s;
        s.capability = {true, false};
        return s;
    };

    const float nanVal = std::numeric_limits<float>::quiet_NaN();

    // Duplicate bodyId across value.bodies must be rejected.
    {
        auto       s   = makeBaseSession();
        const Uuid dup = Uuid::Create();
        s.bodies       = {makeValidBody(dup), makeValidBody(dup)};
        EXPECT_TRUE(ValidateWaterSessionSyncState(s).has_value());
    }

    // Non-syncable node carrying NaN gerstner payload must be rejected.
    {
        auto s = makeBaseSession();
        s.capability.syncable = false;
        auto b = makeValidBody(Uuid::Create());
        b.capability.syncable          = false;
        b.wave->capability.syncable    = false;
        b.wave->gerstner->waves[0].amplitude = nanVal;
        s.bodies.push_back(std::move(b));
        EXPECT_TRUE(ValidateWaterSessionSyncState(s).has_value());
    }

    // Non-syncable node carrying NaN waveParticles payload must be rejected.
    {
        auto s = makeBaseSession();
        s.capability.syncable = false;
        auto b = makeValidBody(Uuid::Create());
        b.capability.syncable = false;
        WaterWaveSimulatorSyncState wp;
        wp.kind       = WaterWaveSimulatorKind::WAVE_PARTICLE;
        wp.capability = {false, false};
        WaveParticleSyncState state;
        WaveParticleSyncRecord rec;
        rec.particleId = 1u;
        rec.amplitude  = nanVal;
        state.particles.push_back(rec);
        state.nextParticleId = 2u;
        wp.waveParticles     = std::move(state);
        b.wave               = std::move(wp);
        s.bodies.push_back(std::move(b));
        EXPECT_TRUE(ValidateWaterSessionSyncState(s).has_value());
    }

    // Non-syncable non-COMPOSITE node with non-empty children must be rejected.
    {
        auto s = makeBaseSession();
        s.capability.syncable = false;
        auto b = makeValidBody(Uuid::Create());
        b.capability.syncable       = false;
        b.wave->capability.syncable = false;
        b.wave->children.push_back(makeGerstnerLeaf());
        s.bodies.push_back(std::move(b));
        EXPECT_TRUE(ValidateWaterSessionSyncState(s).has_value());
    }

    // Composite fan-out > 8 must be rejected.
    {
        auto s = makeBaseSession();
        auto b = makeValidBody(Uuid::Create());
        WaterWaveSimulatorSyncState root;
        root.kind       = WaterWaveSimulatorKind::COMPOSITE;
        root.capability = {true, false};
        for (uint32_t i = 0; i < 9u; ++i)
            root.children.push_back(makeGerstnerLeaf());
        b.wave = std::move(root);
        s.bodies.push_back(std::move(b));
        EXPECT_TRUE(ValidateWaterSessionSyncState(s).has_value());
    }

    // Composite total node count == 64 (depth 2, fan-out <= 8) passes; 65 fails.
    {
        auto buildTree = [&](uint32_t lastGroupLeaves) {
            WaterWaveSimulatorSyncState root;
            root.kind       = WaterWaveSimulatorKind::COMPOSITE;
            root.capability = {true, false};
            for (uint32_t g = 0; g < 8u; ++g) {
                WaterWaveSimulatorSyncState group;
                group.kind       = WaterWaveSimulatorKind::COMPOSITE;
                group.capability = {true, false};
                const uint32_t leaves = g < 7u ? 7u : lastGroupLeaves;
                for (uint32_t i = 0; i < leaves; ++i)
                    group.children.push_back(makeGerstnerLeaf());
                root.children.push_back(std::move(group));
            }
            return root;
        };

        auto okSession = makeBaseSession();
        auto okBody    = makeValidBody(Uuid::Create());
        okBody.wave    = buildTree(6u); // 1 + 8 + 49 + 6 = 64
        okSession.bodies.push_back(std::move(okBody));
        EXPECT_FALSE(ValidateWaterSessionSyncState(okSession).has_value());

        auto overSession = makeBaseSession();
        auto overBody    = makeValidBody(Uuid::Create());
        overBody.wave    = buildTree(7u); // 1 + 8 + 49 + 7 = 65
        overSession.bodies.push_back(std::move(overBody));
        EXPECT_TRUE(ValidateWaterSessionSyncState(overSession).has_value());
    }

    // externalWind component magnitude > MAX_SPEED must be rejected.
    const float tooFast = WaterStateLimits::MAX_SPEED + 1.f;
    for (const Vector3 &badWind : {Vector3{tooFast, 0.f, 0.f}, Vector3{0.f, -tooFast, 0.f}, Vector3{0.f, 0.f, tooFast}}) {
        auto s         = makeBaseSession();
        s.externalWind = badWind;
        EXPECT_TRUE(ValidateWaterSessionSyncState(s).has_value());
    }
    {
        auto s         = makeBaseSession();
        s.externalWind = Vector3{WaterStateLimits::MAX_SPEED, -WaterStateLimits::MAX_SPEED, 0.f};
        EXPECT_FALSE(ValidateWaterSessionSyncState(s).has_value());
    }
}

TEST(Water, ApplySyncStateRollsBackTransactionallyWhenLaterBodyFails)
{
    class ProbeSurface final : public IWaterBodySurface {
    public:
        ProbeSurface(Uuid inId, float inElev) : id(inId), elevation(inElev) {}
        Uuid          GetId() const override { return id; }
        WaterBodyType GetType() const override { return WaterBodyType::LAKE; }
        int32_t       GetPriority() const override { return 1; }
        bool          IsEnabled() const override { return true; }
        bool          ContainsXZ(const Vector3 &pos) const override
        {
            return std::abs(pos.x) <= 10.f && std::abs(pos.z) <= 10.f;
        }
        WaterStatus SampleSurface(const Vector3 &, const WaterGlobalState &, WaterSurfaceSample &out) const override
        {
            out.surfaceHeight   = elevation;
            out.waterDepth      = 5.f;
            out.normal          = {0.f, 1.f, 0.f};
            out.bodyType        = WaterBodyType::LAKE;
            out.insideWaterBody = true;
            return {};
        }
        WaterRenderBodyDraw BuildRenderDraw(const WaterGlobalState &) const override { return {}; }

        Uuid  id;
        float elevation = 0.f;
    };

    class ProbeBody final : public IWaterBody {
    public:
        ProbeBody(Uuid inId, float inElev, bool inFailApply, std::shared_ptr<std::atomic<uint32_t>> inApplyCalls)
            : id(inId), elevation(inElev), failApply(inFailApply), applyCalls(std::move(inApplyCalls))
        {
        }
        Uuid          GetId() const override { return id; }
        WaterBodyType GetType() const override { return WaterBodyType::LAKE; }
        int32_t       GetPriority() const override { return 1; }
        bool          IsEnabled() const override { return true; }
        WaterStatus   ExportSyncState(WaterBodySyncState &out) const override
        {
            out.bodyId     = id;
            out.bodyType   = WaterBodyType::LAKE;
            out.capability = {true, false};
            WaterWaveSimulatorSyncState wave;
            wave.kind       = WaterWaveSimulatorKind::GERSTNER;
            wave.capability = {true, false};
            wave.gerstner   = GerstnerWaveConfig{};
            out.wave        = std::move(wave);
            return {};
        }
        WaterStatus CanApplySyncState(const WaterBodySyncState &) const override { return {}; }
        WaterStatus ApplySyncState(const WaterBodySyncState &, double) override
        {
            applyCalls->fetch_add(1u);
            if (failApply)
                return WaterError{WaterErrorCode::INCOMPATIBLE, "Injected ApplySyncState failure"};
            elevation = 9.f;
            return {};
        }
        WaterStatus Validate() const override { return {}; }
        void        Step(double, double) override {}
        WaterStatus ApplyDisturbance(const WaveDisturbance &) override { return {}; }
        std::shared_ptr<const IWaterBodySurface> CaptureSurface() const override
        {
            return std::make_shared<ProbeSurface>(id, elevation);
        }
        const IWaterWaveSimulator  *GetWaveSimulator() const override { return &sim; }
        const IWaterGeometry       *GetGeometry() const override { return nullptr; }
        const WaterShadingSettings &GetShading() const override { return shading; }
        std::unique_ptr<IWaterBody> Clone() const override
        {
            return std::make_unique<ProbeBody>(id, elevation, failApply, applyCalls);
        }

        Uuid                                   id;
        float                                  elevation = 1.f;
        bool                                   failApply = false;
        std::shared_ptr<std::atomic<uint32_t>> applyCalls;
        GerstnerWaveSimulator                  sim;
        WaterShadingSettings                   shading;
    };

    WaterConfig cfg;
    cfg.stepSeconds        = 0.1;
    cfg.enableDefaultOcean = false;
    cfg.initial.wind       = {1.f, 0.f, 0.f};

    WaterSession session;
    ASSERT_FALSE(session.Init(cfg, Uuid::Create(), 1));

    const Uuid id0 = Uuid::Create();
    const Uuid id1 = Uuid::Create();
    const auto calls0 = std::make_shared<std::atomic<uint32_t>>(0u);
    const auto calls1 = std::make_shared<std::atomic<uint32_t>>(0u);

    std::array<SyncedWaterBodyInput, 2> bodies = {{
        {id0, 1u, std::make_unique<ProbeBody>(id0, 1.f, false, calls0)},
        {id1, 1u, std::make_unique<ProbeBody>(id1, 2.f, true, calls1)},
    }};
    session.SyncBodies(bodies);
    session.SetExternalWind(Vector3{1.f, 0.f, 0.f});
    ASSERT_FALSE(session.Advance(0.2).has_value());

    const auto beforeSnap = session.AcquireSnapshot();
    ASSERT_NE(beforeSnap, nullptr);

    WaterWaveSimulatorSyncState gerstnerSync;
    gerstnerSync.kind       = WaterWaveSimulatorKind::GERSTNER;
    gerstnerSync.capability = {true, false};
    gerstnerSync.gerstner   = GerstnerWaveConfig{};

    WaterSessionSyncState incoming;
    incoming.clock.wavePhaseSeconds  = 42.0;
    incoming.clock.simulationSeconds = 50.0;
    incoming.clock.timeScale         = 1.0;
    incoming.clock.clockRevision     = 77u;
    incoming.source.wind             = {4.f, 0.f, 0.f};
    incoming.target.wind             = {4.f, 0.f, 0.f};
    incoming.externalWind            = Vector3{9.f, 0.f, -3.f};
    incoming.capability              = {true, false};
    incoming.bodies.push_back({id0, WaterBodyType::LAKE, {true, false}, gerstnerSync, std::nullopt, std::nullopt});
    incoming.bodies.push_back({id1, WaterBodyType::LAKE, {true, false}, gerstnerSync, std::nullopt, std::nullopt});
    ASSERT_FALSE(ValidateWaterSessionSyncState(incoming).has_value());

    EXPECT_TRUE(session.ApplySyncState(incoming).has_value());
    EXPECT_EQ(calls0->load(), 1u);
    EXPECT_EQ(calls1->load(), 1u);

    const auto afterSnap = session.AcquireSnapshot();
    ASSERT_NE(afterSnap, nullptr);
    EXPECT_DOUBLE_EQ(afterSnap->wavePhaseSeconds, beforeSnap->wavePhaseSeconds);
    EXPECT_DOUBLE_EQ(afterSnap->simulationSeconds, beforeSnap->simulationSeconds);
    EXPECT_EQ(afterSnap->stamp.clockRevision, beforeSnap->stamp.clockRevision);
    EXPECT_FLOAT_EQ(afterSnap->state.wind.x, beforeSnap->state.wind.x);

    // Next Advance must also see body 0 rolled back to its original elevation of 1.f.
    ASSERT_FALSE(session.Advance(0.1).has_value());
    WaterSurfaceSample sample;
    ASSERT_FALSE(session.AcquireSnapshot()->SampleSurface({0.f, 0.f, 0.f}, sample));
    EXPECT_FLOAT_EQ(sample.surfaceHeight, 1.f);
}

TEST(Water, ApplySyncStateClearsStaleQueuedCommands)
{
    const Uuid  worldId = Uuid::Create();
    WaterConfig cfg;
    cfg.stepSeconds = 0.1;
    cfg.maxSteps    = 16;
    cfg.timeScale   = 1.0;
    cfg.paused      = false;

    WaterSession server;
    WaterSession client;
    ASSERT_FALSE(server.Init(cfg, worldId, 1));
    ASSERT_FALSE(client.Init(cfg, worldId, 2));
    ASSERT_FALSE(server.Advance(0.3).has_value());

    WaterSessionSyncState serverSync;
    ASSERT_FALSE(server.ExportSyncState(serverSync).has_value());
    ASSERT_FALSE(serverSync.clock.paused);
    ASSERT_DOUBLE_EQ(serverSync.clock.timeScale, 1.0);

    WaterCommand stalePause;
    stalePause.type = WaterCommandType::PAUSE;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(client.Enqueue(stalePause)));

    WaterCommand staleScale;
    staleScale.type  = WaterCommandType::SET_TIME_SCALE;
    staleScale.value = 5.0;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(client.Enqueue(staleScale)));
    EXPECT_EQ(client.GetDiagnostics().pendingCommands, 2u);

    ASSERT_FALSE(client.ApplySyncState(serverSync).has_value());
    EXPECT_EQ(client.GetDiagnostics().pendingCommands, 0u);

    const double baseSimSeconds = client.AcquireSnapshot()->simulationSeconds;
    ASSERT_FALSE(client.Advance(0.2).has_value());
    EXPECT_FALSE(client.AcquireSnapshot()->paused);
    EXPECT_NEAR(client.AcquireSnapshot()->simulationSeconds, baseSimSeconds + 0.2, 1e-6);
}

TEST(Water, EvaluateSurfaceDriftersGuardsInvertedNormalZeroLengthBlend)
{
    class InvertedCeilingSurface final : public IWaterBodySurface {
    public:
        Uuid          GetId() const override { return id; }
        WaterBodyType GetType() const override { return WaterBodyType::OCEAN; }
        int32_t       GetPriority() const override { return 0; }
        bool          IsEnabled() const override { return true; }
        bool          ContainsXZ(const Vector3 &pos) const override
        {
            return std::abs(pos.x) <= 100.f && std::abs(pos.z) <= 100.f;
        }
        WaterStatus SampleSurface(const Vector3 &pos, const WaterGlobalState &, WaterSurfaceSample &out) const override
        {
            out.surfaceHeight   = 2.5f;
            out.waterDepth      = 0.4f;
            out.normal          = pos.x > 5.f ? Vector3{0.f, -1.f, 1e-9f} : Vector3{0.f, -1.f, 0.f};
            out.velocity        = {3.f, 0.f, -1.f};
            out.foamFactor      = 0.6f;
            out.bodyType        = WaterBodyType::OCEAN;
            out.insideWaterBody = true;
            return {};
        }
        WaterRenderBodyDraw BuildRenderDraw(const WaterGlobalState &) const override { return {}; }
        Uuid id = Uuid::Create();
    };

    WaterSnapshot snapshot;
    snapshot.bodies = {std::make_shared<InvertedCeilingSurface>()};

    const std::array<SurfaceDrifterInput, 2> inputs = {{
        {{1.f, 2.4f, -2.f}, 1.f, 0.5f},
        {{8.f, 2.4f, 4.f}, 0.5f, 0.5f},
    }};
    std::array<SurfaceDrifterState, 2> outputs{};

    ASSERT_FALSE(EvaluateSurfaceDrifters(snapshot, inputs, outputs).has_value());
    for (size_t i = 0; i < outputs.size(); ++i) {
        EXPECT_TRUE(outputs[i].onWater) << i;
        EXPECT_TRUE(std::isfinite(outputs[i].surfaceNormal.x)) << i;
        EXPECT_TRUE(std::isfinite(outputs[i].surfaceNormal.y)) << i;
        EXPECT_TRUE(std::isfinite(outputs[i].surfaceNormal.z)) << i;
        EXPECT_NEAR(outputs[i].surfaceNormal.Length(), 1.f, 1e-4f) << i;
        EXPECT_FLOAT_EQ(outputs[i].surfaceNormal.y, 1.f) << i;
        EXPECT_FLOAT_EQ(outputs[i].snappedPosition.y, 2.5f) << i;
    }
    EXPECT_FLOAT_EQ(outputs[0].advectionVelocity.x, 3.f);
    EXPECT_FLOAT_EQ(outputs[0].advectionVelocity.z, -1.f);
    EXPECT_FLOAT_EQ(outputs[1].advectionVelocity.x, 1.5f);
    EXPECT_FLOAT_EQ(outputs[1].advectionVelocity.z, -0.5f);
}

TEST(Water, EvaluateBuoyancyDetailedRejectsInvalidRotationPreservesSentinelsAndClampsDrag)
{
    GerstnerWaveConfig zeroGerstner;
    zeroGerstner.waveCount = 0u;
    OceanBodyParams oceanParams;
    oceanParams.seaLevel                     = 0.f;
    oceanParams.fft.enabled                  = false;
    oceanParams.procedural.shoreline.enabled = false;
    OceanWaterBody ocean(Uuid::Create(), oceanParams, std::make_unique<GerstnerWaveSimulator>(zeroGerstner),
                         std::make_unique<InfiniteOceanGeometry>());

    WaterSnapshot snapshot;
    snapshot.bodies = {ocean.CaptureSurface()};

    const std::array<BuoyancyPontoon, 2> pontoons = {{
        {{0.f, 0.f, 1.f}, 0.5f, 1.f},
        {{0.f, 0.f, -1.f}, 0.5f, 1.f},
    }};
    const BuoyancyPontoonForce sentinelPf{{99.f, 88.f, 77.f}, {11.f, 22.f, 33.f}, 0.42f, true};

    auto expectSentinelUnchanged = [&](const std::array<BuoyancyPontoonForce, 2> &pf) {
        for (const auto &entry : pf) {
            EXPECT_FLOAT_EQ(entry.worldPosition.x, sentinelPf.worldPosition.x);
            EXPECT_FLOAT_EQ(entry.worldPosition.y, sentinelPf.worldPosition.y);
            EXPECT_FLOAT_EQ(entry.worldPosition.z, sentinelPf.worldPosition.z);
            EXPECT_FLOAT_EQ(entry.force.x, sentinelPf.force.x);
            EXPECT_FLOAT_EQ(entry.force.y, sentinelPf.force.y);
            EXPECT_FLOAT_EQ(entry.force.z, sentinelPf.force.z);
            EXPECT_FLOAT_EQ(entry.submergedRatio, sentinelPf.submergedRatio);
            EXPECT_EQ(entry.submerged, sentinelPf.submerged);
        }
    };

    // Invalid body.rotation: zero and NaN quaternions must return INVALID_ARGUMENT without touching outPontoonForces.
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    for (const Quaternion &badRot : {Quaternion(0.f, 0.f, 0.f, 0.f), Quaternion(1.f, nanVal, 0.f, 0.f)}) {
        WaterRigidBodyState body;
        body.position = {0.f, -1.f, 0.f};
        body.rotation = badRot;
        BuoyancyForceResult out{};
        std::array<BuoyancyPontoonForce, 2> pf = {{sentinelPf, sentinelPf}};
        const auto err = EvaluateBuoyancyDetailed(snapshot, body, BuoyancySettings{}, pontoons, out, pf);
        EXPECT_TRUE(err.has_value());
        if (err.has_value())
            EXPECT_EQ(err->code, WaterErrorCode::INVALID_ARGUMENT);
        expectSentinelUnchanged(pf);
    }

    // Pontoon 1 failing inside EvaluateWaterSubmersion must leave pontoon 0's sentinel untouched.
    {
        WaterRigidBodyState body;
        body.position = {2.5e38f, -1.f, 0.f};
        body.rotation = Quaternion(1.f, 0.f, 0.f, 0.f);
        const std::array<BuoyancyPontoon, 2> overflowPontoons = {{
            {{-2.5e38f, 0.f, 0.f}, 0.5f, 1.f},
            {{2.5e38f, 0.f, 0.f}, 0.5f, 1.f},
        }};
        BuoyancyForceResult out{};
        std::array<BuoyancyPontoonForce, 2> pf = {{sentinelPf, sentinelPf}};
        const auto err = EvaluateBuoyancyDetailed(snapshot, body, BuoyancySettings{}, overflowPontoons, out, pf);
        EXPECT_TRUE(err.has_value());
        if (err.has_value())
            EXPECT_EQ(err->code, WaterErrorCode::INVALID_ARGUMENT);
        expectSentinelUnchanged(pf);
    }

    // Extreme finite drag with maxAcceleration = 0 must clamp to zero without Inf * 0 = NaN.
    {
        WaterRigidBodyState body;
        body.position       = {0.f, -1.f, 0.f};
        body.rotation       = Quaternion(1.f, 0.f, 0.f, 0.f);
        body.linearVelocity = {1e36f, 0.f, 0.f};
        body.mass           = 1e8f;
        BuoyancySettings settings;
        settings.linearDrag      = 1000.f;
        settings.maxAcceleration = 0.f;

        BuoyancyForceResult out{};
        std::array<BuoyancyPontoonForce, 2> pf{};
        ASSERT_FALSE(EvaluateBuoyancyDetailed(snapshot, body, settings, pontoons, out, pf).has_value());
        EXPECT_FLOAT_EQ(out.netForce.x, 0.f);
        EXPECT_FLOAT_EQ(out.netForce.y, 0.f);
        EXPECT_FLOAT_EQ(out.netForce.z, 0.f);
        EXPECT_FLOAT_EQ(out.netTorque.x, 0.f);
        EXPECT_FLOAT_EQ(out.netTorque.y, 0.f);
        EXPECT_FLOAT_EQ(out.netTorque.z, 0.f);
        for (const auto &entry : pf) {
            EXPECT_TRUE(std::isfinite(entry.force.x) && std::isfinite(entry.force.y) && std::isfinite(entry.force.z));
            EXPECT_FLOAT_EQ(entry.force.x, 0.f);
            EXPECT_FLOAT_EQ(entry.force.y, 0.f);
            EXPECT_FLOAT_EQ(entry.force.z, 0.f);
        }
    }
}

TEST(Water, WaveParticleSimulatorEvictsExpiredBeforeLiveAndDeterministically)
{
    WaveDisturbance baseDist;
    baseDist.amplitude       = 0.8f;
    baseDist.radius          = 4.f;
    baseDist.dispersionSpeed = 0.f;
    baseDist.lifetimeSeconds = 10.f;

    // Expired particle is pruned before evicting a live particle.
    {
        WaveParticleSimulator sim(WaveParticleSimulatorConfig{.maxParticles = 2u});
        auto liveA = baseDist;
        liveA.originXZ              = {0.f, 0.f};
        liveA.spawnWavePhaseSeconds = 0.5;
        liveA.lifetimeSeconds       = 10.f;

        auto expB = baseDist;
        expB.originXZ              = {50.f, 0.f};
        expB.spawnWavePhaseSeconds = 0.6;
        expB.lifetimeSeconds       = 0.1f;

        ASSERT_FALSE(sim.ApplyDisturbance(liveA).has_value());
        ASSERT_FALSE(sim.ApplyDisturbance(expB).has_value());
        sim.Step(0.1, 0.8);

        auto newC = baseDist;
        newC.originXZ              = {100.f, 0.f};
        newC.spawnWavePhaseSeconds = 0.8;
        ASSERT_FALSE(sim.ApplyDisturbance(newC).has_value());
        EXPECT_EQ(sim.GetActiveParticleCount(), 2u);

        const auto field = sim.CaptureField();
        WaterWaveSample sA, sB, sC;
        ASSERT_FALSE(field->SampleWave({0.f, 0.f}, sA));
        ASSERT_FALSE(field->SampleWave({50.f, 0.f}, sB));
        ASSERT_FALSE(field->SampleWave({100.f, 0.f}, sC));
        EXPECT_GT(sA.displacement.y, 0.1f);
        EXPECT_FLOAT_EQ(sB.displacement.y, 0.f);
        EXPECT_GT(sC.displacement.y, 0.1f);
    }

    // Deterministic eviction by oldest (spawnWavePhaseSeconds, particleId) regardless of insertion order.
    {
        auto pNew = baseDist;
        pNew.originXZ              = {0.f, 0.f};
        pNew.spawnWavePhaseSeconds = 2.0;

        auto pOld = baseDist;
        pOld.originXZ              = {50.f, 0.f};
        pOld.spawnWavePhaseSeconds = 1.0;

        auto pThird = baseDist;
        pThird.originXZ              = {100.f, 0.f};
        pThird.spawnWavePhaseSeconds = 3.0;

        WaveParticleSimulator simNewFirst(WaveParticleSimulatorConfig{.maxParticles = 2u});
        ASSERT_FALSE(simNewFirst.ApplyDisturbance(pNew).has_value());
        ASSERT_FALSE(simNewFirst.ApplyDisturbance(pOld).has_value());
        ASSERT_FALSE(simNewFirst.ApplyDisturbance(pThird).has_value());
        simNewFirst.Step(0.1, 3.1);

        WaveParticleSimulator simOldFirst(WaveParticleSimulatorConfig{.maxParticles = 2u});
        ASSERT_FALSE(simOldFirst.ApplyDisturbance(pOld).has_value());
        ASSERT_FALSE(simOldFirst.ApplyDisturbance(pNew).has_value());
        ASSERT_FALSE(simOldFirst.ApplyDisturbance(pThird).has_value());
        simOldFirst.Step(0.1, 3.1);

        for (const auto *sim : {&simNewFirst, &simOldFirst}) {
            const auto field = sim->CaptureField();
            WaterWaveSample sNew, sOld, sThird;
            ASSERT_FALSE(field->SampleWave({0.f, 0.f}, sNew));
            ASSERT_FALSE(field->SampleWave({50.f, 0.f}, sOld));
            ASSERT_FALSE(field->SampleWave({100.f, 0.f}, sThird));
            EXPECT_GT(sNew.displacement.y, 0.1f);
            EXPECT_FLOAT_EQ(sOld.displacement.y, 0.f);
            EXPECT_GT(sThird.displacement.y, 0.1f);
        }

        // Tie-break on equal spawnWavePhaseSeconds evicts lower particleId.
        WaveParticleSimulator tieSim(WaveParticleSimulatorConfig{.maxParticles = 2u});
        auto pTie1 = baseDist;
        pTie1.originXZ              = {0.f, 0.f};
        pTie1.spawnWavePhaseSeconds = 1.0;
        auto pTie2 = baseDist;
        pTie2.originXZ              = {50.f, 0.f};
        pTie2.spawnWavePhaseSeconds = 1.0;
        ASSERT_FALSE(tieSim.ApplyDisturbance(pTie1).has_value());
        ASSERT_FALSE(tieSim.ApplyDisturbance(pTie2).has_value());
        ASSERT_FALSE(tieSim.ApplyDisturbance(pThird).has_value());
        tieSim.Step(0.1, 3.1);
        const auto tieField = tieSim.CaptureField();
        WaterWaveSample sTie1, sTie2, sTie3;
        ASSERT_FALSE(tieField->SampleWave({0.f, 0.f}, sTie1));
        ASSERT_FALSE(tieField->SampleWave({50.f, 0.f}, sTie2));
        ASSERT_FALSE(tieField->SampleWave({100.f, 0.f}, sTie3));
        EXPECT_FLOAT_EQ(sTie1.displacement.y, 0.f);
        EXPECT_GT(sTie2.displacement.y, 0.1f);
        EXPECT_GT(sTie3.displacement.y, 0.1f);
    }
}

TEST(Water, WaveParticleSimulatorRejectsZeroCapacity)
{
    WaveDisturbance baseDist;
    baseDist.amplitude       = 0.8f;
    baseDist.radius          = 4.f;
    baseDist.dispersionSpeed = 0.f;
    baseDist.lifetimeSeconds = 10.f;

    WaveParticleSimulator zeroSim(WaveParticleSimulatorConfig{.maxParticles = 0u});
    const auto            err = zeroSim.ApplyDisturbance(baseDist);
    ASSERT_TRUE(err.has_value());
    EXPECT_EQ(err->code, WaterErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(zeroSim.GetActiveParticleCount(), 0u);
}

TEST(Water, CompositeWaveSimulatorPreservesSlopeWithFlatLayerAndCapsExport)
{
    GerstnerWaveConfig activeCfg;
    activeCfg.waveCount = 1u;
    activeCfg.waves[0]  = {20.f, 0.5f, 0.4f, 1.f, 0.f, 1.f};

    GerstnerWaveConfig flatCfg;
    flatCfg.waveCount = 0u;

    CompositeWaveSimulator composite;
    composite.AddSimulator(std::make_unique<GerstnerWaveSimulator>(activeCfg));
    composite.AddSimulator(std::make_unique<GerstnerWaveSimulator>(flatCfg));
    auto wpSim = std::make_unique<WaveParticleSimulator>();
    for (uint32_t i = 0; i < 4u; ++i) {
        WaveDisturbance d;
        d.originXZ        = {1000.f + static_cast<float>(i) * 20.f, 0.f};
        d.amplitude       = 0.3f;
        d.radius          = 3.f;
        d.lifetimeSeconds = 5.f;
        ASSERT_FALSE(wpSim->ApplyDisturbance(d).has_value());
    }
    composite.AddSimulator(std::move(wpSim));
    composite.Step(0.1, 1.25);

    GerstnerWaveSimulator solo(activeCfg);
    solo.Step(0.1, 1.25);

    WaterWaveSample compSample, soloSample;
    ASSERT_FALSE(composite.CaptureField()->SampleWave({3.f, 2.f}, compSample));
    ASSERT_FALSE(solo.CaptureField()->SampleWave({3.f, 2.f}, soloSample));
    EXPECT_NEAR(compSample.displacement.y, soloSample.displacement.y, 1e-4f);
    EXPECT_NEAR(compSample.normal.x, soloSample.normal.x, 1e-4f);
    EXPECT_NEAR(compSample.normal.y, soloSample.normal.y, 1e-4f);
    EXPECT_NEAR(compSample.normal.z, soloSample.normal.z, 1e-4f);

    std::array<Vector4, 4> origins{};
    std::array<Vector4, 2> amps{};
    uint32_t               outCount = 99u;
    composite.CaptureField()->ExportGpuImpulses(origins, amps, outCount);
    EXPECT_EQ(outCount, 2u);
}

TEST(Water, InfiniteOceanGeometryOctreeNearCameraLeavesRetainVerticalBounds)
{
    InfiniteOceanMeshSettings settings;
    settings.worldExtent       = 2048.f;
    settings.lodLevels         = 12u;
    settings.patchSubdivisions = 32u;
    settings.lodSplitRatio     = 2.0f;
    settings.followCameraXZ    = true;

    OceanScreenSpaceLod ssLod;
    ssLod.projScaleY       = 600.f;
    ssLod.targetEdgePixels = 6.0f;
    ssLod.effectiveSubdiv  = 32u;
    ssLod.minNodeSize      = 0.25f;
    ssLod.maxSplitRatio    = 3.5f;
    ssLod.maxActiveLeaves  = 256u;

    const Vector3 cameraPos{0.f, 3.f, 0.f};
    const Vector3 lookTarget{0.f, 6.f, 40.f};
    Vector3       f = lookTarget - cameraPos;
    f.Normalize();
    Vector3 r = f.Cross(Vector3{0.f, 1.f, 0.f});
    r.Normalize();
    const Vector3 u = r.Cross(f);
    Matrix4       v = Matrix4::Identity();
    v.v[0] = r.x; v.v[1] = u.x; v.v[2]  = -f.x;
    v.v[4] = r.y; v.v[5] = u.y; v.v[6]  = -f.y;
    v.v[8] = r.z; v.v[9] = u.z; v.v[10] = -f.z;
    v.v[12] = -r.Dot(cameraPos); v.v[13] = -u.Dot(cameraPos); v.v[14] = f.Dot(cameraPos);
    const Matrix4 viewProj = MakePerspectiveReverseZFinite(0.9f, 16.f / 9.f, 0.2f, 2000.f) * v;

    const Vector3 boundsMin{-1024.f, 0.f, -1024.f};
    const Vector3 boundsMax{1024.f, 0.f, 1024.f};
    const auto    nodes = InfiniteOceanGeometry(settings).BuildOctreeNodes(cameraPos, boundsMin, boundsMax, &viewProj, 32.f, &ssLod);
    ASSERT_FALSE(nodes.empty());

    bool foundSmallLeaf = false;
    for (const auto &n : nodes) {
        if (n.size <= 1.f)
            foundSmallLeaf = true;
        EXPECT_GE(n.boundsMaxY - 0.f, 20.f) << "nodeSize=" << n.size;
    }
    EXPECT_TRUE(foundSmallLeaf);
}

TEST(Water, ResolveOceanFftNanWindAndWaterfallDropCurve)
{
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const auto  resolved = ResolveOceanFftRuntimeParams(OceanFftSettings{}, GerstnerWaveConfig{}, Vector3{nanVal, 0.f, 0.f});
    EXPECT_FALSE(resolved.active);
    EXPECT_TRUE(std::isfinite(resolved.fetchMeters));
    EXPECT_TRUE(std::isfinite(resolved.effectiveWind));
    EXPECT_TRUE(std::isfinite(resolved.speedScale));
    EXPECT_TRUE(std::isfinite(resolved.foamScale));
    for (size_t i = 0; i < 3u; ++i) {
        EXPECT_TRUE(std::isfinite(resolved.cascadeLengths[i]));
        EXPECT_TRUE(std::isfinite(resolved.kMin[i]));
        EXPECT_TRUE(std::isfinite(resolved.kMax[i]));
        EXPECT_TRUE(std::isfinite(resolved.ampScales[i]));
        EXPECT_TRUE(std::isfinite(resolved.lambdas[i]));
        EXPECT_TRUE(std::isfinite(resolved.foamBiases[i]));
        EXPECT_TRUE(std::isfinite(resolved.dirAligns[i]));
        EXPECT_TRUE(std::isfinite(resolved.windCX[i]));
        EXPECT_TRUE(std::isfinite(resolved.windCZ[i]));
    }

    WaterfallBodyParams wfParams;
    wfParams.topElevation = 20.f;
    wfParams.dropHeight   = 12.f;
    wfParams.boundsMin    = {-4.f, 0.f, -5.f};
    wfParams.boundsMax    = {4.f, 20.f, 5.f};
    wfParams.modelMatrix  = Matrix4::Identity();
    WaterfallWaterBody waterfall(Uuid::Create(), wfParams, std::make_unique<WaveParticleSimulator>(),
                                 std::make_unique<SimpleMeshGeometry>());
    waterfall.Step(0.1, 1.0);
    const auto surface = waterfall.CaptureSurface();

    for (const auto &[zPos, t] : {std::pair<float, float>{-2.5f, 0.25f},
                                  std::pair<float, float>{0.f, 0.5f},
                                  std::pair<float, float>{2.5f, 0.75f}}) {
        WaterSurfaceSample sample;
        ASSERT_FALSE(surface->SampleSurface({0.f, 10.f, zPos}, WaterGlobalState{}, sample));
        const float expectedHeight = wfParams.topElevation - wfParams.dropHeight * t;
        EXPECT_NEAR(sample.surfaceHeight, expectedHeight, 1e-3f) << "t=" << t;
    }
}

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
