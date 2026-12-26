//
// Created on 2026/12/22.
//

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <gtest/gtest.h>
#include <limits>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>
#include <water/WaterIntegration.h>
#include <water/WaterPhysics.h>
#include <water/WaterRendering.h>
#include <water/WaterSnapshot.h>
#include <water/WaterSync.h>
#include <water/body/OceanAnomaly.h>
#include <water/body/OceanWaterBody.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/wave/CompositeWaveSimulator.h>
#include <water/wave/GerstnerWaveSimulator.h>
#include <water/wave/WaveParticleSimulator.h>

using namespace sky;
using namespace sky::water;

namespace {
    OceanWhirlpoolFeature MakeValidWhirlpool(const Vector2 &center = {},
                                             WhirlpoolMode  mode   = WhirlpoolMode::POLAR_FUNNEL,
                                             bool           enabled = true)
    {
        OceanWhirlpoolFeature f;
        f.enabled         = enabled;
        f.mode            = mode;
        f.centerXZ        = center;
        f.outerRadius     = 32.f;
        f.coreRadius      = 3.5f;
        f.seamRadiusRatio = 0.78f;
        f.tangentialSpeed = 8.f;
        f.inflowSpeed     = 2.f;
        f.drawdownDepth   = 6.f;
        f.spiralArms      = 4u;
        f.spiralTwist     = 2.5f;
        f.spiralWaveAmp   = 0.35f;
        f.foamIntensity   = 0.85f;
        f.throatMist      = 0.65f;
        f.seed            = 1u;
        return f;
    }

    OceanBreakingWaveFeature MakeValidBreakingWave(const Vector2 &center = {}, bool enabled = true)
    {
        OceanBreakingWaveFeature b;
        b.enabled          = enabled;
        b.mode             = BreakingWaveMode::PLUNGING_RIBBON;
        b.centerXZ         = center;
        b.directionXZ      = {1.f, 0.f};
        b.crestLength      = 36.f;
        b.wavelength       = 18.f;
        b.waveHeight       = 4.5f;
        b.curlStrength     = 0.85f;
        b.barrelThickness  = 0.65f;
        b.phase            = 0.5f;
        b.cycleDuration    = 8.f;
        b.phaseOffset      = 0.f;
        b.autoLoop         = true;
        b.foamIntensity    = 0.9f;
        b.sprayIntensity   = 0.75f;
        b.trailLength      = 14.f;
        b.emitImpactRipple = false;
        return b;
    }

    bool IsFiniteVec3(const Vector3 &v) noexcept
    {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    }

    bool IsFiniteVec2(const Vector2 &v) noexcept
    {
        return std::isfinite(v.x) && std::isfinite(v.y);
    }
} // namespace

TEST(WaterAnomaly, ContractsDefaultsLimitsAndEnumSentinelsMatchSpec)
{
    EXPECT_EQ(WaterStateLimits::MAX_OCEAN_WHIRLPOOLS, 4u);
    EXPECT_EQ(WaterStateLimits::MAX_OCEAN_BREAKING_WAVES, 8u);

    EXPECT_EQ(static_cast<uint32_t>(BreakingWaveMode::SPILLING), 0u);
    EXPECT_EQ(static_cast<uint32_t>(BreakingWaveMode::PLUNGING_RIBBON), 1u);
    EXPECT_EQ(static_cast<uint32_t>(BreakingWaveMode::END), 2u);

    EXPECT_EQ(static_cast<uint32_t>(WhirlpoolMode::HEIGHTFIELD), 0u);
    EXPECT_EQ(static_cast<uint32_t>(WhirlpoolMode::POLAR_FUNNEL), 1u);
    EXPECT_EQ(static_cast<uint32_t>(WhirlpoolMode::END), 2u);

    EXPECT_EQ(static_cast<uint32_t>(WaterAnomalyEmitterKind::BREAKING_LIP), 0u);
    EXPECT_EQ(static_cast<uint32_t>(WaterAnomalyEmitterKind::BREAKING_IMPACT), 1u);
    EXPECT_EQ(static_cast<uint32_t>(WaterAnomalyEmitterKind::WHIRLPOOL_RIM), 2u);
    EXPECT_EQ(static_cast<uint32_t>(WaterAnomalyEmitterKind::WHIRLPOOL_THROAT), 3u);
    EXPECT_EQ(static_cast<uint32_t>(WaterAnomalyEmitterKind::END), 4u);

    EXPECT_EQ(static_cast<uint32_t>(WaterDebugView::ANOMALY_PATCHES), 12u);
    EXPECT_EQ(static_cast<uint32_t>(WaterDebugView::END), 13u);
    EXPECT_NE(std::string_view(WaterDebugViewLabel(WaterDebugView::ANOMALY_PATCHES)), "Unknown");
    EXPECT_EQ(ParseWaterDebugViewName("anomaly_patches"), WaterDebugView::ANOMALY_PATCHES);

    OceanWhirlpoolFeature wp;
    EXPECT_FALSE(wp.enabled);
    EXPECT_EQ(wp.mode, WhirlpoolMode::POLAR_FUNNEL);
    EXPECT_FLOAT_EQ(wp.centerXZ.x, 0.f);
    EXPECT_FLOAT_EQ(wp.centerXZ.y, 0.f);
    EXPECT_FLOAT_EQ(wp.outerRadius, 32.f);
    EXPECT_FLOAT_EQ(wp.coreRadius, 3.5f);
    EXPECT_FLOAT_EQ(wp.seamRadiusRatio, 0.78f);
    EXPECT_FLOAT_EQ(wp.tangentialSpeed, 8.f);
    EXPECT_FLOAT_EQ(wp.inflowSpeed, 2.f);
    EXPECT_FLOAT_EQ(wp.drawdownDepth, 6.f);
    EXPECT_EQ(wp.spiralArms, 4u);
    EXPECT_FLOAT_EQ(wp.spiralTwist, 2.5f);
    EXPECT_FLOAT_EQ(wp.spiralWaveAmp, 0.35f);
    EXPECT_FLOAT_EQ(wp.foamIntensity, 0.85f);
    EXPECT_FLOAT_EQ(wp.throatMist, 0.65f);
    EXPECT_EQ(wp.seed, 1u);

    OceanBreakingWaveFeature bw;
    EXPECT_FALSE(bw.enabled);
    EXPECT_EQ(bw.mode, BreakingWaveMode::PLUNGING_RIBBON);
    EXPECT_FLOAT_EQ(bw.centerXZ.x, 0.f);
    EXPECT_FLOAT_EQ(bw.centerXZ.y, 0.f);
    EXPECT_FLOAT_EQ(bw.directionXZ.x, 1.f);
    EXPECT_FLOAT_EQ(bw.directionXZ.y, 0.f);
    EXPECT_FLOAT_EQ(bw.crestLength, 36.f);
    EXPECT_FLOAT_EQ(bw.wavelength, 18.f);
    EXPECT_FLOAT_EQ(bw.waveHeight, 4.5f);
    EXPECT_FLOAT_EQ(bw.curlStrength, 0.85f);
    EXPECT_FLOAT_EQ(bw.barrelThickness, 0.65f);
    EXPECT_FLOAT_EQ(bw.phase, 0.5f);
    EXPECT_FLOAT_EQ(bw.cycleDuration, 8.f);
    EXPECT_FLOAT_EQ(bw.phaseOffset, 0.f);
    EXPECT_TRUE(bw.autoLoop);
    EXPECT_FLOAT_EQ(bw.foamIntensity, 0.9f);
    EXPECT_FLOAT_EQ(bw.sprayIntensity, 0.75f);
    EXPECT_FLOAT_EQ(bw.trailLength, 14.f);
    EXPECT_FALSE(bw.emitImpactRipple);

    OceanAnomalyFieldSample sample;
    EXPECT_FLOAT_EQ(sample.heightOffset, 0.f);
    EXPECT_FLOAT_EQ(sample.slopeXZ.x, 0.f);
    EXPECT_FLOAT_EQ(sample.slopeXZ.y, 0.f);
    EXPECT_FLOAT_EQ(sample.velocityXZ.x, 0.f);
    EXPECT_FLOAT_EQ(sample.velocityXZ.y, 0.f);
    EXPECT_FLOAT_EQ(sample.foamFactor, 0.f);
    EXPECT_FLOAT_EQ(sample.fftAttenuation, 1.f);
    EXPECT_FALSE(sample.insideOuter);
    EXPECT_FALSE(sample.insideSeam);

    WaterAnomalyEmitter emitter;
    EXPECT_EQ(emitter.kind, WaterAnomalyEmitterKind::BREAKING_LIP);
    EXPECT_FLOAT_EQ(emitter.direction.y, 1.f);
    EXPECT_FLOAT_EQ(emitter.intensity, 0.f);
    EXPECT_FLOAT_EQ(emitter.width, 0.f);
    EXPECT_EQ(emitter.sourceIndex, 0u);

    static_assert(std::is_same_v<decltype(WaterBodySyncState::oceanAnomalies), std::optional<OceanAnomalySyncState>>);
    WaterRenderBodyDraw draw;
    EXPECT_EQ(draw.whirlpools.size(), WaterStateLimits::MAX_OCEAN_WHIRLPOOLS);
    EXPECT_EQ(draw.whirlpoolCount, 0u);
    EXPECT_EQ(draw.breakingWaves.size(), WaterStateLimits::MAX_OCEAN_BREAKING_WAVES);
    EXPECT_EQ(draw.breakingWaveCount, 0u);
}

