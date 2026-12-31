//
// Created on 2026/12/29.
//

#include "CoreTestHelpers.h"

#include <core/archive/MemoryStreamArchive.h>
#include <core/math/Vector4.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <framework/asset/Asset.h>
#include <framework/serialization/Any.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <particle/ParticleCompiled.h>
#include <particle/ParticleCompiler.h>
#include <particle/ParticleSystemDesc.h>
#include <particle/assets/ParticleEffectAsset.h>
#include <particle/world/ParticleWorldConfig.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using namespace sky;
using namespace sky::particle;

namespace {

    ParticleEffectAssetData MakeRichValidParticleAsset()
    {
        ParticleSystemDesc desc;
        desc.settings.fixedBounds = {{-5.f, -2.f, -5.f}, {5.f, 10.f, 5.f}};
        desc.userParameters.push_back(
            ParticleUserParamDesc{Name("intensity"), ParticleUserParamType::FLOAT, 1.25f, Vector3{0.f, 0.f, 0.f}, Color{1.f, 1.f, 1.f, 1.f}, false});

        auto sparks      = MakeParticleEmitterPreset(ParticlePresetKind::SPARKS, Name("sparks"));
        sparks.simTarget = ParticleSimTarget::CPU;
        sparks.simSpace  = ParticleSimSpace::WORLD;
        sparks.capacity  = 128u;

        // Ensure LUT rows, bursts, dynamic bindings, sub-emitters, and signal rules are all populated.
        SpawnBurstOp burstOp;
        burstOp.time     = 0.1f;
        burstOp.countMin = 8u;
        burstOp.countMax = 12u;
        sparks.emitterUpdate.push_back(ParticleStageOpNode{Name("burst"), true, burstOp});

        SizeOverLifeOp sizeLutOp;
        sizeLutOp.curve = MakeScalarCurve({{0.f, 0.25f}, {0.5f, 1.0f}, {1.f, 0.1f}});
        sparks.solverUpdate.push_back(ParticleStageOpNode{Name("sizeLut"), true, sizeLutOp});

        WindForceOp wind;
        wind.velocity.mode      = ParticleParamMode::CONSTANT;
        wind.velocity.constant  = Vector3{1.f, 0.f, -0.5f};
        sparks.solverUpdate.push_back(ParticleStageOpNode{Name("wind"), true, wind});

        auto smoke    = MakeParticleEmitterPreset(ParticlePresetKind::SOFT_SMOKE, Name("smoke"));
        smoke.capacity = 64u;

        sparks.subEmitters.push_back(ParticleSubEmitterRule{Name("smoke"), ParticleEventTrigger::ON_DEATH, 2u, 1.f, 0.4f, true, 0.5f});

        ParticleEmitterSignalRule sig;
        sig.trigger     = ParticleSignalTrigger::ON_BURST;
        sig.tag         = Name("sfx.spark_burst");
        sig.payloadJson = R"({"gain":0.8})";
        sparks.signals.push_back(sig);

        desc.emitters.push_back(std::move(sparks));
        desc.emitters.push_back(std::move(smoke));

        const auto compiled = CompileParticleSystem(desc);
        EXPECT_TRUE(compiled.succeeded);
        EXPECT_TRUE(compiled.diagnostics.empty());

        ParticleEffectAssetData built;
        built.version    = 1u;
        built.sourceHash = uint64_t{0xABCDEF0123456789u};
        built.system     = compiled.system;
        built.valid      = compiled.succeeded;

        OMemoryArchive      outMem;
        BinaryOutputArchive out(outMem);
        built.Save(out);
        EXPECT_TRUE(out.IsValid());

        IMemoryArchive          inMem(outMem.Data(), outMem.Size());
        BinaryInputArchive      in(inMem);
        ParticleEffectAssetData loaded;
        loaded.Load(in);
        EXPECT_TRUE(in.IsValid());
        EXPECT_TRUE(loaded.IsLoadValid());
        return loaded;
    }

    std::vector<uint8_t> SerializeParticleAsset(const ParticleEffectAssetData &data)
    {
        OMemoryArchive      outMem;
        BinaryOutputArchive out(outMem);
        data.Save(out);
        EXPECT_TRUE(out.IsValid());
        const auto *raw = reinterpret_cast<const uint8_t *>(outMem.Data());
        return std::vector<uint8_t>(raw, raw + outMem.Size());
    }

