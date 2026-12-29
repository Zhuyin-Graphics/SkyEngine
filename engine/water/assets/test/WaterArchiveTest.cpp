//
// Created on 2026/12/17.
//

#include <core/archive/StreamArchive.h>
#include <core/math/Transform.h>
#include <cstring>
#include <framework/asset/AssetRef.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/serialization/PropertyCommon.h>
#include <framework/serialization/SerializationContext.h>
#include <gtest/gtest.h>
#include <limits>
#include <sstream>
#include <string>
#include <water/WaterIntegration.h>
#include <water/assets/WaterArchive.h>
#include <water/body/OceanWaterBody.h>
#include <water/body/RiverWaterBody.h>
#include <water/body/WaterfallWaterBody.h>
#include <water/geometry/CustomMeshGeometry.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/geometry/SimpleMeshGeometry.h>
#include <water/wave/CompositeWaveSimulator.h>
#include <water/wave/GerstnerWaveSimulator.h>
#include <water/wave/WaveParticleSimulator.h>

#if __has_include(<water/WaterSession.h>)
    #error Water.Assets must not expose concrete WaterSession headers.
#endif

using namespace sky;
using namespace sky::water;

TEST(WaterAssets, PresetPolymorphicBodiesAndCheckpointRoundTrip)
{
    WaterGlobalState preset;
    preset.wind             = {4.f, 0.f, -1.f};
    preset.waterLevelOffset = 0.25f;

    std::stringstream presetStream;
    {
        OStreamArchive      outStream(presetStream);
        BinaryOutputArchive out(outStream);
        ASSERT_FALSE(SaveWaterPreset(out, preset));
    }
    WaterGlobalState loadedPreset;
    {
        std::istringstream inRaw(presetStream.str());
        IStreamArchive     inStream(inRaw);
        BinaryInputArchive in(inStream);
        ASSERT_FALSE(LoadWaterPreset(in, loadedPreset));
    }
    EXPECT_FLOAT_EQ(loadedPreset.wind.x, 4.f);

    auto compSim = std::make_unique<CompositeWaveSimulator>();
    compSim->AddSimulator(std::make_unique<GerstnerWaveSimulator>());
    compSim->AddSimulator(std::make_unique<WaveParticleSimulator>());
    OceanBodyParams oceanParams;
    oceanParams.seaLevel = 3.5f;
    WaterShadingSettings shading;
    shading.debugView = WaterDebugView::WAVE_PARTICLES;
    OceanWaterBody oceanBody(Uuid::Create(), oceanParams, std::move(compSim),
                             std::make_unique<InfiniteOceanGeometry>(), shading);

    std::stringstream bodyStream;
    {
        OStreamArchive      outStream(bodyStream);
        BinaryOutputArchive out(outStream);
        ASSERT_FALSE(SaveWaterBody(out, oceanBody));
    }
    std::unique_ptr<IWaterBody> loadedBody;
    {
        std::istringstream inRaw(bodyStream.str());
        IStreamArchive     inStream(inRaw);
        BinaryInputArchive in(inStream);
        ASSERT_FALSE(LoadWaterBody(in, loadedBody));
    }
    ASSERT_NE(loadedBody, nullptr);
    EXPECT_EQ(loadedBody->GetType(), WaterBodyType::OCEAN);
    EXPECT_EQ(loadedBody->GetWaveSimulator()->GetKind(), WaterWaveSimulatorKind::COMPOSITE);
    EXPECT_EQ(loadedBody->GetGeometry()->GetType(), WaterGeometryType::INFINITE_OCEAN_MESH);
    EXPECT_EQ(loadedBody->GetShading().debugView, WaterDebugView::WAVE_PARTICLES);

    WaterCheckpoint cp;
    cp.config.initial     = preset;
    cp.source             = preset;
    cp.target             = preset;
    cp.simulationSeconds  = 12.5;
    cp.sync.synchronized  = true;
    cp.sync.authorityTick = 99;
    cp.tick               = 42;

    std::stringstream cpStream;
    {
        OStreamArchive      outStream(cpStream);
        BinaryOutputArchive out(outStream);
        ASSERT_FALSE(SaveWaterCheckpoint(out, cp));
    }
    WaterCheckpoint loadedCp;
    {
        std::istringstream inRaw(cpStream.str());
        IStreamArchive     inStream(inRaw);
        BinaryInputArchive in(inStream);
        ASSERT_FALSE(LoadWaterCheckpoint(in, loadedCp));
    }
    EXPECT_DOUBLE_EQ(loadedCp.simulationSeconds, 12.5);
    EXPECT_TRUE(loadedCp.sync.synchronized);
    EXPECT_EQ(loadedCp.sync.authorityTick, 99u);
}

