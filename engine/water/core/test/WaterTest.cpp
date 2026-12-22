//
// Created on 2026/12/17.
//

#include <atomic>
#include <cmath>
#include <core/math/Transform.h>
#include <gtest/gtest.h>
#include <thread>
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

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