    void ExpectParticleAssetUnchanged(const ParticleEffectAssetData &actual, const ParticleEffectAssetData &expected)
    {
        EXPECT_EQ(actual.valid, expected.valid);
        EXPECT_EQ(actual.IsLoadValid(), expected.IsLoadValid());
        EXPECT_EQ(actual.version, expected.version);
        EXPECT_EQ(actual.sourceHash, expected.sourceHash);
        EXPECT_EQ(actual.system.schemaVersion, expected.system.schemaVersion);
        EXPECT_EQ(actual.system.hash, expected.system.hash);
        ASSERT_EQ(actual.system.userParameters.size(), expected.system.userParameters.size());
        ASSERT_EQ(actual.system.emitters.size(), expected.system.emitters.size());
        for (size_t i = 0u; i < expected.system.emitters.size(); ++i) {
            const auto &ae = actual.system.emitters[i];
            const auto &ee = expected.system.emitters[i];
            EXPECT_EQ(ae.hash, ee.hash);
            EXPECT_EQ(ae.name, ee.name);
            EXPECT_EQ(ae.capacity, ee.capacity);
            EXPECT_EQ(ae.control.bursts.size(), ee.control.bursts.size());
            EXPECT_EQ(ae.opStream.size(), ee.opStream.size());
            EXPECT_EQ(ae.paramArena.size(), ee.paramArena.size());
            EXPECT_EQ(ae.dynamicBindings.size(), ee.dynamicBindings.size());
            EXPECT_EQ(ae.lutAtlas.rowCount, ee.lutAtlas.rowCount);
            EXPECT_EQ(ae.lutAtlas.texels.size(), ee.lutAtlas.texels.size());
            EXPECT_EQ(ae.renderers.size(), ee.renderers.size());
            EXPECT_EQ(ae.subEmitters.size(), ee.subEmitters.size());
            EXPECT_EQ(ae.signals.size(), ee.signals.size());
        }
    }

    bool LocateDeltaUint32Offset(const std::vector<uint8_t> &bytesA,
                                 const std::vector<uint8_t> &bytesB,
                                 uint32_t                    expectedDelta,
                                 size_t                     &outOffset)
    {
        size_t firstDiff = 0u;
        if (!sky_test::FindFirstDiffOffset(bytesA, bytesB, firstDiff)) {
            return false;
        }
        const size_t minStart = firstDiff >= 3u ? firstDiff - 3u : 0u;
        for (size_t candidate = firstDiff + 1u; candidate-- > minStart;) {
            if (candidate + sizeof(uint32_t) > bytesA.size() || candidate + sizeof(uint32_t) > bytesB.size()) {
                continue;
            }
            if (candidate > 0u && std::memcmp(bytesA.data(), bytesB.data(), candidate) != 0) {
                continue;
            }
            uint32_t valA = 0u;
            uint32_t valB = 0u;
            std::memcpy(&valA, bytesA.data() + candidate, sizeof(uint32_t));
            std::memcpy(&valB, bytesB.data() + candidate, sizeof(uint32_t));
            if (valB == valA + expectedDelta) {
                outOffset = candidate;
                return true;
            }
        }
        return false;
    }

    void ExpectTruncatedHugeCountsRejectedAndPreserved(const ParticleEffectAssetData &baseline,
                                                       const std::vector<uint8_t>    &baselineBytes,
                                                       size_t                         countOffset,
                                                       const char                    *fieldLabel)
    {
        for (const uint32_t hugeCount : {4096u, 65536u, 0x10000000u, 0x7FFFFFFFu, UINT32_MAX}) {
            std::vector<uint8_t> truncated(
                baselineBytes.begin(), baselineBytes.begin() + static_cast<ptrdiff_t>(countOffset + sizeof(uint32_t)));
            std::memcpy(truncated.data() + countOffset, &hugeCount, sizeof(uint32_t));
            // Keep only 4 trailing bytes in IMemoryArchive so unguarded pre-allocations fail immediately.
            truncated.resize(truncated.size() + 4u, 0x3Cu);

            ParticleEffectAssetData target = baseline;
            IMemoryArchive          inMem(reinterpret_cast<const char *>(truncated.data()), truncated.size());
            BinaryInputArchive      in(inMem);
            target.Load(in);

            EXPECT_FALSE(in.IsValid()) << fieldLabel << " count=" << hugeCount;
            ExpectParticleAssetUnchanged(target, baseline);
        }
    }

} // namespace