TEST(WaterAssets, CorruptedPayloadsAndInvalidEnumBoundsPreserveDestination)
{
    RiverBodyParams riverParams;
    riverParams.flowVelocity = {5.f, 2.f};
    RiverWaterBody river(Uuid::Create(), riverParams, std::make_unique<WaveParticleSimulator>(),
                         std::make_unique<SimpleMeshGeometry>());

    std::stringstream stream;
    {
        OStreamArchive      outStream(stream);
        BinaryOutputArchive out(outStream);
        ASSERT_FALSE(SaveWaterBody(out, river));
    }

    std::string bytes = stream.str();
    ASSERT_GT(bytes.size(), 28u);
    const uint32_t badEnum = static_cast<uint32_t>(WaterBodyType::END);
    std::memcpy(bytes.data() + 24, &badEnum, sizeof(badEnum));

    std::unique_ptr<IWaterBody> target;
    std::istringstream          corruptedRaw(bytes);
    IStreamArchive              corruptedStream(corruptedRaw);
    BinaryInputArchive          in(corruptedStream);
    EXPECT_TRUE(LoadWaterBody(in, target).has_value());
    EXPECT_EQ(target, nullptr);

    std::istringstream emptyRaw;
    IStreamArchive     emptyStream(emptyRaw);
    BinaryInputArchive emptyIn(emptyStream);
    WaterGlobalState   state;
    state.waterLevelOffset = 7.f;
    EXPECT_TRUE(LoadWaterPreset(emptyIn, state).has_value());
    EXPECT_FLOAT_EQ(state.waterLevelOffset, 7.f);
}