TEST(WaterAnomaly, ValidateWhirlpoolEnforcesEnumFiniteSeamRatioAndRadii)
{
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const float infVal = std::numeric_limits<float>::infinity();

    EXPECT_FALSE(ValidateOceanWhirlpoolFeature(MakeValidWhirlpool()).has_value());

    // Exact seamRadiusRatio inclusive bounds [0.55f, 0.90f].
    {
        auto lo            = MakeValidWhirlpool();
        lo.seamRadiusRatio = 0.55f;
        EXPECT_FALSE(ValidateOceanWhirlpoolFeature(lo).has_value());

        auto hi            = MakeValidWhirlpool();
        hi.seamRadiusRatio = 0.90f;
        EXPECT_FALSE(ValidateOceanWhirlpoolFeature(hi).has_value());

        auto belowLo            = MakeValidWhirlpool();
        belowLo.seamRadiusRatio = 0.5499f;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(belowLo).has_value());

        auto aboveHi            = MakeValidWhirlpool();
        aboveHi.seamRadiusRatio = 0.9001f;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(aboveHi).has_value());
    }

    // Enum END and out-of-range values rejected.
    for (const uint32_t raw : {static_cast<uint32_t>(WhirlpoolMode::END), 99u}) {
        auto bad = MakeValidWhirlpool();
        bad.mode = static_cast<WhirlpoolMode>(raw);
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(bad).has_value());
    }

    // Radii invariants: 0 < coreRadius < seamRadius < outerRadius.
    {
        auto zeroOuter        = MakeValidWhirlpool();
        zeroOuter.outerRadius = 0.f;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(zeroOuter).has_value());

        auto negOuter        = MakeValidWhirlpool();
        negOuter.outerRadius = -10.f;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(negOuter).has_value());

        auto zeroCore       = MakeValidWhirlpool();
        zeroCore.coreRadius = 0.f;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(zeroCore).has_value());

        auto coreAtSeam            = MakeValidWhirlpool();
        coreAtSeam.outerRadius     = 20.f;
        coreAtSeam.seamRadiusRatio = 0.75f; // seam = 15.f
        coreAtSeam.coreRadius      = 15.f;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(coreAtSeam).has_value());

        auto coreAboveOuter        = MakeValidWhirlpool();
        coreAboveOuter.outerRadius = 20.f;
        coreAboveOuter.coreRadius  = 21.f;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(coreAboveOuter).has_value());
    }

    // Non-finite values rejected across numeric fields.
    for (const float badVal : {nanVal, infVal, -infVal}) {
        auto a = MakeValidWhirlpool();
        a.centerXZ.x = badVal;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(a).has_value());

        auto b = MakeValidWhirlpool();
        b.outerRadius = badVal;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(b).has_value());

        auto c = MakeValidWhirlpool();
        c.seamRadiusRatio = badVal;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(c).has_value());

        auto d = MakeValidWhirlpool();
        d.drawdownDepth = badVal;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(d).has_value());

        auto e = MakeValidWhirlpool();
        e.tangentialSpeed = badVal;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(e).has_value());

        auto f = MakeValidWhirlpool();
        f.inflowSpeed = badVal;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(f).has_value());

        auto g = MakeValidWhirlpool();
        g.spiralTwist = badVal;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(g).has_value());

        auto h = MakeValidWhirlpool();
        h.spiralWaveAmp = badVal;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(h).has_value());

        auto i = MakeValidWhirlpool();
        i.foamIntensity = badVal;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(i).has_value());

        auto j = MakeValidWhirlpool();
        j.throatMist = badVal;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(j).has_value());
    }

    // Negative depth/speed/intensity rejected.
    {
        auto negDepth = MakeValidWhirlpool();
        negDepth.drawdownDepth = -1.f;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(negDepth).has_value());

        auto negFoam = MakeValidWhirlpool();
        negFoam.foamIntensity = -0.1f;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(negFoam).has_value());

        auto negMist = MakeValidWhirlpool();
        negMist.throatMist = -0.1f;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(negMist).has_value());

        auto negWaveAmp = MakeValidWhirlpool();
        negWaveAmp.spiralWaveAmp = -0.1f;
        EXPECT_TRUE(ValidateOceanWhirlpoolFeature(negWaveAmp).has_value());
    }
}

TEST(WaterAnomaly, ValidateBreakingWaveEnforcesEnumFinitePositiveParamsAndDirection)
{
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const float infVal = std::numeric_limits<float>::infinity();

    EXPECT_FALSE(ValidateOceanBreakingWaveFeature(MakeValidBreakingWave()).has_value());
    {
        auto spilling = MakeValidBreakingWave();
        spilling.mode = BreakingWaveMode::SPILLING;
        EXPECT_FALSE(ValidateOceanBreakingWaveFeature(spilling).has_value());
    }

    for (const uint32_t raw : {static_cast<uint32_t>(BreakingWaveMode::END), 77u}) {
        auto bad = MakeValidBreakingWave();
        bad.mode = static_cast<BreakingWaveMode>(raw);
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(bad).has_value());
    }

    // Zero or non-finite directionXZ rejected.
    {
        auto zeroDir = MakeValidBreakingWave();
        zeroDir.directionXZ = {0.f, 0.f};
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(zeroDir).has_value());

        auto nanDir = MakeValidBreakingWave();
        nanDir.directionXZ = {nanVal, 0.f};
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(nanDir).has_value());
    }

    // Zero/negative dimensions and timing rejected.
    {
        auto badCrest = MakeValidBreakingWave();
        badCrest.crestLength = 0.f;
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(badCrest).has_value());

        auto badWl = MakeValidBreakingWave();
        badWl.wavelength = 0.f;
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(badWl).has_value());

        auto badH = MakeValidBreakingWave();
        badH.waveHeight = 0.f;
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(badH).has_value());

        auto badDur = MakeValidBreakingWave();
        badDur.cycleDuration = 0.f;
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(badDur).has_value());

        auto negDur = MakeValidBreakingWave();
        negDur.cycleDuration = -2.f;
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(negDur).has_value());

        auto badThick = MakeValidBreakingWave();
        badThick.barrelThickness = 0.f;
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(badThick).has_value());

        auto negTrail = MakeValidBreakingWave();
        negTrail.trailLength = -1.f;
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(negTrail).has_value());

        auto negFoam = MakeValidBreakingWave();
        negFoam.foamIntensity = -0.1f;
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(negFoam).has_value());

        auto negSpray = MakeValidBreakingWave();
        negSpray.sprayIntensity = -0.1f;
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(negSpray).has_value());
    }

    // Inf/NaN checks.
    for (const float badVal : {nanVal, infVal, -infVal}) {
        auto a = MakeValidBreakingWave();
        a.centerXZ.y = badVal;
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(a).has_value());

        auto b = MakeValidBreakingWave();
        b.waveHeight = badVal;
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(b).has_value());

        auto c = MakeValidBreakingWave();
        c.phase = badVal;
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(c).has_value());

        auto d = MakeValidBreakingWave();
        d.phaseOffset = badVal;
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(d).has_value());

        auto e = MakeValidBreakingWave();
        e.curlStrength = badVal;
        EXPECT_TRUE(ValidateOceanBreakingWaveFeature(e).has_value());
    }
}