TEST(Round2ParticleLoadBlindTest, ParticlePersistentWorldSubSystemSchemaAcceptsEmptyAndValidatesTypedConfigs)
{
    const auto schema = WorldSubSystemRegistry::Get().GetPersistentSchema(Name("Particle"), false);
    ASSERT_NE(schema, nullptr);
    ASSERT_NE(schema->configType, nullptr);
    EXPECT_EQ(schema->configType, TypeInfoObj<ParticleWorldConfig>::Get()->RtInfo());
    ASSERT_TRUE(static_cast<bool>(schema->validate));

    // Empty Any{} must validate cleanly using default ParticleWorldConfig for headless/runtime parity.
    std::string err = "stale error";
    EXPECT_TRUE(schema->validate(Any{}, err)) << err;
    EXPECT_TRUE(err.empty());

    EXPECT_TRUE(schema->validate(Any(ParticleWorldConfig{}), err)) << err;
    EXPECT_FALSE(schema->validate(Any(uint32_t{7u}), err));
    EXPECT_FALSE(err.empty());

    ParticleWorldConfig badCfg;
    badCfg.maxParticles = 0u;
    EXPECT_FALSE(schema->validate(Any(badCfg), err));
}

TEST(Round2ParticleLoadBlindTest, TruncatedStreamsClaimingHugeBurstOpArenaAndLutCountsInvalidateAndPreserveState)
{
    const auto baseline      = MakeRichValidParticleAsset();
    const auto baselineBytes = SerializeParticleAsset(baseline);
    ASSERT_FALSE(baseline.system.emitters.empty());

    // 1. Huge burstCount with 4 bytes remaining.
    {
        auto withExtraBurst = baseline;
        withExtraBurst.system.emitters[0].control.bursts.push_back(CompiledBurstEntry{0.5f, 4u, 4u, 1u, 0.f, 1.f});
        size_t burstCountOffset = 0u;
        ASSERT_TRUE(LocateDeltaUint32Offset(baselineBytes, SerializeParticleAsset(withExtraBurst), 1u, burstCountOffset));
        ExpectTruncatedHugeCountsRejectedAndPreserved(baseline, baselineBytes, burstCountOffset, "burstCount");
    }

    // 2. Huge opCount (opStream) with 4 bytes remaining.
    {
        auto withExtraOp = baseline;
        withExtraOp.system.emitters[0].opStream.push_back(GpuStageOp{});
        size_t opCountOffset = 0u;
        ASSERT_TRUE(LocateDeltaUint32Offset(baselineBytes, SerializeParticleAsset(withExtraOp), 1u, opCountOffset));
        ExpectTruncatedHugeCountsRejectedAndPreserved(baseline, baselineBytes, opCountOffset, "opCount");
    }

    // 3. Huge arenaCount (paramArena) with 4 bytes remaining.
    {
        auto withExtraArena = baseline;
        withExtraArena.system.emitters[0].paramArena.push_back(Vector4{1.f, 2.f, 3.f, 4.f});
        size_t arenaCountOffset = 0u;
        ASSERT_TRUE(LocateDeltaUint32Offset(baselineBytes, SerializeParticleAsset(withExtraArena), 1u, arenaCountOffset));
        ExpectTruncatedHugeCountsRejectedAndPreserved(baseline, baselineBytes, arenaCountOffset, "arenaCount");
    }

    // 4. Huge dynamicBindings count with 4 bytes remaining.
    {
        auto withExtraBinding = baseline;
        withExtraBinding.system.emitters[0].dynamicBindings.push_back(DynamicParamBinding{});
        size_t bindingCountOffset = 0u;
        ASSERT_TRUE(LocateDeltaUint32Offset(baselineBytes, SerializeParticleAsset(withExtraBinding), 1u, bindingCountOffset));
        ExpectTruncatedHugeCountsRejectedAndPreserved(baseline, baselineBytes, bindingCountOffset, "dynamicBindingCount");
    }

    // 5. Huge LUT rowCount / texelCount with only a few bytes remaining.
    {
        auto withExtraLutTexel = baseline;
        withExtraLutTexel.system.emitters[0].lutAtlas.texels.push_back(Vector4{0.f, 0.f, 0.f, 1.f});
        size_t lutTexelCountOffset = 0u;
        if (LocateDeltaUint32Offset(baselineBytes, SerializeParticleAsset(withExtraLutTexel), 1u, lutTexelCountOffset)) {
            ExpectTruncatedHugeCountsRejectedAndPreserved(baseline, baselineBytes, lutTexelCountOffset, "lutTexelCount");
        }

        auto withExtraLutRow  = baseline;
        auto &lut             = withExtraLutRow.system.emitters[0].lutAtlas;
        lut.rowCount         += 1u;
        lut.texels.resize(static_cast<size_t>(lut.width) * lut.rowCount, Vector4{0.5f, 0.5f, 0.5f, 1.f});
        size_t lutRowCountOffset = 0u;
        ASSERT_TRUE(LocateDeltaUint32Offset(baselineBytes, SerializeParticleAsset(withExtraLutRow), 1u, lutRowCountOffset));
        ExpectTruncatedHugeCountsRejectedAndPreserved(baseline, baselineBytes, lutRowCountOffset, "lutRowCount");
    }

    // 6. Huge userParameters, emitters, renderer paramBlock, subEmitters, and signals counts with 4 bytes remaining.
    {
        auto withExtraUserParam = baseline;
        withExtraUserParam.system.userParameters.push_back(
            ParticleUserParamDesc{Name("extra"), ParticleUserParamType::FLOAT, 0.f, Vector3{}, Color{}, false});
        size_t userParamOffset = 0u;
        ASSERT_TRUE(LocateDeltaUint32Offset(baselineBytes, SerializeParticleAsset(withExtraUserParam), 1u, userParamOffset));
        ExpectTruncatedHugeCountsRejectedAndPreserved(baseline, baselineBytes, userParamOffset, "userParamCount");
    }

    {
        auto withExtraEmitter = baseline;
        withExtraEmitter.system.emitters.push_back(baseline.system.emitters.back());
        size_t emitterCountOffset = 0u;
        ASSERT_TRUE(LocateDeltaUint32Offset(baselineBytes, SerializeParticleAsset(withExtraEmitter), 1u, emitterCountOffset));
        ExpectTruncatedHugeCountsRejectedAndPreserved(baseline, baselineBytes, emitterCountOffset, "emitterCount");
    }

    if (!baseline.system.emitters[0].renderers.empty()) {
        auto withExtraRendererParam = baseline;
        withExtraRendererParam.system.emitters[0].renderers[0].paramBlock.push_back(Vector4{1.f, 1.f, 1.f, 1.f});
        size_t paramBlockOffset = 0u;
        ASSERT_TRUE(LocateDeltaUint32Offset(baselineBytes, SerializeParticleAsset(withExtraRendererParam), 1u, paramBlockOffset));
        ExpectTruncatedHugeCountsRejectedAndPreserved(baseline, baselineBytes, paramBlockOffset, "rendererParamBlockCount");
    }

    {
        auto withExtraSubEmitter = baseline;
        withExtraSubEmitter.system.emitters[0].subEmitters.push_back(CompiledSubEmitterRule{});
        size_t subEmitterOffset = 0u;
        ASSERT_TRUE(LocateDeltaUint32Offset(baselineBytes, SerializeParticleAsset(withExtraSubEmitter), 1u, subEmitterOffset));
        ExpectTruncatedHugeCountsRejectedAndPreserved(baseline, baselineBytes, subEmitterOffset, "subEmitterCount");
    }

    {
        auto withExtraSignal = baseline;
        withExtraSignal.system.emitters[0].signals.push_back(CompiledSignalRule{});
        size_t signalOffset = 0u;
        ASSERT_TRUE(LocateDeltaUint32Offset(baselineBytes, SerializeParticleAsset(withExtraSignal), 1u, signalOffset));
        ExpectTruncatedHugeCountsRejectedAndPreserved(baseline, baselineBytes, signalOffset, "signalCount");
    }
}