TEST(WaterAssets, MetadataRegistersSeparatedTypes)
{
    auto *ctx = SerializationContext::Get();
    EXPECT_NE(ctx->FindType("WaterBodyType"), nullptr);
    EXPECT_NE(ctx->FindType("WaterWaveSimulatorKind"), nullptr);
    EXPECT_NE(ctx->FindType("WaterGeometryType"), nullptr);
    EXPECT_NE(ctx->FindType("WaterDebugView"), nullptr);
    EXPECT_NE(ctx->FindType("GerstnerWaveConfig"), nullptr);
    EXPECT_NE(ctx->FindType("WaveParticleSimulatorConfig"), nullptr);
    EXPECT_NE(ctx->FindType("OceanFftSettings"), nullptr);
    EXPECT_NE(ctx->FindType("OceanBodyParams"), nullptr);
    EXPECT_NE(ctx->FindType("RiverBodyParams"), nullptr);
    EXPECT_NE(ctx->FindType("LakeBodyParams"), nullptr);
    EXPECT_NE(ctx->FindType("WaterfallBodyParams"), nullptr);
    EXPECT_NE(ctx->FindType("WaterConfig"), nullptr);
    EXPECT_NE(ctx->FindType("InfiniteOceanMeshSettings"), nullptr);
    EXPECT_NE(ctx->FindType("SimpleMeshSettings"), nullptr);
    EXPECT_NE(ctx->FindType("CustomMeshSettings"), nullptr);
    EXPECT_NE(ctx->FindType("WaterShadingSettings"), nullptr);

    auto checkEnumRange = [&](std::string_view name, uint64_t expectedEnd, size_t expectedCount) {
        auto *node = ctx->FindType(name);
        ASSERT_NE(node, nullptr) << name;
        ASSERT_TRUE(node->enumRange.has_value()) << name;
        EXPECT_EQ(node->enumRange->first, 0u) << name;
        EXPECT_EQ(node->enumRange->end, expectedEnd) << name;
        EXPECT_EQ(node->enums.size(), expectedCount) << name;
    };
    checkEnumRange("WaterBodyType", static_cast<uint64_t>(WaterBodyType::END), 4u);
    checkEnumRange("WaterWaveSimulatorKind", static_cast<uint64_t>(WaterWaveSimulatorKind::END), 3u);
    checkEnumRange("WaterGeometryType", static_cast<uint64_t>(WaterGeometryType::END), 3u);
    checkEnumRange("WaterDebugView", static_cast<uint64_t>(WaterDebugView::END), 13u);
    checkEnumRange("SwimmingPhase", static_cast<uint64_t>(SwimmingPhase::END), 4u);

    auto checkUuidMember = [&](std::string_view typeName, std::string_view memberName) {
        auto *node = ctx->FindType(typeName);
        ASSERT_NE(node, nullptr) << typeName;
        auto it = node->members.find(memberName);
        ASSERT_NE(it, node->members.end()) << typeName << "::" << memberName;
        ASSERT_NE(it->second.info, nullptr) << typeName << "::" << memberName;
        EXPECT_EQ(it->second.info->registeredId, TypeInfo<Uuid>::RegisteredId()) << typeName << "::" << memberName;
    };
    auto checkTypedAssetMember = [&](std::string_view typeName, std::string_view memberName, std::string_view expectedAssetType) {
        auto *node = ctx->FindType(typeName);
        ASSERT_NE(node, nullptr) << typeName;
        auto it = node->members.find(memberName);
        ASSERT_NE(it, node->members.end()) << typeName << "::" << memberName;
        ASSERT_NE(it->second.info, nullptr) << typeName << "::" << memberName;
        const auto *refInfo = GetAssetRefInfo(it->second.info);
        ASSERT_NE(refInfo, nullptr) << typeName << "::" << memberName;
        EXPECT_EQ(refInfo->assetType, expectedAssetType) << typeName << "::" << memberName;
    };
    checkUuidMember("CustomMeshSettings", "meshAsset");
    checkTypedAssetMember("RiverWaterComponentData", "customMeshAsset", "AuroraMesh");
    checkTypedAssetMember("RiverWaterComponentData", "flowMapAsset", "AuroraTexture");
    checkTypedAssetMember("WaterfallWaterComponentData", "customMeshAsset", "AuroraMesh");
    checkTypedAssetMember("WaterfallWaterComponentData", "flowMapAsset", "AuroraTexture");
}