TEST(WaterAnomaly, ValidateOceanAnomaliesEnforcesCapsAndPolarFunnelOverlapRules)
{
    // Exact capacity limits allowed; +1 rejected.
    {
        std::vector<OceanWhirlpoolFeature> wps;
        for (uint32_t i = 0; i < WaterStateLimits::MAX_OCEAN_WHIRLPOOLS; ++i)
            wps.push_back(MakeValidWhirlpool({static_cast<float>(i) * 100.f, 0.f}));
        std::vector<OceanBreakingWaveFeature> bws;
        for (uint32_t i = 0; i < WaterStateLimits::MAX_OCEAN_BREAKING_WAVES; ++i)
            bws.push_back(MakeValidBreakingWave({static_cast<float>(i) * 40.f, 0.f}));
        EXPECT_FALSE(ValidateOceanAnomalies(wps, bws).has_value());

        wps.push_back(MakeValidWhirlpool({900.f, 0.f}));
        EXPECT_TRUE(ValidateOceanAnomalies(wps, bws).has_value());
        wps.pop_back();

        bws.push_back(MakeValidBreakingWave({900.f, 0.f}));
        EXPECT_TRUE(ValidateOceanAnomalies(wps, bws).has_value());
    }

    // Two enabled POLAR_FUNNEL whirlpools whose seam circles overlap MUST fail.
    {
        auto w0 = MakeValidWhirlpool({0.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, true);
        auto w1 = MakeValidWhirlpool({40.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, true);
        w0.outerRadius = w1.outerRadius = 32.f;
        w0.seamRadiusRatio = w1.seamRadiusRatio = 0.78f; // seam = 24.96, sum = 49.92 > 40
        std::array<OceanWhirlpoolFeature, 2> overlapping = {w0, w1};
        EXPECT_TRUE(ValidateOceanAnomalies(overlapping, {}).has_value());

        // Tangent / non-overlapping seam circles with overlapping outer [seam, outer] MUST pass.
        w1.centerXZ = {50.f, 0.f}; // 50 > 49.92, yet 50 < 64 (outer radii overlap!)
        std::array<OceanWhirlpoolFeature, 2> outerOnlyOverlap = {w0, w1};
        EXPECT_FALSE(ValidateOceanAnomalies(outerOnlyOverlap, {}).has_value());
    }

    // Disabled POLAR_FUNNEL whirlpools may overlap freely.
    {
        auto w0 = MakeValidWhirlpool({0.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, false);
        auto w1 = MakeValidWhirlpool({0.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, false);
        std::array<OceanWhirlpoolFeature, 2> disabled = {w0, w1};
        EXPECT_FALSE(ValidateOceanAnomalies(disabled, {}).has_value());

        w0.enabled = true;
        std::array<OceanWhirlpoolFeature, 2> oneDisabled = {w0, w1};
        EXPECT_FALSE(ValidateOceanAnomalies(oneDisabled, {}).has_value());
    }

    // Overlapping HEIGHTFIELD whirlpools and HEIGHTFIELD+POLAR_FUNNEL overlap MUST pass.
    {
        auto h0 = MakeValidWhirlpool({0.f, 0.f}, WhirlpoolMode::HEIGHTFIELD, true);
        auto h1 = MakeValidWhirlpool({2.f, 0.f}, WhirlpoolMode::HEIGHTFIELD, true);
        std::array<OceanWhirlpoolFeature, 2> heights = {h0, h1};
        EXPECT_FALSE(ValidateOceanAnomalies(heights, {}).has_value());

        auto p0 = MakeValidWhirlpool({0.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, true);
        std::array<OceanWhirlpoolFeature, 2> mixed = {p0, h1};
        EXPECT_FALSE(ValidateOceanAnomalies(mixed, {}).has_value());
    }
}

TEST(WaterAnomaly, ResolveBreakingWavePhaseHandlesAutoLoopAndStaticMode)
{
    auto bw = MakeValidBreakingWave();
    bw.autoLoop      = true;
    bw.cycleDuration = 8.f;
    bw.phaseOffset   = 0.25f;

    EXPECT_NEAR(ResolveBreakingWavePhase(bw, 0.0), 0.25f, 1e-5f);
    EXPECT_NEAR(ResolveBreakingWavePhase(bw, 2.0), 0.5f, 1e-5f);
    EXPECT_NEAR(ResolveBreakingWavePhase(bw, 8.0), 0.25f, 1e-5f);
    EXPECT_NEAR(ResolveBreakingWavePhase(bw, 10.0), 0.5f, 1e-5f);
    const float wrappedNeg = ResolveBreakingWavePhase(bw, -2.0);
    EXPECT_GE(wrappedNeg, 0.f);
    EXPECT_LT(wrappedNeg, 1.f);
    EXPECT_NEAR(wrappedNeg, 0.0f, 1e-5f);

    bw.autoLoop = false;
    bw.phase    = 0.65f;
    EXPECT_FLOAT_EQ(ResolveBreakingWavePhase(bw, 0.0), 0.65f);
    EXPECT_FLOAT_EQ(ResolveBreakingWavePhase(bw, 123.45), 0.65f);

    bw.phase = -0.5f;
    EXPECT_FLOAT_EQ(ResolveBreakingWavePhase(bw, 5.0), 0.f);
    bw.phase = 1.75f;
    EXPECT_FLOAT_EQ(ResolveBreakingWavePhase(bw, 5.0), 1.f);
}

TEST(WaterAnomaly, EvaluateWhirlpoolFieldIsC1AtOuterBoundaryAndPhysicallyConsistentInside)
{
    auto wp = MakeValidWhirlpool({10.f, -20.f}, WhirlpoolMode::POLAR_FUNNEL, true);
    const float seamR = wp.outerRadius * wp.seamRadiusRatio;

    // Disabled whirlpool yields neutral sample everywhere.
    auto disabled = wp;
    disabled.enabled = false;
    const auto dSample = EvaluateWhirlpoolField(disabled, {10.f, -20.f}, 1.0);
    EXPECT_FLOAT_EQ(dSample.heightOffset, 0.f);
    EXPECT_FLOAT_EQ(dSample.slopeXZ.x, 0.f);
    EXPECT_FLOAT_EQ(dSample.slopeXZ.y, 0.f);
    EXPECT_FLOAT_EQ(dSample.velocityXZ.x, 0.f);
    EXPECT_FLOAT_EQ(dSample.velocityXZ.y, 0.f);
    EXPECT_FLOAT_EQ(dSample.foamFactor, 0.f);
    EXPECT_FLOAT_EQ(dSample.fftAttenuation, 1.f);
    EXPECT_FALSE(dSample.insideOuter);
    EXPECT_FALSE(dSample.insideSeam);

    // Exact outer boundary and beyond.
    for (const float dist : {wp.outerRadius, wp.outerRadius + 0.001f, wp.outerRadius + 50.f}) {
        const auto s = EvaluateWhirlpoolField(wp, {wp.centerXZ.x + dist, wp.centerXZ.y}, 0.5);
        EXPECT_FLOAT_EQ(s.heightOffset, 0.f);
        EXPECT_FLOAT_EQ(s.slopeXZ.x, 0.f);
        EXPECT_FLOAT_EQ(s.slopeXZ.y, 0.f);
        EXPECT_FLOAT_EQ(s.velocityXZ.x, 0.f);
        EXPECT_FLOAT_EQ(s.velocityXZ.y, 0.f);
        EXPECT_FLOAT_EQ(s.foamFactor, 0.f);
        EXPECT_FLOAT_EQ(s.fftAttenuation, 1.f);
        EXPECT_FALSE(s.insideOuter);
        EXPECT_FALSE(s.insideSeam);
    }

    // C1 continuity approaching outerRadius from inside.
    const auto nearOuter = EvaluateWhirlpoolField(wp, {wp.centerXZ.x + wp.outerRadius - 0.01f, wp.centerXZ.y}, 0.5);
    EXPECT_TRUE(nearOuter.insideOuter);
    EXPECT_FALSE(nearOuter.insideSeam);
    EXPECT_NEAR(nearOuter.heightOffset, 0.f, 1e-3f);
    EXPECT_NEAR(nearOuter.slopeXZ.x, 0.f, 1e-2f);
    EXPECT_NEAR(nearOuter.slopeXZ.y, 0.f, 1e-2f);

    // Seam boundary classification.
    const auto outsideSeam = EvaluateWhirlpoolField(wp, {wp.centerXZ.x + seamR + 0.1f, wp.centerXZ.y}, 0.5);
    EXPECT_TRUE(outsideSeam.insideOuter);
    EXPECT_FALSE(outsideSeam.insideSeam);

    const auto insideSeam = EvaluateWhirlpoolField(wp, {wp.centerXZ.x + seamR - 0.1f, wp.centerXZ.y}, 0.5);
    EXPECT_TRUE(insideSeam.insideOuter);
    EXPECT_TRUE(insideSeam.insideSeam);
    EXPECT_LT(insideSeam.fftAttenuation, 1.f);

    // Interior drawdown, slope finite-difference consistency, swirl + radial inflow, foam.
    const Vector2 probe{wp.centerXZ.x + 8.f, wp.centerXZ.y + 6.f}; // dist = 10.f
    const auto    mid = EvaluateWhirlpoolField(wp, probe, 1.2);
    EXPECT_LT(mid.heightOffset, -0.5f);
    EXPECT_GT(mid.foamFactor, 0.f);
    EXPECT_TRUE(mid.insideOuter);
    EXPECT_TRUE(mid.insideSeam);
    EXPECT_LT(mid.fftAttenuation, 1.f);

    const Vector2 radial{probe.x - wp.centerXZ.x, probe.y - wp.centerXZ.y};
    const float   rLen = std::sqrt(radial.x * radial.x + radial.y * radial.y);
    const Vector2 rHat{radial.x / rLen, radial.y / rLen};
    const float   inflowDot = mid.velocityXZ.x * rHat.x + mid.velocityXZ.y * rHat.y;
    const float   swirlCross = rHat.x * mid.velocityXZ.y - rHat.y * mid.velocityXZ.x;
    EXPECT_LT(inflowDot, 0.f);
    EXPECT_GT(std::abs(swirlCross), 0.5f);

    // Finite-difference slope consistency (disable spiral secondary waves if any affect exact FD? Use small eps).
    auto smoothWp = wp;
    smoothWp.spiralWaveAmp = 0.f;
    const float eps = 1e-2f;
    const auto  sC  = EvaluateWhirlpoolField(smoothWp, probe, 0.0);
    const auto  sXp = EvaluateWhirlpoolField(smoothWp, {probe.x + eps, probe.y}, 0.0);
    const auto  sXm = EvaluateWhirlpoolField(smoothWp, {probe.x - eps, probe.y}, 0.0);
    const auto  sZp = EvaluateWhirlpoolField(smoothWp, {probe.x, probe.y + eps}, 0.0);
    const auto  sZm = EvaluateWhirlpoolField(smoothWp, {probe.x, probe.y - eps}, 0.0);
    const float fdX = (sXp.heightOffset - sXm.heightOffset) / (2.f * eps);
    const float fdZ = (sZp.heightOffset - sZm.heightOffset) / (2.f * eps);
    EXPECT_NEAR(sC.slopeXZ.x, fdX, 5e-2f);
    EXPECT_NEAR(sC.slopeXZ.y, fdZ, 5e-2f);
}

TEST(WaterAnomaly, EvaluateBreakingWaveFieldProducesCrestForwardSurgeFoamAndNeutralOutside)
{
    auto bw = MakeValidBreakingWave({20.f, 10.f}, true);
    bw.directionXZ = {3.f, 4.f}; // unnormalized -> unit (0.6, 0.8)
    bw.autoLoop    = false;
    bw.phase       = 0.55f;

    auto disabled = bw;
    disabled.enabled = false;
    const auto disS = EvaluateBreakingWaveField(disabled, {20.f, 10.f}, 0.0);
    EXPECT_FLOAT_EQ(disS.heightOffset, 0.f);
    EXPECT_FLOAT_EQ(disS.foamFactor, 0.f);
    EXPECT_FALSE(disS.insideOuter);

    const auto farS = EvaluateBreakingWaveField(bw, {200.f, -150.f}, 0.0);
    EXPECT_FLOAT_EQ(farS.heightOffset, 0.f);
    EXPECT_FLOAT_EQ(farS.velocityXZ.x, 0.f);
    EXPECT_FLOAT_EQ(farS.velocityXZ.y, 0.f);
    EXPECT_FLOAT_EQ(farS.foamFactor, 0.f);
    EXPECT_FALSE(farS.insideOuter);

    // Search a short line along directionXZ around center to sample the crest peak.
    float maxH    = -100.f;
    float maxFoam = 0.f;
    float maxFwdV = -100.f;
    for (int i = -20; i <= 20; ++i) {
        const float d = static_cast<float>(i) * 0.5f;
        const Vector2 p{bw.centerXZ.x + d * 0.6f, bw.centerXZ.y + d * 0.8f};
        const auto s = EvaluateBreakingWaveField(bw, p, 0.0);
        EXPECT_TRUE(std::isfinite(s.heightOffset));
        EXPECT_TRUE(IsFiniteVec2(s.slopeXZ));
        EXPECT_TRUE(IsFiniteVec2(s.velocityXZ));
        maxH    = std::max(maxH, s.heightOffset);
        maxFoam = std::max(maxFoam, s.foamFactor);
        maxFwdV = std::max(maxFwdV, s.velocityXZ.x * 0.6f + s.velocityXZ.y * 0.8f);
    }
    EXPECT_GT(maxH, 0.5f);
    EXPECT_GT(maxFoam, 0.f);
    EXPECT_GT(maxFwdV, 0.f);
}

TEST(WaterAnomaly, SampleSurfaceComposesLegacyFallbackOverrideBuoyancyDriftersAndConcurrency)
{
    GerstnerWaveConfig zeroGerstner;
    zeroGerstner.waveCount = 0;

    // Legacy fallback: empty whirlpools + procedural.whirlpool.enabled == true acts as HEIGHTFIELD.
    OceanBodyParams legacyParams;
    legacyParams.fft.enabled                 = false;
    legacyParams.procedural.shoreline.enabled = false;
    legacyParams.procedural.whirlpool.enabled = true;
    legacyParams.procedural.whirlpool.centerXZ = {0.f, 0.f};
    legacyParams.procedural.whirlpool.outerRadius = 25.f;
    legacyParams.procedural.whirlpool.coreRadius = 3.f;
    legacyParams.procedural.whirlpool.tangentialSpeed = 7.f;
    legacyParams.procedural.whirlpool.drawdownDepth = 5.f;

    OceanWaterBody legacyBody(Uuid::Create(), legacyParams, std::make_unique<GerstnerWaveSimulator>(zeroGerstner),
                              std::make_unique<InfiniteOceanGeometry>());
    legacyBody.Step(0.0, 0.5);
    WaterSurfaceSample legacySample;
    ASSERT_FALSE(legacyBody.CaptureSurface()->SampleSurface({6.f, 0.f, 0.f}, WaterGlobalState{}, legacySample));
    EXPECT_LT(legacySample.surfaceHeight, -0.5f);
    EXPECT_GT(std::abs(legacySample.velocity.z), 0.1f);

    // Authoritative override: non-empty whirlpools ignores legacy procedural.whirlpool (NO double drawdown).
    auto wp = MakeValidWhirlpool({0.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, true);
    auto bw = MakeValidBreakingWave({60.f, 0.f}, true);
    bw.autoLoop = false;
    bw.phase    = 0.55f;

    OceanBodyParams withLegacyAndNew = legacyParams;
    withLegacyAndNew.whirlpools    = {wp};
    withLegacyAndNew.breakingWaves = {bw};

    OceanBodyParams withNewOnly = legacyParams;
    withNewOnly.procedural.whirlpool.enabled = false;
    withNewOnly.whirlpools                   = {wp};
    withNewOnly.breakingWaves                = {bw};

    auto compA = std::make_unique<CompositeWaveSimulator>();
    compA->AddSimulator(std::make_unique<GerstnerWaveSimulator>(zeroGerstner));
    compA->AddSimulator(std::make_unique<WaveParticleSimulator>());
    OceanWaterBody bodyBoth(Uuid::Create(), withLegacyAndNew, std::move(compA), std::make_unique<InfiniteOceanGeometry>());
    OceanWaterBody bodyNewOnly(Uuid::Create(), withNewOnly, std::make_unique<GerstnerWaveSimulator>(zeroGerstner),
                               std::make_unique<InfiniteOceanGeometry>());
    bodyBoth.Step(0.0, 0.5);
    bodyNewOnly.Step(0.0, 0.5);

    WaterSurfaceSample sBoth, sNewOnly;
    ASSERT_FALSE(bodyBoth.CaptureSurface()->SampleSurface({8.f, 0.f, 0.f}, WaterGlobalState{}, sBoth));
    ASSERT_FALSE(bodyNewOnly.CaptureSurface()->SampleSurface({8.f, 0.f, 0.f}, WaterGlobalState{}, sNewOnly));
    EXPECT_NEAR(sBoth.surfaceHeight, sNewOnly.surfaceHeight, 1e-4f);
    EXPECT_NEAR(sBoth.velocity.x, sNewOnly.velocity.x, 1e-4f);
    EXPECT_NEAR(sBoth.velocity.z, sNewOnly.velocity.z, 1e-4f);

    // WaveParticle impulse composes cleanly on top of whirlpool + breaking wave ocean.
    WaveDisturbance imp;
    imp.originXZ              = {8.f, 0.f};
    imp.amplitude             = 0.8f;
    imp.radius                = 5.f;
    imp.dispersionSpeed       = 4.f;
    imp.lifetimeSeconds       = 2.f;
    imp.spawnWavePhaseSeconds = 0.5;
    ASSERT_FALSE(bodyBoth.ApplyDisturbance(imp));
    WaterSurfaceSample sWithParticle;
    ASSERT_FALSE(bodyBoth.CaptureSurface()->SampleSurface({8.f, 0.f, 0.f}, WaterGlobalState{}, sWithParticle));
    EXPECT_NEAR(sWithParticle.surfaceHeight - sBoth.surfaceHeight, 0.8f, 1e-2f);

    // WaterPhysics buoyancy and surface drifters react to whirlpool swirl and breaking surge.
    WaterSnapshot snapshot;
    snapshot.wavePhaseSeconds = 0.5;
    snapshot.bodies           = {bodyNewOnly.CaptureSurface()};

    WaterRigidBodyState rigidBody;
    rigidBody.position = {8.f, sNewOnly.surfaceHeight - 0.5f, 0.f};
    rigidBody.mass     = 100.f;
    std::array<BuoyancyPontoon, 1> pontoons = {{{{0.f, 0.f, 0.f}, 0.5f, 1.f}}};
    BuoyancyForceResult            buoy;
    ASSERT_FALSE(EvaluateBuoyancy(snapshot, rigidBody, BuoyancySettings{}, pontoons, buoy));
    EXPECT_GT(buoy.submergedPontoons, 0u);
    EXPECT_GT(std::sqrt(buoy.averageWaterVelocity.x * buoy.averageWaterVelocity.x +
                        buoy.averageWaterVelocity.z * buoy.averageWaterVelocity.z),
              0.5f);

    std::array<SurfaceDrifterInput, 2> inputs = {{
        {{8.f, sNewOnly.surfaceHeight, 0.f}, 1.f, 1.f},
        {{60.f, 0.f, 0.f}, 1.f, 1.f},
    }};
    std::array<SurfaceDrifterState, 2> outputs{};
    ASSERT_FALSE(EvaluateSurfaceDrifters(snapshot, inputs, outputs));
    EXPECT_TRUE(outputs[0].onWater);
    EXPECT_NEAR(outputs[0].snappedPosition.y, sNewOnly.surfaceHeight, 1e-4f);
    EXPECT_GT(std::abs(outputs[0].advectionVelocity.z), 0.1f);
    EXPECT_TRUE(outputs[1].onWater);
    EXPECT_TRUE(IsFiniteVec3(outputs[1].snappedPosition));

    // Concurrent thread-safe SampleSurface across immutable captured surface (no try/catch).
    const auto          sharedSurf = bodyNewOnly.CaptureSurface();
    std::atomic<bool>   anyError{false};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t] {
            for (int i = 0; i < 200; ++i) {
                WaterSurfaceSample s;
                const float x = static_cast<float>((t * 17 + i) % 80) - 10.f;
                const float z = static_cast<float>((t * 31 + i) % 40) - 20.f;
                if (sharedSurf->SampleSurface({x, 0.f, z}, WaterGlobalState{}, s).has_value() || !std::isfinite(s.surfaceHeight))
                    anyError.store(true);
            }
        });
    }
    for (auto &w : workers)
        w.join();
    EXPECT_FALSE(anyError.load());
}

TEST(WaterAnomaly, BuildRenderDrawFoldsMaxBoundsPaddingAndPopulatesFixedArrays)
{
    auto wp0 = MakeValidWhirlpool({0.f, 0.f}, WhirlpoolMode::POLAR_FUNNEL, true);
    wp0.drawdownDepth = 4.f;
    auto wp1 = MakeValidWhirlpool({120.f, 0.f}, WhirlpoolMode::HEIGHTFIELD, true);
    wp1.drawdownDepth = 9.5f;

    auto bw0 = MakeValidBreakingWave({20.f, 30.f}, true);
    bw0.waveHeight = 3.f;
    auto bw1 = MakeValidBreakingWave({-40.f, 30.f}, true);
    bw1.waveHeight = 7.25f;

    OceanBodyParams params;
    params.fft.enabled   = false;
    params.whirlpools    = {wp0, wp1};
    params.breakingWaves = {bw0, bw1};
    OceanWaterBody body(Uuid::Create(), params, std::make_unique<GerstnerWaveSimulator>(), std::make_unique<InfiniteOceanGeometry>());
    const auto draw = body.CaptureSurface()->BuildRenderDraw(WaterGlobalState{});

    EXPECT_EQ(draw.whirlpoolCount, 2u);
    EXPECT_FLOAT_EQ(draw.whirlpools[0].drawdownDepth, 4.f);
    EXPECT_FLOAT_EQ(draw.whirlpools[1].drawdownDepth, 9.5f);
    EXPECT_EQ(draw.breakingWaveCount, 2u);
    EXPECT_FLOAT_EQ(draw.breakingWaves[0].waveHeight, 3.f);
    EXPECT_FLOAT_EQ(draw.breakingWaves[1].waveHeight, 7.25f);
    EXPECT_GE(draw.whirlpoolDrawdown, 9.5f);
    EXPECT_GE(draw.geometry.verticalBoundsPadding, 9.5f);

    // Legacy fallback drawdown folds into BuildRenderDraw when whirlpools is empty.
    OceanBodyParams legacyParams;
    legacyParams.fft.enabled                  = false;
    legacyParams.procedural.whirlpool.enabled = true;
    legacyParams.procedural.whirlpool.drawdownDepth = 6.75f;
    OceanWaterBody legacyBody(Uuid::Create(), legacyParams, std::make_unique<GerstnerWaveSimulator>(),
                              std::make_unique<InfiniteOceanGeometry>());
    const auto legacyDraw = legacyBody.CaptureSurface()->BuildRenderDraw(WaterGlobalState{});
    EXPECT_GE(legacyDraw.whirlpoolDrawdown, 6.75f);
    EXPECT_GE(legacyDraw.geometry.verticalBoundsPadding, 6.75f);
}

TEST(WaterAnomaly, EvaluateAnomalyEmittersProducesDeterministicAnchorsAndClearsOut)
{
    auto wpEnabled  = MakeValidWhirlpool({10.f, -5.f}, WhirlpoolMode::POLAR_FUNNEL, true);
    auto wpDisabled = MakeValidWhirlpool({99.f, 99.f}, WhirlpoolMode::POLAR_FUNNEL, false);
    auto bwEnabled  = MakeValidBreakingWave({30.f, 15.f}, true);
    auto bwDisabled = MakeValidBreakingWave({-99.f, -99.f}, false);
    bwEnabled.autoLoop = false;
    bwEnabled.phase    = 0.6f;

    std::array<OceanWhirlpoolFeature, 2>    wps = {wpEnabled, wpDisabled};
    std::array<OceanBreakingWaveFeature, 2> bws = {bwEnabled, bwDisabled};

    std::vector<WaterAnomalyEmitter> out;
    WaterAnomalyEmitter              stale;
    stale.sourceIndex = 999u;
    out.push_back(stale);

    const float baseElev = 4.5f;
    EvaluateAnomalyEmitters(wps, bws, baseElev, 1.0, out);
    ASSERT_FALSE(out.empty());

    bool hasLip = false, hasImpact = false, hasRim = false, hasThroat = false;
    for (const auto &e : out) {
        EXPECT_TRUE(IsFiniteVec3(e.position));
        EXPECT_TRUE(IsFiniteVec3(e.direction));
        EXPECT_TRUE(IsFiniteVec3(e.velocity));
        EXPECT_GT(e.intensity, 0.f);
        EXPECT_GT(e.width, 0.f);
        EXPECT_EQ(e.sourceIndex, 0u); // disabled index 1 must emit nothing
        EXPECT_NE(e.sourceIndex, 999u);
        switch (e.kind) {
            case WaterAnomalyEmitterKind::BREAKING_LIP:
                hasLip = true;
                break;
            case WaterAnomalyEmitterKind::BREAKING_IMPACT:
                hasImpact = true;
                break;
            case WaterAnomalyEmitterKind::WHIRLPOOL_RIM:
                hasRim = true;
                break;
            case WaterAnomalyEmitterKind::WHIRLPOOL_THROAT:
                hasThroat = true;
                break;
            default:
                FAIL() << "Invalid emitter kind " << static_cast<uint32_t>(e.kind);
        }
    }
    EXPECT_TRUE(hasLip || hasImpact);
    EXPECT_TRUE(hasRim);
    EXPECT_TRUE(hasThroat);

    // Elevating baseElevation shifts emitter Y positions identically.
    std::vector<WaterAnomalyEmitter> shifted;
    EvaluateAnomalyEmitters(wps, bws, baseElev + 10.f, 1.0, shifted);
    ASSERT_EQ(shifted.size(), out.size());
    for (size_t i = 0; i < out.size(); ++i)
        EXPECT_NEAR(shifted[i].position.y - out[i].position.y, 10.f, 1e-4f);

    // All disabled emits empty list.
    std::array<OceanWhirlpoolFeature, 1>    onlyDisabledWp = {wpDisabled};
    std::array<OceanBreakingWaveFeature, 1> onlyDisabledBw = {bwDisabled};
    EvaluateAnomalyEmitters(onlyDisabledWp, onlyDisabledBw, 0.f, 1.0, out);
    EXPECT_TRUE(out.empty());
}

TEST(WaterAnomaly, EmitImpactRippleDeduplicatesPerFeatureAndCycleAcrossSteps)
{
    auto bw = MakeValidBreakingWave({0.f, 0.f}, true);
    bw.autoLoop         = true;
    bw.cycleDuration    = 4.f;
    bw.phaseOffset      = 0.f;
    bw.emitImpactRipple = true;

    GerstnerWaveConfig zeroGerstner;
    zeroGerstner.waveCount = 0;
    auto wpSim = std::make_unique<WaveParticleSimulator>();
    auto *wpPtr = wpSim.get();
    auto comp = std::make_unique<CompositeWaveSimulator>();
    comp->AddSimulator(std::make_unique<GerstnerWaveSimulator>(zeroGerstner));
    comp->AddSimulator(std::move(wpSim));

    OceanBodyParams params;
    params.fft.enabled   = false;
    params.breakingWaves = {bw};
    OceanWaterBody body(Uuid::Create(), params, std::move(comp), std::make_unique<InfiniteOceanGeometry>());

    // Sweep densely across cycle 0 [0, 4.0) and count distinct impulse increments.
    uint32_t emittedCycle0 = 0;
    uint32_t prevCount     = 0;
    for (int i = 0; i < 40; ++i) {
        const double t = static_cast<double>(i) * 0.1;
        body.Step(0.1, t);
        const uint32_t cur = wpPtr->GetActiveParticleCount();
        if (cur > prevCount)
            emittedCycle0 += (cur - prevCount);
        prevCount = cur;
    }
    EXPECT_LE(emittedCycle0, 1u);

    // Sweep across cycle 1 [4.0, 8.0) and verify another ripple can emit on the next cycle.
    uint32_t emittedCycle1 = 0;
    for (int i = 40; i < 80; ++i) {
        const double t = static_cast<double>(i) * 0.1;
        body.Step(0.1, t);
        const uint32_t cur = wpPtr->GetActiveParticleCount();
        if (cur > prevCount)
            emittedCycle1 += (cur - prevCount);
        prevCount = cur;
    }
    EXPECT_LE(emittedCycle1, 1u);
    EXPECT_EQ(emittedCycle0 + emittedCycle1, 2u);
}

TEST(WaterAnomaly, ColumnInterfaceAndIntervalContractsMatchSpec)
{
    static_assert(BreakingWaveColumnSample::MAX_INTERFACES == 4u);
    static_assert(BreakingWaveColumnSample::MAX_INTERVALS == 2u);

    BreakingWaveVerticalInterface iface;
    EXPECT_FLOAT_EQ(iface.heightOffset, 0.f);
    EXPECT_FLOAT_EQ(iface.normal.x, 0.f);
    EXPECT_FLOAT_EQ(iface.normal.y, 1.f);
    EXPECT_FLOAT_EQ(iface.normal.z, 0.f);
    EXPECT_FLOAT_EQ(iface.velocityXZ.x, 0.f);
    EXPECT_FLOAT_EQ(iface.velocityXZ.y, 0.f);
    EXPECT_FLOAT_EQ(iface.foamFactor, 0.f);
    EXPECT_FALSE(iface.isCeiling);

    BreakingWaveWaterInterval interval;
    EXPECT_FLOAT_EQ(interval.bottomOffset, 0.f);
    EXPECT_FLOAT_EQ(interval.topOffset, 0.f);
    EXPECT_FALSE(interval.isBaseSea);
    EXPECT_FLOAT_EQ(interval.bottomInterface.normal.y, 1.f);
    EXPECT_FLOAT_EQ(interval.topInterface.normal.y, 1.f);
    EXPECT_FALSE(interval.bottomInterface.isCeiling);
    EXPECT_FALSE(interval.topInterface.isCeiling);

    BreakingWaveColumnSample col;
    EXPECT_EQ(col.interfaces.size(), 4u);
    EXPECT_EQ(col.interfaceCount, 0u);
    EXPECT_EQ(col.intervals.size(), 2u);
    EXPECT_EQ(col.intervalCount, 0u);
    EXPECT_FLOAT_EQ(col.foamFactor, 0.f);
    EXPECT_FALSE(col.insideOuter);
    EXPECT_FALSE(col.insideSeam);
    EXPECT_FALSE(col.hasOverhang);
}

TEST(WaterAnomaly, EvaluateBreakingWaveProfilePointProducesThinLipCompactUpperCrescent)
{
    const float halfW           = 9.f;
    const float H               = 6.f;
    const float curlStrength    = 0.9f;
    const float barrelThickness = 0.7f;
    const float localPhase      = 0.58f;

    const Vector2 p2 = EvaluateBreakingWaveProfilePoint(2.f / 7.f, localPhase, halfW, H, curlStrength, barrelThickness);
    const Vector2 p3 = EvaluateBreakingWaveProfilePoint(3.f / 7.f, localPhase, halfW, H, curlStrength, barrelThickness);
    const Vector2 p4 = EvaluateBreakingWaveProfilePoint(4.f / 7.f, localPhase, halfW, H, curlStrength, barrelThickness);
    const Vector2 p5 = EvaluateBreakingWaveProfilePoint(5.f / 7.f, localPhase, halfW, H, curlStrength, barrelThickness);
    const Vector2 p6 = EvaluateBreakingWaveProfilePoint(6.f / 7.f, localPhase, halfW, H, curlStrength, barrelThickness);

    for (const Vector2 &pt : {p2, p3, p4, p5, p6})
        EXPECT_TRUE(IsFiniteVec2(pt));

    const float throwDist = std::min(0.28f * halfW, H * (0.28f * std::clamp(curlStrength, 0.4f, 1.8f) + 0.08f));
    EXPECT_GT(p2.y, 0.85f * H);
    EXPECT_LE(p2.y, 1.02f * H);
    EXPECT_GT(p3.x, p2.x);
    EXPECT_LE(p3.x, 0.10f * halfW + throwDist + 1e-3f);
    EXPECT_LT(p4.x, p3.x);
    // Supporting front face P5 stays elevated in the upper crescent rather than dug negative.
    EXPECT_GT(p5.y, 0.15f * H);
    EXPECT_GE(p6.y, -0.05f * H);

    // throwDist clamps curlStrength at 1.8 and caps against 0.28 * halfW.
    const Vector2 p3Curl18 = EvaluateBreakingWaveProfilePoint(3.f / 7.f, localPhase, halfW, H, 1.8f, barrelThickness);
    const Vector2 p3Curl30 = EvaluateBreakingWaveProfilePoint(3.f / 7.f, localPhase, halfW, H, 3.0f, barrelThickness);
    EXPECT_NEAR(p3Curl18.x, p3Curl30.x, 1e-4f);
    EXPECT_NEAR(p3Curl18.y, p3Curl30.y, 1e-4f);

    const float   narrowHalfW = 3.f;
    const Vector2 p3Narrow    = EvaluateBreakingWaveProfilePoint(3.f / 7.f, localPhase, narrowHalfW, H, 1.5f, barrelThickness);
    EXPECT_LE(p3Narrow.x, (0.10f + 0.28f) * narrowHalfW + 1e-3f);

    // lipThick clamps barrelThickness to [0.15, 1.5] and thickens lip downward at P4.
    const Vector2 p4MinLo = EvaluateBreakingWaveProfilePoint(4.f / 7.f, localPhase, halfW, H, curlStrength, 0.05f);
    const Vector2 p4Min15 = EvaluateBreakingWaveProfilePoint(4.f / 7.f, localPhase, halfW, H, curlStrength, 0.15f);
    const Vector2 p4Max15 = EvaluateBreakingWaveProfilePoint(4.f / 7.f, localPhase, halfW, H, curlStrength, 1.50f);
    const Vector2 p4MaxHi = EvaluateBreakingWaveProfilePoint(4.f / 7.f, localPhase, halfW, H, curlStrength, 2.50f);
    EXPECT_NEAR(p4MinLo.y, p4Min15.y, 1e-4f);
    EXPECT_NEAR(p4Max15.y, p4MaxHi.y, 1e-4f);
    EXPECT_GT(p4Min15.y, p4Max15.y);

    // Out-of-range / degenerate inputs stay finite and safe.
    for (int i = 0; i <= 70; ++i) {
        const float   v  = static_cast<float>(i) / 70.f;
        const Vector2 pt = EvaluateBreakingWaveProfilePoint(v, localPhase, halfW, H, curlStrength, barrelThickness);
        EXPECT_TRUE(IsFiniteVec2(pt));
    }
    EXPECT_TRUE(IsFiniteVec2(EvaluateBreakingWaveProfilePoint(-0.25f, localPhase, halfW, H, curlStrength, barrelThickness)));
    EXPECT_TRUE(IsFiniteVec2(EvaluateBreakingWaveProfilePoint(1.25f, localPhase, halfW, H, curlStrength, barrelThickness)));
    EXPECT_TRUE(IsFiniteVec2(EvaluateBreakingWaveProfilePoint(0.5f, localPhase, 0.f, H, curlStrength, barrelThickness)));
    EXPECT_TRUE(IsFiniteVec2(EvaluateBreakingWaveProfilePoint(0.5f, localPhase, halfW, 0.f, curlStrength, barrelThickness)));
    EXPECT_TRUE(IsFiniteVec2(EvaluateBreakingWaveProfilePoint(std::numeric_limits<float>::quiet_NaN(), localPhase, halfW, H,
                                                             curlStrength, barrelThickness)));

    // Verify thin-lip overhang and elevated cavity floor across the 2D column cross-section.
    auto bw            = MakeValidBreakingWave({0.f, 0.f}, true);
    bw.directionXZ     = {1.f, 0.f};
    bw.wavelength      = halfW * 2.f;
    bw.waveHeight      = H;
    bw.curlStrength    = curlStrength;
    bw.barrelThickness = barrelThickness;
    bw.autoLoop        = false;
    bw.phase           = localPhase;

    struct OverhangSlice {
        float s         = 0.f;
        float y0        = 0.f;
        float thickness = 0.f;
    };
    std::vector<OverhangSlice> slices;
    for (int i = 0; i <= 180; ++i) {
        const float s   = (static_cast<float>(i) / 180.f) * halfW;
        const auto  col = EvaluateBreakingWaveColumn(bw, {s, 0.f}, 0.0);
        if (col.hasOverhang) {
            ASSERT_EQ(col.interfaceCount, 3u);
            slices.push_back({s, col.interfaces[0].heightOffset,
                              col.interfaces[2].heightOffset - col.interfaces[1].heightOffset});
        }
    }
    ASSERT_GE(slices.size(), 4u);
    const float sMid = 0.5f * (slices.front().s + slices.back().s);
    for (const auto &sl : slices) {
        EXPECT_GT(sl.y0, 0.15f * H);
        if (sl.s >= sMid)
            EXPECT_LT(sl.thickness, 0.25f * H);
    }
    EXPECT_LT(slices.back().thickness, slices.front().thickness);
}

TEST(WaterAnomaly, BreakingWavePlateauCrestEnvelopeMaintainsRidgeAndTapersC1ToZero)
{
    for (const Vector2 &dir : {Vector2{1.f, 0.f}, Vector2{0.6f, 0.8f}}) {
        auto bw         = MakeValidBreakingWave({10.f, -6.f}, true);
        bw.directionXZ  = dir;
        bw.crestLength  = 40.f;
        bw.wavelength   = 18.f;
        bw.waveHeight   = 5.f;
        bw.autoLoop     = false;
        bw.phase        = 0.58f;

        const float   halfL = bw.crestLength * 0.5f;
        const float   halfW = bw.wavelength * 0.5f;
        const Vector2 dirU  = {dir.x / std::sqrt(dir.x * dir.x + dir.y * dir.y),
                               dir.y / std::sqrt(dir.x * dir.x + dir.y * dir.y)};
        const Vector2 right{-dirU.y, dirU.x};

        auto toWorld = [&](float s, float c) {
            return Vector2{bw.centerXZ.x + dirU.x * s + right.x * c, bw.centerXZ.y + dirU.y * s + right.y * c};
        };

        float sFieldPeak = 0.f;
        float fieldPeakH = -1.f;
        float sColPeak   = 0.f;
        float colPeakH   = -1.f;
        for (int i = -90; i <= 90; ++i) {
            const float   s  = (static_cast<float>(i) / 90.f) * halfW;
            const Vector2 pt = toWorld(s, 0.f);
            const auto    f  = EvaluateBreakingWaveField(bw, pt, 0.0);
            if (f.heightOffset > fieldPeakH) {
                fieldPeakH = f.heightOffset;
                sFieldPeak = s;
            }
            const auto col = EvaluateBreakingWaveColumn(bw, pt, 0.0);
            const float topH = col.interfaceCount > 0u ? col.interfaces[col.interfaceCount - 1u].heightOffset : 0.f;
            if (topH > colPeakH) {
                colPeakH = topH;
                sColPeak = s;
            }
        }
        ASSERT_GT(fieldPeakH, 0.5f * bw.waveHeight);
        ASSERT_GT(colPeakH, 0.5f * bw.waveHeight);

        // Middle <= 0.65 * halfL retains >= 95% peak height in both evaluators.
        for (const float frac : {-0.65f, -0.45f, -0.20f, 0.f, 0.20f, 0.45f, 0.65f}) {
            const float c = frac * halfL;
            const auto  f = EvaluateBreakingWaveField(bw, toWorld(sFieldPeak, c), 0.0);
            EXPECT_GE(f.heightOffset, 0.95f * fieldPeakH);

            const auto  col  = EvaluateBreakingWaveColumn(bw, toWorld(sColPeak, c), 0.0);
            const float topH = col.interfaceCount > 0u ? col.interfaces[col.interfaceCount - 1u].heightOffset : 0.f;
            EXPECT_GE(topH, 0.95f * colPeakH);
        }

        // Smooth ramp in transition region (0.68, 0.96).
        const auto midTaper = EvaluateBreakingWaveField(bw, toWorld(sFieldPeak, 0.82f * halfL), 0.0);
        EXPECT_GT(midTaper.heightOffset, 0.05f * fieldPeakH);
        EXPECT_LT(midTaper.heightOffset, 0.85f * fieldPeakH);

        // C1 continuity just inside 0.96 * halfL.
        const auto nearEnd = EvaluateBreakingWaveField(bw, toWorld(sFieldPeak, 0.955f * halfL), 0.0);
        EXPECT_NEAR(nearEnd.heightOffset, 0.f, 0.03f * bw.waveHeight);
        EXPECT_NEAR(nearEnd.slopeXZ.x, 0.f, 0.1f);
        EXPECT_NEAR(nearEnd.slopeXZ.y, 0.f, 0.1f);

        // Zero heightOffset and zero slopeXZ at |c| >= 0.96 * halfL.
        for (const float frac : {-1.25f, -1.0f, -0.96f, 0.96f, 0.98f, 1.0f, 1.25f}) {
            const float c = frac * halfL;
            const auto  f = EvaluateBreakingWaveField(bw, toWorld(sFieldPeak, c), 0.0);
            EXPECT_FLOAT_EQ(f.heightOffset, 0.f);
            EXPECT_FLOAT_EQ(f.slopeXZ.x, 0.f);
            EXPECT_FLOAT_EQ(f.slopeXZ.y, 0.f);

            const auto col = EvaluateBreakingWaveColumn(bw, toWorld(sColPeak, c), 0.0);
            EXPECT_FALSE(col.hasOverhang);
            ASSERT_GE(col.interfaceCount, 1u);
            EXPECT_FLOAT_EQ(col.interfaces[0].heightOffset, 0.f);
        }
    }
}

TEST(WaterAnomaly, EvaluateBreakingWaveColumnResolvesOverhangIntervalsAndBoundaries)
{
    auto bw            = MakeValidBreakingWave({12.f, -8.f}, true);
    bw.directionXZ     = {1.f, 0.f};
    bw.crestLength     = 36.f;
    bw.wavelength      = 18.f;
    bw.waveHeight      = 6.f;
    bw.curlStrength    = 0.9f;
    bw.barrelThickness = 0.7f;
    bw.autoLoop        = false;
    bw.phase           = 0.58f;

    const float halfW = bw.wavelength * 0.5f;

    // Outside OBB: 1 neutral base-sea interface/interval.
    for (const Vector2 &outPt : {Vector2{100.f, 100.f}, Vector2{bw.centerXZ.x + halfW + 0.5f, bw.centerXZ.y}}) {
        const auto col = EvaluateBreakingWaveColumn(bw, outPt, 0.0);
        EXPECT_FALSE(col.insideOuter);
        EXPECT_FALSE(col.insideSeam);
        EXPECT_FALSE(col.hasOverhang);
        EXPECT_EQ(col.interfaceCount, 1u);
        EXPECT_EQ(col.intervalCount, 1u);
        EXPECT_FLOAT_EQ(col.interfaces[0].heightOffset, 0.f);
        EXPECT_FALSE(col.interfaces[0].isCeiling);
        EXPECT_TRUE(col.intervals[0].isBaseSea);
        EXPECT_FLOAT_EQ(col.intervals[0].topOffset, 0.f);
    }

    // Inside OBB outside overhang (back slope and ahead of lip).
    for (const float s : {-0.35f * halfW, 0.45f * halfW}) {
        const auto col = EvaluateBreakingWaveColumn(bw, {bw.centerXZ.x + s, bw.centerXZ.y}, 0.0);
        EXPECT_TRUE(col.insideOuter);
        EXPECT_FALSE(col.hasOverhang);
        EXPECT_EQ(col.interfaceCount, 1u);
        EXPECT_EQ(col.intervalCount, 1u);
        EXPECT_FALSE(col.interfaces[0].isCeiling);
        EXPECT_GT(col.interfaces[0].normal.y, 0.f);
        EXPECT_TRUE(col.intervals[0].isBaseSea);
        EXPECT_FLOAT_EQ(col.intervals[0].topOffset, col.interfaces[0].heightOffset);
        EXPECT_FLOAT_EQ(col.intervals[0].topInterface.heightOffset, col.interfaces[0].heightOffset);
    }

    // Inside overhang under lip (locate midpoint between P4.x and P3.x).
    const Vector2 p3       = EvaluateBreakingWaveProfilePoint(3.f / 7.f, bw.phase, halfW, bw.waveHeight, bw.curlStrength, bw.barrelThickness);
    const Vector2 p4       = EvaluateBreakingWaveProfilePoint(4.f / 7.f, bw.phase, halfW, bw.waveHeight, bw.curlStrength, bw.barrelThickness);
    const float   sOver    = 0.5f * (p3.x + p4.x);
    const auto    overCol  = EvaluateBreakingWaveColumn(bw, {bw.centerXZ.x + sOver, bw.centerXZ.y}, 0.0);
    EXPECT_TRUE(overCol.insideOuter);
    EXPECT_TRUE(overCol.hasOverhang);
    ASSERT_EQ(overCol.interfaceCount, 3u);
    ASSERT_EQ(overCol.intervalCount, 2u);

    const float y0 = overCol.interfaces[0].heightOffset;
    const float y1 = overCol.interfaces[1].heightOffset;
    const float y2 = overCol.interfaces[2].heightOffset;
    EXPECT_LT(y0, y1);
    EXPECT_LT(y1, y2);

    EXPECT_FALSE(overCol.interfaces[0].isCeiling);
    EXPECT_GT(overCol.interfaces[0].normal.y, 0.f);
    EXPECT_TRUE(overCol.interfaces[1].isCeiling);
    EXPECT_LT(overCol.interfaces[1].normal.y, 0.f);
    EXPECT_FALSE(overCol.interfaces[2].isCeiling);
    EXPECT_GT(overCol.interfaces[2].normal.y, 0.f);

    EXPECT_TRUE(overCol.intervals[0].isBaseSea);
    EXPECT_FLOAT_EQ(overCol.intervals[0].topOffset, y0);
    EXPECT_FLOAT_EQ(overCol.intervals[0].topInterface.heightOffset, y0);
    EXPECT_FALSE(overCol.intervals[1].isBaseSea);
    EXPECT_FLOAT_EQ(overCol.intervals[1].bottomOffset, y1);
    EXPECT_FLOAT_EQ(overCol.intervals[1].topOffset, y2);
    EXPECT_TRUE(overCol.intervals[1].bottomInterface.isCeiling);
    EXPECT_FALSE(overCol.intervals[1].topInterface.isCeiling);
    EXPECT_GT(overCol.foamFactor, 0.f);

    // Disabled / SPILLING / NaN / zero-dir boundary cases.
    auto disabled = bw;
    disabled.enabled = false;
    const auto disCol = EvaluateBreakingWaveColumn(disabled, {bw.centerXZ.x + sOver, bw.centerXZ.y}, 0.0);
    EXPECT_FALSE(disCol.insideOuter);
    EXPECT_FALSE(disCol.hasOverhang);
    EXPECT_EQ(disCol.interfaceCount, 1u);
    EXPECT_EQ(disCol.intervalCount, 1u);
    EXPECT_TRUE(disCol.intervals[0].isBaseSea);
    EXPECT_FLOAT_EQ(disCol.interfaces[0].heightOffset, 0.f);

    auto spilling = bw;
    spilling.mode = BreakingWaveMode::SPILLING;
    const auto spillCol = EvaluateBreakingWaveColumn(spilling, {bw.centerXZ.x + sOver, bw.centerXZ.y}, 0.0);
    EXPECT_FALSE(spillCol.hasOverhang);
    EXPECT_EQ(spillCol.interfaceCount, 1u);
    EXPECT_EQ(spillCol.intervalCount, 1u);
    EXPECT_TRUE(spillCol.intervals[0].isBaseSea);

    auto badDir = bw;
    badDir.directionXZ = {0.f, 0.f};
    const auto badDirCol = EvaluateBreakingWaveColumn(badDir, {bw.centerXZ.x + sOver, bw.centerXZ.y}, 0.0);
    EXPECT_FALSE(badDirCol.hasOverhang);
    EXPECT_LE(badDirCol.interfaceCount, BreakingWaveColumnSample::MAX_INTERFACES);
    EXPECT_LE(badDirCol.intervalCount, BreakingWaveColumnSample::MAX_INTERVALS);

    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const auto  nanCol = EvaluateBreakingWaveColumn(bw, {nanVal, 0.f}, 0.0);
    EXPECT_FALSE(nanCol.hasOverhang);
    EXPECT_LE(nanCol.interfaceCount, BreakingWaveColumnSample::MAX_INTERFACES);
    for (uint32_t i = 0; i < nanCol.interfaceCount; ++i)
        EXPECT_TRUE(std::isfinite(nanCol.interfaces[i].heightOffset));
}

TEST(WaterAnomaly, BreakingWave3DPointSamplingAndSubmersionDistinguishAirCavityFromLipLayer)
{
    auto bw            = MakeValidBreakingWave({0.f, 0.f}, true);
    bw.directionXZ     = {0.6f, 0.8f};
    bw.crestLength     = 36.f;
    bw.wavelength      = 18.f;
    bw.waveHeight      = 6.f;
    bw.curlStrength    = 0.9f;
    bw.barrelThickness = 0.85f;
    bw.autoLoop        = false;
    bw.phase           = 0.58f;

    const float halfW = bw.wavelength * 0.5f;
    const Vector2 p3  = EvaluateBreakingWaveProfilePoint(3.f / 7.f, bw.phase, halfW, bw.waveHeight, bw.curlStrength, bw.barrelThickness);
    const Vector2 p4  = EvaluateBreakingWaveProfilePoint(4.f / 7.f, bw.phase, halfW, bw.waveHeight, bw.curlStrength, bw.barrelThickness);

    // Search overhang slice with well-separated air pocket (y1 - y0) and lip (y2 - y1).
    Vector2                  probeXZ{};
    BreakingWaveColumnSample probeCol{};
    bool                     foundSlice = false;
    for (int i = 0; i <= 40; ++i) {
        const float   t   = static_cast<float>(i) / 40.f;
        const float   s   = p4.x + t * (p3.x - p4.x);
        const Vector2 pt  = {s * 0.6f, s * 0.8f};
        const auto    col = EvaluateBreakingWaveColumn(bw, pt, 0.0);
        if (col.hasOverhang && col.interfaceCount == 3u &&
            (col.interfaces[1].heightOffset - col.interfaces[0].heightOffset) > 0.35f &&
            (col.interfaces[2].heightOffset - col.interfaces[1].heightOffset) > 0.15f) {
            probeXZ    = pt;
            probeCol   = col;
            foundSlice = true;
            break;
        }
    }
    ASSERT_TRUE(foundSlice);

    const float y0 = probeCol.interfaces[0].heightOffset;
    const float y1 = probeCol.interfaces[1].heightOffset;
    const float y2 = probeCol.interfaces[2].heightOffset;

    const float baseElev = 10.f;
    const float bedElev  = -10.f;

    GerstnerWaveConfig zeroGerstner;
    zeroGerstner.waveCount = 0;
    OceanBodyParams params;
    params.seaLevel                     = baseElev;
    params.bedElevation                 = bedElev;
    params.fft.enabled                  = false;
    params.procedural.shoreline.enabled = false;
    params.breakingWaves                = {bw};

    OceanWaterBody ocean(Uuid::Create(), params, std::make_unique<GerstnerWaveSimulator>(zeroGerstner),
                         std::make_unique<InfiniteOceanGeometry>());
    ocean.Step(0.0, 0.0);
    const auto surface = ocean.CaptureSurface();

    WaterSnapshot snapshot;
    snapshot.wavePhaseSeconds = 0.0;
    snapshot.bodies           = {surface};

    // 1. Inside barrel air cavity (y0, y1): resolves against lower water floor y0 -> NOT submerged.
    const float yAir   = baseElev + 0.5f * (y0 + y1);
    const float rAir   = std::min(0.12f, 0.30f * (y1 - y0));
    const auto  fAir   = EvaluateBreakingWaveFieldAtPoint(bw, {probeXZ.x, yAir, probeXZ.y}, baseElev, 0.0);
    EXPECT_TRUE(fAir.insideOuter);
    EXPECT_NEAR(fAir.heightOffset, y0, 1e-4f);

    WaterSurfaceSample sAir;
    ASSERT_FALSE(surface->SampleSurface({probeXZ.x, yAir, probeXZ.y}, WaterGlobalState{}, sAir));
    EXPECT_NEAR(sAir.surfaceHeight, baseElev + y0, 1e-3f);

    WaterSubmersionResult subAir;
    ASSERT_FALSE(EvaluateWaterSubmersion(snapshot, {{probeXZ.x, yAir, probeXZ.y}, rAir}, subAir));
    EXPECT_FALSE(subAir.submerged);
    EXPECT_FLOAT_EQ(subAir.submergedRatio, 0.f);

    // 2. Inside overhanging lip layer [y1, y2]: resolves against y2 with lip-bounded waterDepth and surge velocity.
    const float yLip = baseElev + 0.5f * (y1 + y2);
    const auto  fLip = EvaluateBreakingWaveFieldAtPoint(bw, {probeXZ.x, yLip, probeXZ.y}, baseElev, 0.0);
    EXPECT_TRUE(fLip.insideOuter);
    EXPECT_NEAR(fLip.heightOffset, y2, 1e-4f);
    EXPECT_GT(fLip.velocityXZ.x * 0.6f + fLip.velocityXZ.y * 0.8f, 0.f);

    WaterSurfaceSample sLip;
    ASSERT_FALSE(surface->SampleSurface({probeXZ.x, yLip, probeXZ.y}, WaterGlobalState{}, sLip));
    EXPECT_NEAR(sLip.surfaceHeight, baseElev + y2, 1e-3f);
    EXPECT_NEAR(sLip.waterDepth, y2 - y1, 1e-2f);
    EXPECT_LT(sLip.waterDepth, (baseElev + y2) - bedElev - 1.f);
    EXPECT_GT(sLip.velocity.x * 0.6f + sLip.velocity.z * 0.8f, 0.f);

    WaterSubmersionResult subLip;
    ASSERT_FALSE(EvaluateWaterSubmersion(snapshot, {{probeXZ.x, yLip, probeXZ.y}, 0.05f}, subLip));
    EXPECT_TRUE(subLip.submerged);
    EXPECT_GT(subLip.submergedRatio, 0.f);

    // 3. Above y2: resolves to y2 and reports NOT submerged.
    const float yAbove = baseElev + y2 + 2.f;
    const auto  fAbove = EvaluateBreakingWaveFieldAtPoint(bw, {probeXZ.x, yAbove, probeXZ.y}, baseElev, 0.0);
    EXPECT_NEAR(fAbove.heightOffset, y2, 1e-4f);

    WaterSurfaceSample sAbove;
    ASSERT_FALSE(surface->SampleSurface({probeXZ.x, yAbove, probeXZ.y}, WaterGlobalState{}, sAbove));
    EXPECT_NEAR(sAbove.surfaceHeight, baseElev + y2, 1e-3f);

    WaterSubmersionResult subAbove;
    ASSERT_FALSE(EvaluateWaterSubmersion(snapshot, {{probeXZ.x, yAbove, probeXZ.y}, 0.1f}, subAbove));
    EXPECT_FALSE(subAbove.submerged);

    // 4. Below y0 in base sea interval: resolves to y0 with full sea depth.
    const float ySea = baseElev + y0 - 1.5f;
    const auto  fSea = EvaluateBreakingWaveFieldAtPoint(bw, {probeXZ.x, ySea, probeXZ.y}, baseElev, 0.0);
    EXPECT_NEAR(fSea.heightOffset, y0, 1e-4f);

    WaterSurfaceSample sSea;
    ASSERT_FALSE(surface->SampleSurface({probeXZ.x, ySea, probeXZ.y}, WaterGlobalState{}, sSea));
    EXPECT_NEAR(sSea.surfaceHeight, baseElev + y0, 1e-3f);
    EXPECT_NEAR(sSea.waterDepth, (baseElev + y0) - bedElev, 1e-2f);

    WaterSubmersionResult subSea;
    ASSERT_FALSE(EvaluateWaterSubmersion(snapshot, {{probeXZ.x, ySea, probeXZ.y}, 0.1f}, subSea));
    EXPECT_TRUE(subSea.submerged);

    // NaN worldPos.y or disabled wave remains finite and safe.
    const auto fNan = EvaluateBreakingWaveFieldAtPoint(
        bw, {probeXZ.x, std::numeric_limits<float>::quiet_NaN(), probeXZ.y}, baseElev, 0.0);
    EXPECT_TRUE(std::isfinite(fNan.heightOffset));
}

TEST(WaterAnomaly, EvaluateAnomalyEmittersPlacesBreakingLipAtExactP3Tip)
{
    for (const auto &[dir, phase] : {std::pair<Vector2, float>{{0.6f, 0.8f}, 0.58f},
                                      std::pair<Vector2, float>{{1.f, 0.f}, 0.64f}}) {
        auto bw            = MakeValidBreakingWave({14.f, -22.f}, true);
        bw.directionXZ     = dir;
        bw.crestLength     = 36.f;
        bw.wavelength      = 18.f;
        bw.waveHeight      = 6.f;
        bw.curlStrength    = 0.9f;
        bw.barrelThickness = 0.7f;
        bw.autoLoop        = false;
        bw.phase           = phase;

        const float   baseElev = 5.5f;
        const float   halfW    = bw.wavelength * 0.5f;
        const Vector2 tip      = EvaluateBreakingWaveProfilePoint(3.f / 7.f, phase, halfW, bw.waveHeight,
                                                                  bw.curlStrength, bw.barrelThickness);

        const float   dirLen = std::sqrt(dir.x * dir.x + dir.y * dir.y);
        const Vector2 dirU   = {dir.x / dirLen, dir.y / dirLen};

        std::array<OceanBreakingWaveFeature, 1> bws = {bw};
        std::vector<WaterAnomalyEmitter>        out;
        EvaluateAnomalyEmitters({}, bws, baseElev, 0.0, out);

        const auto it = std::find_if(out.begin(), out.end(), [](const WaterAnomalyEmitter &e) {
            return e.kind == WaterAnomalyEmitterKind::BREAKING_LIP;
        });
        ASSERT_NE(it, out.end());
        EXPECT_NEAR(it->position.x, bw.centerXZ.x + tip.x * dirU.x, 1e-3f);
        EXPECT_NEAR(it->position.y, baseElev + tip.y, 1e-3f);
        EXPECT_NEAR(it->position.z, bw.centerXZ.y + tip.x * dirU.y, 1e-3f);
    }
}

TEST(WaterAnomaly, ValidateFloatLowerBoundariesHugeDirectionAndLargePhaseStep)
{
    // Exact IEEE-754 float lower bounds 0.01f must pass without double promotion rejection.
    {
        auto wp       = MakeValidWhirlpool();
        wp.coreRadius = 0.01f;
        EXPECT_FALSE(ValidateOceanWhirlpoolFeature(wp).has_value());

        auto bw            = MakeValidBreakingWave();
        bw.barrelThickness = 0.01f;
        EXPECT_FALSE(ValidateOceanBreakingWaveFeature(bw).has_value());
    }

    // Huge finite directionXZ: either rejected by validation or produces finite disturbance/field without NaN.
    {
        auto bw             = MakeValidBreakingWave({0.f, 0.f}, true);
        bw.directionXZ      = {1e20f, 0.f};
        bw.autoLoop         = false;
        bw.phase            = 0.58f;
        bw.emitImpactRipple = true;

        const auto valErr = ValidateOceanBreakingWaveFeature(bw);
        const auto f      = EvaluateBreakingWaveField(bw, {1.f, 0.f}, 0.0);
        EXPECT_TRUE(std::isfinite(f.heightOffset));
        EXPECT_TRUE(IsFiniteVec2(f.slopeXZ));
        EXPECT_TRUE(IsFiniteVec2(f.velocityXZ));
        EXPECT_TRUE(std::isfinite(f.foamFactor));

        if (!valErr.has_value()) {
            GerstnerWaveConfig zeroGerstner;
            zeroGerstner.waveCount = 0u;
            OceanBodyParams params;
            params.fft.enabled   = false;
            params.breakingWaves = {bw};
            auto composite       = std::make_unique<CompositeWaveSimulator>();
            composite->AddSimulator(std::make_unique<GerstnerWaveSimulator>(zeroGerstner));
            composite->AddSimulator(std::make_unique<WaveParticleSimulator>());
            OceanWaterBody body(Uuid::Create(), params, std::move(composite), std::make_unique<InfiniteOceanGeometry>());
            body.Step(0.1, 1.0);
            std::array<Vector4, WaterStateLimits::MAX_GPU_WAVE_IMPULSES> origins{};
            std::array<Vector4, WaterStateLimits::MAX_GPU_WAVE_IMPULSES> amps{};
            uint32_t                                                    count = 0u;
            body.GetWaveSimulator()->CaptureField()->ExportGpuImpulses(origins, amps, count);
            for (uint32_t i = 0; i < count; ++i) {
                EXPECT_TRUE(std::isfinite(origins[i].x) && std::isfinite(origins[i].y) && std::isfinite(origins[i].z));
                EXPECT_TRUE(std::isfinite(amps[i].x) && std::isfinite(amps[i].y) && std::isfinite(amps[i].z));
            }
        }
    }

    // Huge wavePhaseSeconds with emitImpactRipple must not hit uint64_t cast UB or produce NaN.
    {
        auto bw             = MakeValidBreakingWave({0.f, 0.f}, true);
        bw.autoLoop         = true;
        bw.cycleDuration    = 1.f;
        bw.emitImpactRipple = true;

        GerstnerWaveConfig zeroGerstner;
        zeroGerstner.waveCount = 0u;
        OceanBodyParams params;
        params.fft.enabled   = false;
        params.breakingWaves = {bw};
        auto composite       = std::make_unique<CompositeWaveSimulator>();
        composite->AddSimulator(std::make_unique<GerstnerWaveSimulator>(zeroGerstner));
        composite->AddSimulator(std::make_unique<WaveParticleSimulator>());
        OceanWaterBody body(Uuid::Create(), params, std::move(composite), std::make_unique<InfiniteOceanGeometry>());
        body.Step(0.1, 1e22);

        WaterSurfaceSample s;
        ASSERT_FALSE(body.CaptureSurface()->SampleSurface({0.f, 0.f, 0.f}, WaterGlobalState{}, s));
        EXPECT_TRUE(std::isfinite(s.surfaceHeight));
        EXPECT_TRUE(IsFiniteVec3(s.normal));
    }
}

TEST(WaterAnomaly, EvaluateWhirlpoolFieldPolarFunnelCenterKeepsContinuousFftAttenuation)
{
    const auto wp         = MakeValidWhirlpool({10.f, -20.f}, WhirlpoolMode::POLAR_FUNNEL, true);
    const auto atCenter   = EvaluateWhirlpoolField(wp, {10.f, -20.f}, 0.5);
    const auto nearCenter = EvaluateWhirlpoolField(wp, {10.01f, -20.f}, 0.5);

    EXPECT_TRUE(atCenter.insideOuter);
    EXPECT_TRUE(atCenter.insideSeam);
    EXPECT_NEAR(atCenter.fftAttenuation, 0.20f, 1e-4f);
    EXPECT_NEAR(atCenter.fftAttenuation, nearCenter.fftAttenuation, 1e-3f);
    EXPECT_TRUE(std::isfinite(atCenter.heightOffset));
    EXPECT_TRUE(IsFiniteVec2(atCenter.slopeXZ));
    EXPECT_TRUE(IsFiniteVec2(atCenter.velocityXZ));
}

TEST(WaterAnomaly, LegacyWhirlpoolEvaluatesDrawdownWhenCoreExceedsDefaultSeamRatio)
{
    GerstnerWaveConfig zeroGerstner;
    zeroGerstner.waveCount = 0u;

    OceanBodyParams params;
    params.seaLevel                            = 0.f;
    params.fft.enabled                         = false;
    params.procedural.shoreline.enabled        = false;
    params.procedural.whirlpool.enabled        = true;
    params.procedural.whirlpool.centerXZ       = {0.f, 0.f};
    params.procedural.whirlpool.outerRadius    = 10.f;
    params.procedural.whirlpool.coreRadius     = 8.f;
    params.procedural.whirlpool.drawdownDepth  = 4.f;
    params.procedural.whirlpool.tangentialSpeed = 6.f;
    params.whirlpools.clear();

    EXPECT_FALSE(ValidateOceanBodyParams(params).has_value());

    OceanWaterBody ocean(Uuid::Create(), params, std::make_unique<GerstnerWaveSimulator>(zeroGerstner),
                         std::make_unique<InfiniteOceanGeometry>());
    ocean.Step(0.0, 0.0);

    WaterSurfaceSample sample;
    ASSERT_FALSE(ocean.CaptureSurface()->SampleSurface({2.f, 0.f, 0.f}, WaterGlobalState{}, sample));
    EXPECT_TRUE(sample.insideWaterBody);
    EXPECT_LT(sample.surfaceHeight, -1.f);
}

TEST(WaterAnomaly, SnapshotBedHeightProviderPreservesLipDepthAndMarksDryAboveLip)
{
    class ConfigurableBed final : public IWaterBedHeightProvider {
    public:
        explicit ConfigurableBed(float h) : bedHeight(h) {}
        bool QueryBedHeight(const Vector3 &, float &outBedHeight) const override
        {
            outBedHeight = bedHeight;
            return true;
        }
        float bedHeight = -30.f;
    };

    auto bw            = MakeValidBreakingWave({0.f, 0.f}, true);
    bw.directionXZ     = {1.f, 0.f};
    bw.crestLength     = 36.f;
    bw.wavelength      = 18.f;
    bw.waveHeight      = 6.f;
    bw.curlStrength    = 0.9f;
    bw.barrelThickness = 0.85f;
    bw.autoLoop        = false;
    bw.phase           = 0.58f;

    const float   halfW = bw.wavelength * 0.5f;
    const Vector2 p3    = EvaluateBreakingWaveProfilePoint(3.f / 7.f, bw.phase, halfW, bw.waveHeight, bw.curlStrength, bw.barrelThickness);
    const Vector2 p4    = EvaluateBreakingWaveProfilePoint(4.f / 7.f, bw.phase, halfW, bw.waveHeight, bw.curlStrength, bw.barrelThickness);

    Vector2                  probeXZ{};
    BreakingWaveColumnSample probeCol{};
    bool                     foundSlice = false;
    for (int i = 0; i <= 40; ++i) {
        const float   t   = static_cast<float>(i) / 40.f;
        const float   s   = p4.x + t * (p3.x - p4.x);
        const Vector2 pt  = {s, 0.f};
        const auto    col = EvaluateBreakingWaveColumn(bw, pt, 0.0);
        if (col.hasOverhang && col.interfaceCount == 3u &&
            (col.interfaces[1].heightOffset - col.interfaces[0].heightOffset) > 0.35f &&
            (col.interfaces[2].heightOffset - col.interfaces[1].heightOffset) > 0.15f) {
            probeXZ    = pt;
            probeCol   = col;
            foundSlice = true;
            break;
        }
    }
    ASSERT_TRUE(foundSlice);

    const float y1       = probeCol.interfaces[1].heightOffset;
    const float y2       = probeCol.interfaces[2].heightOffset;
    const float lipThick = y2 - y1;
    const float baseElev = 10.f;
    const float yLip     = baseElev + 0.5f * (y1 + y2);

    GerstnerWaveConfig zeroGerstner;
    zeroGerstner.waveCount = 0u;
    OceanBodyParams params;
    params.seaLevel                     = baseElev;
    params.bedElevation                 = -30.f;
    params.fft.enabled                  = false;
    params.procedural.shoreline.enabled = false;
    params.breakingWaves                = {bw};

    OceanWaterBody ocean(Uuid::Create(), params, std::make_unique<GerstnerWaveSimulator>(zeroGerstner),
                         std::make_unique<InfiniteOceanGeometry>());
    ocean.Step(0.0, 0.0);

    // Deep seabed at -30m must NOT inflate thin curling lip depth beyond (y2 - y1).
    {
        WaterSnapshot snapshot;
        snapshot.bodies            = {ocean.CaptureSurface()};
        snapshot.bedHeightProvider = std::make_shared<ConfigurableBed>(-30.f);

        WaterSurfaceSample sLip;
        ASSERT_FALSE(snapshot.SampleSurface({probeXZ.x, yLip, probeXZ.y}, sLip));
        EXPECT_TRUE(sLip.insideWaterBody);
        EXPECT_LE(sLip.waterDepth, lipThick + 1e-4f);
        EXPECT_NEAR(sLip.waterDepth, lipThick, 1e-2f);
    }

    // Terrain bed just below lip top clamps lip waterDepth to (surfaceHeight - bedHeight).
    {
        WaterSnapshot snapshot;
        snapshot.bodies            = {ocean.CaptureSurface()};
        snapshot.bedHeightProvider = std::make_shared<ConfigurableBed>(baseElev + y2 - 0.05f);

        WaterSurfaceSample sShallow;
        ASSERT_FALSE(snapshot.SampleSurface({probeXZ.x, yLip, probeXZ.y}, sShallow));
        EXPECT_TRUE(sShallow.insideWaterBody);
        EXPECT_NEAR(sShallow.waterDepth, 0.05f, 1e-2f);
    }

    // Terrain bed above lip surfaceHeight marks dry land.
    {
        WaterSnapshot snapshot;
        snapshot.bodies            = {ocean.CaptureSurface()};
        snapshot.bedHeightProvider = std::make_shared<ConfigurableBed>(baseElev + y2 + 2.f);

        WaterSurfaceSample sDry;
        ASSERT_FALSE(snapshot.SampleSurface({probeXZ.x, yLip, probeXZ.y}, sDry));
        EXPECT_FALSE(sDry.insideWaterBody);
        EXPECT_FLOAT_EQ(sDry.waterDepth, 0.f);
    }
}