TEST(WaterAssets, V3BodiesWithQuadtreeCustomMeshAndModelMatrixRoundTrip)
{
    InfiniteOceanMeshSettings oceanGeomCfg;
    oceanGeomCfg.worldExtent       = 8192.f;
    oceanGeomCfg.lodLevels         = 7u;
    oceanGeomCfg.patchSubdivisions = 32u;
    oceanGeomCfg.lodSplitRatio     = 2.75f;
    oceanGeomCfg.followCameraXZ    = false;

    WaterShadingSettings oceanShading;
    oceanShading.debugView = WaterDebugView::FLOW_VELOCITY;
    OceanWaterBody oceanBody(Uuid::Create(), OceanBodyParams{}, std::make_unique<GerstnerWaveSimulator>(),
                             std::make_unique<InfiniteOceanGeometry>(oceanGeomCfg), oceanShading);

    Transform riverTrs;
    riverTrs.translation = {45.f, 2.5f, -18.f};
    riverTrs.scale       = {1.5f, 1.f, 2.f};
    riverTrs.rotation    = Quaternion(0.5f, Vector3{0.f, 1.f, 0.f});
    const Uuid riverMesh = Uuid::Create();
    const Uuid riverFlow = Uuid::Create();
    RiverBodyParams riverParams;
    riverParams.customMeshAsset = riverMesh;
    riverParams.flowMapAsset    = riverFlow;
    riverParams.flowMapStrength = 0.85f;
    riverParams.flowUvScale     = 3.25f;
    riverParams.modelMatrix     = riverTrs.ToMatrix();
    RiverWaterBody riverBody(Uuid::Create(), riverParams, std::make_unique<WaveParticleSimulator>(),
                             std::make_unique<CustomMeshGeometry>(CustomMeshSettings{riverMesh, SimpleMeshSettings{10u, 12u, false}}));

    Transform wfTrs;
    wfTrs.translation = {-25.f, 8.f, 12.f};
    const Uuid wfMesh = Uuid::Create();
    const Uuid wfFlow = Uuid::Create();
    WaterfallBodyParams wfParams;
    wfParams.customMeshAsset = wfMesh;
    wfParams.flowMapAsset    = wfFlow;
    wfParams.flowMapStrength = 0.7f;
    wfParams.flowUvScale     = 2.1f;
    wfParams.modelMatrix     = wfTrs.ToMatrix();
    WaterfallWaterBody wfBody(Uuid::Create(), wfParams, std::make_unique<WaveParticleSimulator>(),
                              std::make_unique<CustomMeshGeometry>(CustomMeshSettings{wfMesh, SimpleMeshSettings{6u, 8u, true}}));

    auto roundTrip = [](const IWaterBody &inBody) -> std::unique_ptr<IWaterBody> {
        std::stringstream ss;
        {
            OStreamArchive      os(ss);
            BinaryOutputArchive out(os);
            EXPECT_FALSE(SaveWaterBody(out, inBody));
        }
        std::unique_ptr<IWaterBody> loaded;
        {
            std::istringstream isRaw(ss.str());
            IStreamArchive     is(isRaw);
            BinaryInputArchive in(is);
            EXPECT_FALSE(LoadWaterBody(in, loaded));
        }
        return loaded;
    };

    const auto loadedOcean = roundTrip(oceanBody);
    ASSERT_NE(loadedOcean, nullptr);
    EXPECT_EQ(loadedOcean->GetShading().debugView, WaterDebugView::FLOW_VELOCITY);
    const auto *loadedOceanGeom = static_cast<const InfiniteOceanGeometry *>(loadedOcean->GetGeometry());
    EXPECT_FLOAT_EQ(loadedOceanGeom->GetSettings().worldExtent, 8192.f);
    EXPECT_EQ(loadedOceanGeom->GetSettings().lodLevels, 7u);
    EXPECT_EQ(loadedOceanGeom->GetSettings().patchSubdivisions, 32u);
    EXPECT_FLOAT_EQ(loadedOceanGeom->GetSettings().lodSplitRatio, 2.75f);
    EXPECT_FALSE(loadedOceanGeom->GetSettings().followCameraXZ);

    const auto loadedRiver = roundTrip(riverBody);
    ASSERT_NE(loadedRiver, nullptr);
    EXPECT_EQ(loadedRiver->GetGeometry()->GetType(), WaterGeometryType::CUSTOM_MESH);
    const auto &loadedRiverParams = static_cast<const RiverWaterBody &>(*loadedRiver).GetParams();
    EXPECT_EQ(loadedRiverParams.customMeshAsset, riverMesh);
    EXPECT_EQ(loadedRiverParams.flowMapAsset, riverFlow);
    EXPECT_FLOAT_EQ(loadedRiverParams.flowMapStrength, 0.85f);
    EXPECT_FLOAT_EQ(loadedRiverParams.flowUvScale, 3.25f);
    for (uint32_t i = 0; i < 16u; ++i) {
        EXPECT_FLOAT_EQ(loadedRiverParams.modelMatrix.v[i], riverParams.modelMatrix.v[i]);
    }
    const auto *loadedRiverGeom = static_cast<const CustomMeshGeometry *>(loadedRiver->GetGeometry());
    EXPECT_EQ(loadedRiverGeom->GetSettings().meshAsset, riverMesh);
    EXPECT_EQ(loadedRiverGeom->GetSettings().fallback.tessX, 10u);
    EXPECT_EQ(loadedRiverGeom->GetSettings().fallback.tessZ, 12u);
    EXPECT_FALSE(loadedRiverGeom->GetSettings().fallback.doubleSided);

    const auto loadedWf = roundTrip(wfBody);
    ASSERT_NE(loadedWf, nullptr);
    const auto &loadedWfParams = static_cast<const WaterfallWaterBody &>(*loadedWf).GetParams();
    EXPECT_EQ(loadedWfParams.customMeshAsset, wfMesh);
    EXPECT_EQ(loadedWfParams.flowMapAsset, wfFlow);
    EXPECT_FLOAT_EQ(loadedWfParams.flowMapStrength, 0.7f);
    EXPECT_FLOAT_EQ(loadedWfParams.flowUvScale, 2.1f);
    for (uint32_t i = 0; i < 16u; ++i) {
        EXPECT_FLOAT_EQ(loadedWfParams.modelMatrix.v[i], wfParams.modelMatrix.v[i]);
    }
}

TEST(WaterAssets, VersionMismatchAndCorruptDebugViewAreRejected)
{
    WaterGlobalState preset;
    preset.waterLevelOffset = 2.f;
    std::stringstream presetSs;
    {
        OStreamArchive      os(presetSs);
        BinaryOutputArchive out(os);
        ASSERT_FALSE(SaveWaterPreset(out, preset));
    }
    std::string presetBytes = presetSs.str();
    ASSERT_GE(presetBytes.size(), 8u);
    const uint32_t oldVersion = 2u;
    std::memcpy(presetBytes.data() + 4, &oldVersion, sizeof(oldVersion));
    WaterGlobalState preservedPreset;
    preservedPreset.waterLevelOffset = 9.f;
    {
        std::istringstream isRaw(presetBytes);
        IStreamArchive     is(isRaw);
        BinaryInputArchive in(is);
        EXPECT_TRUE(LoadWaterPreset(in, preservedPreset).has_value());
    }
    EXPECT_FLOAT_EQ(preservedPreset.waterLevelOffset, 9.f);

    RiverWaterBody river(Uuid::Create(), RiverBodyParams{}, std::make_unique<WaveParticleSimulator>(),
                         std::make_unique<SimpleMeshGeometry>());
    std::stringstream bodySs;
    {
        OStreamArchive      os(bodySs);
        BinaryOutputArchive out(os);
        ASSERT_FALSE(SaveWaterBody(out, river));
    }
    std::string bodyBytes = bodySs.str();
    ASSERT_GE(bodyBytes.size(), 8u);
    std::memcpy(bodyBytes.data() + 4, &oldVersion, sizeof(oldVersion));
    std::unique_ptr<IWaterBody> loadedBody;
    {
        std::istringstream isRaw(bodyBytes);
        IStreamArchive     is(isRaw);
        BinaryInputArchive in(is);
        EXPECT_TRUE(LoadWaterBody(in, loadedBody).has_value());
    }
    EXPECT_EQ(loadedBody, nullptr);

    // Corrupt trailing WaterDebugView in shading to WaterDebugView::END.
    std::string badDebugBytes = bodySs.str();
    ASSERT_GE(badDebugBytes.size(), sizeof(uint32_t));
    const uint32_t badDebug = static_cast<uint32_t>(WaterDebugView::END);
    std::memcpy(badDebugBytes.data() + badDebugBytes.size() - sizeof(uint32_t), &badDebug, sizeof(badDebug));
    {
        std::istringstream isRaw(badDebugBytes);
        IStreamArchive     is(isRaw);
        BinaryInputArchive in(is);
        EXPECT_TRUE(LoadWaterBody(in, loadedBody).has_value());
    }
    EXPECT_EQ(loadedBody, nullptr);

    WaterCheckpoint cp;
    std::stringstream cpSs;
    {
        OStreamArchive      os(cpSs);
        BinaryOutputArchive out(os);
        ASSERT_FALSE(SaveWaterCheckpoint(out, cp));
    }
    std::string cpBytes = cpSs.str();
    ASSERT_GE(cpBytes.size(), 8u);
    std::memcpy(cpBytes.data() + 4, &oldVersion, sizeof(oldVersion));
    WaterCheckpoint loadedCp;
    loadedCp.tick = 123u;
    {
        std::istringstream isRaw(cpBytes);
        IStreamArchive     is(isRaw);
        BinaryInputArchive in(is);
        EXPECT_TRUE(LoadWaterCheckpoint(in, loadedCp).has_value());
    }
    EXPECT_EQ(loadedCp.tick, 123u);
}

TEST(WaterAssets, V4OceanFftAndSyncStateBinaryRoundTripAndCorruptionRejection)
{
    OceanBodyParams oceanParams;
    oceanParams.fft.enabled           = true;
    oceanParams.fft.fetchMeters       = 120000.f;
    oceanParams.fft.amplitudeScale    = 1.65f;
    oceanParams.fft.choppiness        = 1.25f;
    oceanParams.fft.foamScale         = 3.4f;
    oceanParams.fft.cascadeLengths    = {420.f, 88.f, 16.f};
    oceanParams.fft.cascadeAmpBoosts  = {2.0f, 1.4f, 0.85f};
    oceanParams.fft.cascadeChopScales = {1.5f, 1.3f, 1.1f};
    oceanParams.fft.cascadeFoamBiases = {0.95f, 0.82f, 0.72f};
    oceanParams.fft.cascadeDirAligns  = {0.8f, 0.5f, 0.2f};
    oceanParams.fft.cascadeSeeds      = {111u, 222u, 333u};

    OceanWaterBody oceanBody(Uuid::Create(), oceanParams, std::make_unique<GerstnerWaveSimulator>(),
                             std::make_unique<InfiniteOceanGeometry>());
    std::stringstream bodySs;
    {
        OStreamArchive      os(bodySs);
        BinaryOutputArchive out(os);
        ASSERT_FALSE(SaveWaterBody(out, oceanBody));
    }
    std::unique_ptr<IWaterBody> loadedBody;
    {
        std::istringstream isRaw(bodySs.str());
        IStreamArchive     is(isRaw);
        BinaryInputArchive in(is);
        ASSERT_FALSE(LoadWaterBody(in, loadedBody));
    }
    ASSERT_NE(loadedBody, nullptr);
    const auto &loadedFft = static_cast<const OceanWaterBody &>(*loadedBody).GetParams().fft;
    EXPECT_TRUE(loadedFft.enabled);
    EXPECT_FLOAT_EQ(loadedFft.fetchMeters, 120000.f);
    EXPECT_FLOAT_EQ(loadedFft.amplitudeScale, 1.65f);
    EXPECT_FLOAT_EQ(loadedFft.cascadeLengths[0], 420.f);
    EXPECT_EQ(loadedFft.cascadeSeeds[2], 333u);

    // Build a full multi-body WaterSessionSyncState with custom oceanFft, WaveParticle records, and externalWind.
    WaterSessionSyncState sync;
    sync.clock.wavePhaseSeconds  = 7.5;
    sync.clock.simulationSeconds = 12.25;
    sync.clock.timeScale         = 1.25;
    sync.clock.authorityTick     = 48;
    sync.clock.clockRevision     = 3;
    sync.clock.paused            = false;
    sync.source.wind             = {2.f, 0.f, 1.f};
    sync.target.wind             = {5.f, 0.f, -2.f};
    sync.transitionStart         = 10.0;
    sync.transitionDuration      = 4.0;
    sync.externalWind            = Vector3{6.f, 0.f, 3.f};
    sync.capability              = {true, false};

    WaterBodySyncState oceanSync;
    oceanSync.bodyId     = Uuid::Create();
    oceanSync.bodyType   = WaterBodyType::OCEAN;
    oceanSync.capability = {true, false};
    oceanSync.oceanFft   = oceanParams.fft;
    WaterWaveSimulatorSyncState compWave;
    compWave.kind       = WaterWaveSimulatorKind::COMPOSITE;
    compWave.capability = {true, false};
    WaterWaveSimulatorSyncState gChild;
    gChild.kind       = WaterWaveSimulatorKind::GERSTNER;
    gChild.capability = {true, false};
    gChild.gerstner   = GerstnerWaveConfig{};
    WaterWaveSimulatorSyncState wpChild;
    wpChild.kind       = WaterWaveSimulatorKind::WAVE_PARTICLE;
    wpChild.capability = {true, false};
    WaveParticleSyncState wpState;
    wpState.nextParticleId = 4u;
    wpState.particles.push_back({3u, {4.f, -5.f}, {1.f, 0.f}, 0.6f, 5.f, 4.5f, 3.f, 7.0});
    wpChild.waveParticles = std::move(wpState);
    compWave.children     = {gChild, wpChild};
    oceanSync.wave        = std::move(compWave);
    sync.bodies.push_back(std::move(oceanSync));

    std::stringstream syncSs;
    {
        OStreamArchive      os(syncSs);
        BinaryOutputArchive out(os);
        ASSERT_FALSE(SaveWaterSyncState(out, sync));
    }
    WaterSessionSyncState loadedSync;
    {
        std::istringstream isRaw(syncSs.str());
        IStreamArchive     is(isRaw);
        BinaryInputArchive in(is);
        ASSERT_FALSE(LoadWaterSyncState(in, loadedSync));
    }
    EXPECT_DOUBLE_EQ(loadedSync.clock.wavePhaseSeconds, 7.5);
    ASSERT_TRUE(loadedSync.externalWind.has_value());
    EXPECT_FLOAT_EQ(loadedSync.externalWind->x, 6.f);
    ASSERT_EQ(loadedSync.bodies.size(), 1u);
    ASSERT_TRUE(loadedSync.bodies[0].oceanFft.has_value());
    EXPECT_FLOAT_EQ(loadedSync.bodies[0].oceanFft->amplitudeScale, 1.65f);
    ASSERT_TRUE(loadedSync.bodies[0].wave.has_value());
    ASSERT_EQ(loadedSync.bodies[0].wave->children.size(), 2u);
    ASSERT_TRUE(loadedSync.bodies[0].wave->children[1].waveParticles.has_value());
    EXPECT_EQ(loadedSync.bodies[0].wave->children[1].waveParticles->particles.size(), 1u);
    EXPECT_EQ(loadedSync.bodies[0].wave->children[1].waveParticles->particles[0].particleId, 3u);

    // Reject v3 version mismatch, truncation, and preserve destination out.
    WaterSessionSyncState preserved;
    preserved.clock.authorityTick = 999u;
    std::string badVer            = syncSs.str();
    const uint32_t v3             = 3u;
    std::memcpy(badVer.data() + 4, &v3, sizeof(v3));
    {
        std::istringstream isRaw(badVer);
        IStreamArchive     is(isRaw);
        BinaryInputArchive in(is);
        EXPECT_TRUE(LoadWaterSyncState(in, preserved).has_value());
    }
    EXPECT_EQ(preserved.clock.authorityTick, 999u);

    std::string truncated = syncSs.str();
    truncated.resize(truncated.size() / 2u);
    {
        std::istringstream isRaw(truncated);
        IStreamArchive     is(isRaw);
        BinaryInputArchive in(is);
        EXPECT_TRUE(LoadWaterSyncState(in, preserved).has_value());
    }
    EXPECT_EQ(preserved.clock.authorityTick, 999u);
    EXPECT_NE(SerializationContext::Get()->FindType("WaterWakeSettings"), nullptr);
}

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    RegisterWaterMetadata(SerializationContext::Get());
    return RUN_ALL_TESTS();
}
