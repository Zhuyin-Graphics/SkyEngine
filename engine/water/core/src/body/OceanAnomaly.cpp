//
// Created on 2026/12/22.
//

#include <water/body/OceanAnomaly.h>

#include "WaterValidation.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace sky::water {
    namespace {
        constexpr float kPi = 3.14159265359f;

        float Smoothstep(float edge0, float edge1, float x) noexcept
        {
            const float denom = edge1 - edge0;
            if (std::abs(denom) <= 1e-6f)
                return x >= edge1 ? 1.f : 0.f;
            const float t = std::clamp((x - edge0) / denom, 0.f, 1.f);
            return t * t * (3.f - 2.f * t);
        }

        float SmoothstepDeriv(float edge0, float edge1, float x) noexcept
        {
            const float denom = edge1 - edge0;
            if (std::abs(denom) <= 1e-6f)
                return 0.f;
            const float t = (x - edge0) / denom;
            if (t <= 0.f || t >= 1.f)
                return 0.f;
            return (6.f * t * (1.f - t)) / denom;
        }

        Vector2 NormalizeDir2(const Vector2 &v, const Vector2 &fallback) noexcept
        {
            const float lenSq = v.x * v.x + v.y * v.y;
            if (!std::isfinite(lenSq) || lenSq <= 1e-8f)
                return fallback;
            const float inv = 1.f / std::sqrt(lenSq);
            return {v.x * inv, v.y * inv};
        }

        float BreakingAmpPhase(float p) noexcept
        {
            return Smoothstep(0.f, 0.30f, p) * (1.f - Smoothstep(0.70f, 1.f, p));
        }

        float WhirlpoolSpiralFreq(const OceanWhirlpoolFeature &feature) noexcept
        {
            return 1.6f + 0.15f * std::abs(feature.tangentialSpeed);
        }

        Vector2 LerpVec2(const Vector2 &a, const Vector2 &b, float t) noexcept
        {
            return {std::lerp(a.x, b.x, t), std::lerp(a.y, b.y, t)};
        }

        Vector2 CatmullRom2D(const Vector2 &p0,
                              const Vector2 &p1,
                              const Vector2 &p2,
                              const Vector2 &p3,
                              float          t) noexcept
        {
            const float t2 = t * t;
            const float t3 = t2 * t;
            return {
                0.5f * ((2.f * p1.x) + (-p0.x + p2.x) * t + (2.f * p0.x - 5.f * p1.x + 4.f * p2.x - p3.x) * t2 +
                        (-p0.x + 3.f * p1.x - 3.f * p2.x + p3.x) * t3),
                0.5f * ((2.f * p1.y) + (-p0.y + p2.y) * t + (2.f * p0.y - 5.f * p1.y + 4.f * p2.y - p3.y) * t2 +
                        (-p0.y + 3.f * p1.y - 3.f * p2.y + p3.y) * t3),
            };
        }

        float EvaluateBreakingWaveTrailFoam(const OceanBreakingWaveFeature &feature,
                                            float                           s,
                                            float                           crestMask,
                                            float                           p) noexcept
        {
            if (feature.trailLength <= 0.01f || s > 0.5f || s < -feature.trailLength)
                return 0.f;
            const float plungeActive = Smoothstep(0.45f, 0.65f, p) * (1.f - Smoothstep(0.88f, 1.f, p));
            const float trailU       = std::clamp((-s) / feature.trailLength, 0.f, 1.f);
            const float trailDecay   = (1.f - trailU) * (1.f - trailU);
            return feature.foamIntensity * (0.35f + 0.65f * plungeActive) * crestMask * trailDecay;
        }

        struct RibbonEvalSample {
            float sFinal    = 0.f;
            float yFinal    = 0.f;
            float envC      = 0.f;
            float env       = 0.f;
            float ampPhase  = 0.f;
            float curlPhase = 0.f;
        };

        RibbonEvalSample EvaluateRibbonSurfaceCS(const OceanBreakingWaveFeature &feature,
                                                 float                           halfL,
                                                 float                           halfW,
                                                 float                           overlap,
                                                 float                           p,
                                                 float                           cArg,
                                                 float                           vArg) noexcept
        {
            const float u        = std::clamp(0.5f + cArg / (2.f * (halfL + overlap)), 0.f, 1.f);
            const float v        = std::clamp(vArg, 0.f, 1.f);
            const float sBase    = (v * 2.f - 1.f) * (halfW + overlap);
            const float envC     = 1.f - Smoothstep(0.68f, 0.96f, std::abs(cArg) / halfL);
            const float envS     = 1.f - Smoothstep(0.84f, 1.f, std::abs(sBase) / (0.94f * halfW));
            const float env      = envC * envS;
            const float pLocal   = std::clamp(p + (u - 0.5f) * 0.32f, 0.f, 1.f);
            const Vector2 pCurve = EvaluateBreakingWaveProfilePoint(v, pLocal, halfW, feature.waveHeight,
                                                                     feature.curlStrength, feature.barrelThickness);
            return {
                .sFinal    = std::lerp(sBase, pCurve.x, env),
                .yFinal    = pCurve.y * env,
                .envC      = envC,
                .env       = env,
                .ampPhase  = BreakingAmpPhase(pLocal),
                .curlPhase = Smoothstep(0.22f, 0.62f, pLocal) * (1.f - Smoothstep(0.86f, 1.f, pLocal)),
            };
        }

        Vector3 EvaluateRibbonPoint3D(const OceanBreakingWaveFeature &feature,
                                      float                           halfL,
                                      float                           halfW,
                                      float                           overlap,
                                      float                           p,
                                      const Vector2                  &dir,
                                      const Vector2                  &right,
                                      float                           cArg,
                                      float                           vArg) noexcept
        {
            const auto rs = EvaluateRibbonSurfaceCS(feature, halfL, halfW, overlap, p, cArg, vArg);
            return {
                right.x * cArg + dir.x * rs.sFinal,
                rs.yFinal,
                right.y * cArg + dir.y * rs.sFinal,
            };
        }

        BreakingWaveColumnSample MakeNeutralColumnSample(bool insideOuter, bool insideSeam) noexcept
        {
            BreakingWaveColumnSample out;
            out.insideOuter = insideOuter;
            out.insideSeam  = insideSeam;
            const BreakingWaveVerticalInterface flatIface{
                .heightOffset = 0.f,
                .normal       = {0.f, 1.f, 0.f},
                .velocityXZ   = {},
                .foamFactor   = 0.f,
                .isCeiling    = false,
            };
            out.interfaces[0]  = flatIface;
            out.interfaceCount = 1u;
            out.intervals[0]   = BreakingWaveWaterInterval{
                .bottomOffset    = -std::numeric_limits<float>::infinity(),
                .topOffset       = 0.f,
                .isBaseSea       = true,
                .bottomInterface = {},
                .topInterface    = flatIface,
            };
            out.intervalCount = 1u;
            return out;
        }
    } // namespace

    WaterStatus ValidateOceanWhirlpoolFeature(const OceanWhirlpoolFeature &value)
    {
        if (static_cast<uint32_t>(value.mode) >= static_cast<uint32_t>(WhirlpoolMode::END))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WhirlpoolMode"};
        if (!detail::FiniteVec2(value.centerXZ))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Non-finite whirlpool centerXZ"};
        if (!detail::InRange(value.outerRadius, 0.1f, WaterStateLimits::MAX_WHIRLPOOL_RADIUS) ||
            !detail::InRange(value.coreRadius, 0.01f, WaterStateLimits::MAX_WHIRLPOOL_RADIUS) ||
            !detail::InRange(value.seamRadiusRatio, 0.55f, 0.90f)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid whirlpool radii or seamRadiusRatio"};
        }
        const float seamRadius = value.seamRadiusRatio * value.outerRadius;
        if (!(value.coreRadius < seamRadius && seamRadius < value.outerRadius))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Whirlpool requires 0 < coreRadius < seamRadius < outerRadius"};
        if (!detail::InRange(value.tangentialSpeed, -WaterStateLimits::MAX_SPEED, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(value.inflowSpeed, -WaterStateLimits::MAX_SPEED, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(value.drawdownDepth, 0.0f, WaterStateLimits::MAX_DEPTH)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid whirlpool speed or drawdownDepth"};
        }
        if (value.spiralArms == 0u || value.spiralArms > 32u ||
            !detail::InRange(value.spiralTwist, -20.0f, 20.0f) ||
            !detail::InRange(value.spiralWaveAmp, 0.0f, WaterStateLimits::MAX_WAVE_AMPLITUDE) ||
            !detail::InRange(value.foamIntensity, 0.0f, 10.0f) ||
            !detail::InRange(value.throatMist, 0.0f, 10.0f)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid whirlpool spiral or foam parameters"};
        }
        return {};
    }

    WaterStatus ValidateOceanBreakingWaveFeature(const OceanBreakingWaveFeature &value)
    {
        if (static_cast<uint32_t>(value.mode) >= static_cast<uint32_t>(BreakingWaveMode::END))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid BreakingWaveMode"};
        if (!detail::FiniteVec2(value.centerXZ) || !detail::FiniteVec2(value.directionXZ))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Non-finite breaking wave position or direction"};
        const float dirLenSq = value.directionXZ.x * value.directionXZ.x + value.directionXZ.y * value.directionXZ.y;
        if (!std::isfinite(dirLenSq) || dirLenSq <= 1e-8f)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Breaking wave directionXZ must be non-zero"};
        if (!detail::InRange(value.crestLength, 0.5f, WaterStateLimits::MAX_WHIRLPOOL_RADIUS) ||
            !detail::InRange(value.wavelength, WaterStateLimits::MIN_WAVELENGTH, WaterStateLimits::MAX_WAVELENGTH) ||
            !(std::isfinite(value.waveHeight) && value.waveHeight > 0.f && value.waveHeight <= WaterStateLimits::MAX_WAVE_AMPLITUDE) ||
            !detail::InRange(value.curlStrength, 0.0f, 2.0f) ||
            !detail::InRange(value.barrelThickness, 0.01f, 50.0f) ||
            !detail::InRange(value.phase, 0.0f, 1.0f) ||
            !detail::InRange(value.cycleDuration, 0.1f, 600.0f) ||
            !detail::InRange(value.phaseOffset, -600.0f, 600.0f) ||
            !detail::InRange(value.foamIntensity, 0.0f, 10.0f) ||
            !detail::InRange(value.sprayIntensity, 0.0f, 10.0f) ||
            !detail::InRange(value.trailLength, 0.0f, WaterStateLimits::MAX_WHIRLPOOL_RADIUS)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid breaking wave parameters"};
        }
        return {};
    }

    WaterStatus ValidateOceanAnomalies(std::span<const OceanWhirlpoolFeature>    whirlpools,
                                       std::span<const OceanBreakingWaveFeature> breakingWaves)
    {
        if (whirlpools.size() > WaterStateLimits::MAX_OCEAN_WHIRLPOOLS)
            return WaterError{WaterErrorCode::CAPACITY, "Ocean whirlpool count exceeds limit"};
        if (breakingWaves.size() > WaterStateLimits::MAX_OCEAN_BREAKING_WAVES)
            return WaterError{WaterErrorCode::CAPACITY, "Ocean breaking wave count exceeds limit"};

        for (const auto &wp : whirlpools) {
            if (const auto error = ValidateOceanWhirlpoolFeature(wp))
                return error;
        }
        for (const auto &bw : breakingWaves) {
            if (const auto error = ValidateOceanBreakingWaveFeature(bw))
                return error;
        }

        // Enabled POLAR_FUNNEL seam circles must not overlap to avoid hard-intersecting funnel meshes.
        for (size_t i = 0; i < whirlpools.size(); ++i) {
            const auto &a = whirlpools[i];
            if (!a.enabled || a.mode != WhirlpoolMode::POLAR_FUNNEL)
                continue;
            const float seamA = a.seamRadiusRatio * a.outerRadius;
            for (size_t j = i + 1; j < whirlpools.size(); ++j) {
                const auto &b = whirlpools[j];
                if (!b.enabled || b.mode != WhirlpoolMode::POLAR_FUNNEL)
                    continue;
                const float seamB = b.seamRadiusRatio * b.outerRadius;
                const float dx    = a.centerXZ.x - b.centerXZ.x;
                const float dz    = a.centerXZ.y - b.centerXZ.y;
                if (std::hypot(dx, dz) < seamA + seamB) {
                    return WaterError{WaterErrorCode::INVALID_ARGUMENT,
                                      "Enabled POLAR_FUNNEL whirlpool seamRadius circles must not overlap"};
                }
            }
        }
        return {};
    }

    float ResolveBreakingWavePhase(const OceanBreakingWaveFeature &feature, double wavePhaseSeconds) noexcept
    {
        if (!feature.autoLoop || !std::isfinite(wavePhaseSeconds) || !std::isfinite(feature.cycleDuration) ||
            feature.cycleDuration <= 1e-4f || !std::isfinite(feature.phaseOffset)) {
            return std::isfinite(feature.phase) ? std::clamp(feature.phase, 0.f, 1.f) : 0.f;
        }
        const double shifted = wavePhaseSeconds / static_cast<double>(feature.cycleDuration) +
                               static_cast<double>(feature.phaseOffset);
        if (!std::isfinite(shifted))
            return 0.f;
        const double frac = shifted - std::floor(shifted);
        return (!std::isfinite(frac) || frac < 0.0 || frac >= 1.0) ? 0.f : static_cast<float>(frac);
    }

    Vector2 EvaluateBreakingWaveProfilePoint(float v,
                                              float localPhase,
                                              float halfW,
                                              float waveHeight,
                                              float curlStrength,
                                              float barrelThickness) noexcept
    {
        if (!std::isfinite(v) || !std::isfinite(localPhase) || !std::isfinite(halfW) ||
            !std::isfinite(waveHeight) || !std::isfinite(curlStrength) || !std::isfinite(barrelThickness)) {
            return {};
        }

        const float   vClamped  = std::clamp(v, 0.f, 1.f);
        const float   pLocal    = std::clamp(localPhase, 0.f, 1.f);
        const float   W         = std::max(halfW, 0.f);
        const float   ampPhase  = BreakingAmpPhase(pLocal);
        const float   H         = std::max(waveHeight, 0.f) * ampPhase;
        const float   curl      = Smoothstep(0.22f, 0.62f, pLocal) * (1.f - Smoothstep(0.86f, 1.f, pLocal));
        const float   plunge    = Smoothstep(0.54f, 0.86f, pLocal);
        const float   throwDist = std::min(0.28f * W, H * (0.28f * std::clamp(curlStrength, 0.4f, 1.8f) + 0.08f));
        const float   lipThick  = std::clamp(barrelThickness, 0.15f, 1.5f) * 0.08f * H;

        const Vector2 P0{-W, 0.f};
        const Vector2 P1  = LerpVec2({-0.50f * W, 0.30f * H}, {-0.42f * W, 0.34f * H}, curl);
        const Vector2 P2  = LerpVec2({-0.08f * W, 1.00f * H}, {0.10f * W, 1.00f * H}, curl);
        const Vector2 P3  = LerpVec2({0.16f * W, 0.72f * H}, {0.10f * W + throwDist, (0.82f - 0.12f * plunge) * H}, curl);
        const Vector2 P4  = LerpVec2({0.32f * W, 0.42f * H},
                                     {0.10f * W + 0.56f * throwDist, (0.83f - 0.10f * plunge) * H - lipThick}, curl);
        const Vector2 P5  = LerpVec2({0.52f * W, 0.14f * H}, {0.19f * W, 0.52f * H}, curl);
        const Vector2 P6  = LerpVec2({0.74f * W, -0.02f * H}, {0.54f * W, -0.02f * H}, curl);
        const Vector2 P7{W, 0.f};
        const Vector2 Pm1{2.f * P0.x - P1.x, 0.f};
        const Vector2 P8{2.f * P7.x - P6.x, 0.f};

        const float   st  = vClamped * 7.f;
        const int     seg = std::clamp(static_cast<int>(std::floor(st)), 0, 6);
        const float   lt  = st - static_cast<float>(seg);
        switch (seg) {
        case 0:
            return CatmullRom2D(Pm1, P0, P1, P2, lt);
        case 1:
            return CatmullRom2D(P0, P1, P2, P3, lt);
        case 2:
            return CatmullRom2D(P1, P2, P3, P4, lt);
        case 3:
            return CatmullRom2D(P2, P3, P4, P5, lt);
        case 4:
            return CatmullRom2D(P3, P4, P5, P6, lt);
        case 5:
            return CatmullRom2D(P4, P5, P6, P7, lt);
        default:
            return CatmullRom2D(P5, P6, P7, P8, lt);
        }
    }

    OceanAnomalyFieldSample EvaluateWhirlpoolField(const OceanWhirlpoolFeature &feature,
                                                   const Vector2               &worldXZ,
                                                   double                       wavePhaseSeconds) noexcept
    {
        OceanAnomalyFieldSample out;
        if (!feature.enabled || !detail::FiniteVec2(worldXZ) || !detail::FiniteVec2(feature.centerXZ) ||
            !std::isfinite(feature.outerRadius) || !std::isfinite(feature.coreRadius) ||
            !std::isfinite(feature.seamRadiusRatio) || !std::isfinite(feature.tangentialSpeed) ||
            !std::isfinite(feature.inflowSpeed) || !std::isfinite(feature.drawdownDepth) ||
            !std::isfinite(feature.spiralTwist) || !std::isfinite(feature.spiralWaveAmp) ||
            !std::isfinite(feature.foamIntensity) || !std::isfinite(wavePhaseSeconds) ||
            feature.outerRadius <= 0.f || feature.coreRadius <= 0.f || feature.spiralArms == 0u ||
            static_cast<uint32_t>(feature.mode) >= static_cast<uint32_t>(WhirlpoolMode::END)) {
            return out;
        }
        const bool  isPolar    = (feature.mode == WhirlpoolMode::POLAR_FUNNEL);
        const float seamRadius = feature.seamRadiusRatio * feature.outerRadius;
        if (isPolar) {
            if (!(feature.coreRadius < seamRadius && seamRadius < feature.outerRadius))
                return out;
        } else if (!(feature.coreRadius < feature.outerRadius)) {
            return out;
        }

        const float rx   = worldXZ.x - feature.centerXZ.x;
        const float rz   = worldXZ.y - feature.centerXZ.y;
        const float dist = std::hypot(rx, rz);
        if (!std::isfinite(dist) || dist >= feature.outerRadius)
            return out;

        out.insideOuter = true;
        out.insideSeam  = isPolar && (dist < seamRadius);

        const float env       = Smoothstep(feature.outerRadius, feature.coreRadius, dist);
        const float dEnvDr    = SmoothstepDeriv(feature.outerRadius, feature.coreRadius, dist);
        const float funnel    = env > 1e-6f ? std::pow(env, 1.75f) : 0.f;
        const float dFunnelDr = env > 1e-6f ? (1.75f * std::pow(env, 0.75f) * dEnvDr) : 0.f;
        float       height    = -feature.drawdownDepth * funnel;
        float       dHdr      = -feature.drawdownDepth * dFunnelDr;
        float       dHdTh     = 0.f;

        float       spiralFoam  = 0.f;
        const float coreFade    = Smoothstep(0.f, feature.coreRadius, dist);
        const float dCoreFadeDr = SmoothstepDeriv(0.f, feature.coreRadius, dist);

        if (isPolar) {
            if (dist > 1e-4f) {
                const float spiralEnv    = Smoothstep(seamRadius, feature.coreRadius, dist);
                const float dSpiralEnvDr = SmoothstepDeriv(seamRadius, feature.coreRadius, dist);
                if (spiralEnv > 0.f) {
                    const float theta   = std::atan2(rz, rx);
                    const float rLogMin = feature.coreRadius * 0.5f;
                    const float logR    = std::log(std::max(dist, rLogMin));
                    const float signDir = feature.tangentialSpeed >= 0.f ? 1.f : -1.f;
                    const float omega   = WhirlpoolSpiralFreq(feature) * signDir;
                    const float phase   = static_cast<float>(feature.spiralArms) * theta + feature.spiralTwist * logR -
                                          omega * static_cast<float>(wavePhaseSeconds) + static_cast<float>(feature.seed) * 0.73f;
                    const float sPh     = std::sin(phase);
                    const float cPh     = std::cos(phase);
                    const float wVal    = sPh + 0.35f * std::sin(2.f * phase + 1.1f);
                    const float dwDph   = cPh + 0.70f * std::cos(2.f * phase + 1.1f);
                    const float dLogRDr = dist > rLogMin ? (1.f / dist) : 0.f;
                    const float envProd = spiralEnv * coreFade;
                    const float dProdDr = dSpiralEnvDr * coreFade + spiralEnv * dCoreFadeDr;

                    height += feature.spiralWaveAmp * envProd * wVal;
                    dHdr += feature.spiralWaveAmp * (dProdDr * wVal + envProd * dwDph * feature.spiralTwist * dLogRDr);
                    dHdTh += feature.spiralWaveAmp * envProd * dwDph * static_cast<float>(feature.spiralArms);
                    spiralFoam = std::clamp(0.5f + 0.5f * (wVal / 1.35f), 0.f, 1.f) * envProd;
                }
            }
            out.fftAttenuation = std::lerp(0.20f, 1.f, Smoothstep(feature.coreRadius, seamRadius, dist));
        }

        out.heightOffset = height;
        if (dist > 1e-4f) {
            const float invD   = 1.f / dist;
            const float rHatX  = rx * invD;
            const float rHatZ  = rz * invD;
            const float tHatX  = -rHatZ;
            const float tHatZ  = rHatX;
            const float dHdArc = dHdTh * invD;
            out.slopeXZ        = {rHatX * dHdr + tHatX * dHdArc, rHatZ * dHdr + tHatZ * dHdArc};
            out.velocityXZ     = {
                tHatX * (feature.tangentialSpeed * env) - rHatX * (feature.inflowSpeed * env * coreFade),
                tHatZ * (feature.tangentialSpeed * env) - rHatZ * (feature.inflowSpeed * env * coreFade),
            };
        }
        out.foamFactor = std::clamp(feature.foamIntensity * (env * 0.55f + spiralFoam * 0.45f), 0.f, 1.f);
        return out;
    }

    OceanAnomalyFieldSample EvaluateBreakingWaveField(const OceanBreakingWaveFeature &feature,
                                                      const Vector2                  &worldXZ,
                                                      double                          wavePhaseSeconds) noexcept
    {
        OceanAnomalyFieldSample out;
        const float dirLenSq = feature.directionXZ.x * feature.directionXZ.x +
                               feature.directionXZ.y * feature.directionXZ.y;
        if (!feature.enabled || !detail::FiniteVec2(worldXZ) || !detail::FiniteVec2(feature.centerXZ) ||
            !detail::FiniteVec2(feature.directionXZ) || !std::isfinite(dirLenSq) || dirLenSq <= 1e-8f ||
            !std::isfinite(feature.crestLength) || feature.crestLength <= 0.f ||
            !std::isfinite(feature.wavelength) || feature.wavelength <= 0.f ||
            !std::isfinite(feature.waveHeight) || feature.waveHeight <= 0.f ||
            !std::isfinite(feature.curlStrength) || !std::isfinite(feature.trailLength) ||
            !std::isfinite(feature.foamIntensity)) {
            return out;
        }

        const float   halfL = std::max(feature.crestLength * 0.5f, 0.1f);
        const float   halfW = std::max(feature.wavelength * 0.5f, 0.5f);
        const Vector2 dir   = NormalizeDir2(feature.directionXZ, {1.f, 0.f});
        const Vector2 right{-dir.y, dir.x};
        const float   dx    = worldXZ.x - feature.centerXZ.x;
        const float   dz    = worldXZ.y - feature.centerXZ.y;
        const float   s     = dx * dir.x + dz * dir.y;
        const float   c     = dx * right.x + dz * right.y;

        const float absC = std::abs(c);
        if (absC >= halfL)
            return out;

        const float maxBack = std::max(halfW, feature.trailLength);
        if (s >= halfW || s <= -maxBack)
            return out;

        out.insideOuter = true;
        out.insideSeam  = (feature.mode == BreakingWaveMode::PLUNGING_RIBBON) && (std::abs(s) < halfW);

        const float p         = ResolveBreakingWavePhase(feature, wavePhaseSeconds);
        const float ampPhase  = BreakingAmpPhase(p);
        const float crestMask = 1.f - Smoothstep(0.68f * halfL, 0.96f * halfL, absC);
        const float dMaskDc   = -SmoothstepDeriv(0.68f * halfL, 0.96f * halfL, absC) * (c >= 0.f ? 1.f : -1.f);

        float foam = 0.f;
        if (std::abs(s) < halfW) {
            const float arg     = (s / halfW) * (kPi * 0.5f);
            const float cArg    = std::cos(arg);
            const float sArg    = std::sin(arg);
            const float envS    = 1.f - Smoothstep(0.84f * 0.94f * halfW, 0.94f * halfW, std::abs(s));
            const float dEnvSDs = -SmoothstepDeriv(0.84f * 0.94f * halfW, 0.94f * halfW, std::abs(s)) * (s >= 0.f ? 1.f : -1.f);
            const float profRaw = cArg * cArg;
            const float dRawDs  = -cArg * sArg * (kPi / halfW);
            const float prof    = profRaw * envS;
            const float dProfDs = dRawDs * envS + profRaw * dEnvSDs;
            const float peakH   = feature.waveHeight * ampPhase;

            out.heightOffset = peakH * crestMask * prof;
            const float dHdS = peakH * crestMask * dProfDs;
            const float dHdC = peakH * dMaskDc * prof;
            out.slopeXZ      = {dir.x * dHdS + right.x * dHdC, dir.y * dHdS + right.y * dHdC};

            const float surgeSpeed = peakH * crestMask * prof * (1.f + feature.curlStrength);
            out.velocityXZ         = {dir.x * surgeSpeed, dir.y * surgeSpeed};
            foam                   = feature.foamIntensity * crestMask * prof * (0.25f + 0.75f * ampPhase);
        }

        const float trailFoam = EvaluateBreakingWaveTrailFoam(feature, s, crestMask, p);
        foam                  = std::max(foam, trailFoam);

        out.foamFactor = std::clamp(foam, 0.f, 1.f);
        return out;
    }

    BreakingWaveColumnSample EvaluateBreakingWaveColumn(const OceanBreakingWaveFeature &feature,
                                                        const Vector2                  &worldXZ,
                                                        double                          wavePhaseSeconds) noexcept
    {
        const float dirLenSq = feature.directionXZ.x * feature.directionXZ.x +
                               feature.directionXZ.y * feature.directionXZ.y;
        if (!feature.enabled || !detail::FiniteVec2(worldXZ) || !detail::FiniteVec2(feature.centerXZ) ||
            !detail::FiniteVec2(feature.directionXZ) || !std::isfinite(dirLenSq) || dirLenSq <= 1e-8f ||
            !std::isfinite(feature.crestLength) || feature.crestLength <= 0.f ||
            !std::isfinite(feature.wavelength) || feature.wavelength <= 0.f ||
            !std::isfinite(feature.waveHeight) || feature.waveHeight <= 0.f ||
            !std::isfinite(feature.curlStrength) || !std::isfinite(feature.barrelThickness) ||
            !std::isfinite(feature.trailLength) || !std::isfinite(feature.foamIntensity)) {
            return MakeNeutralColumnSample(false, false);
        }

        const float   halfL = std::max(feature.crestLength * 0.5f, 0.1f);
        const float   halfW = std::max(feature.wavelength * 0.5f, 0.5f);
        const Vector2 dir   = NormalizeDir2(feature.directionXZ, {1.f, 0.f});
        const Vector2 right{-dir.y, dir.x};
        const float   dx    = worldXZ.x - feature.centerXZ.x;
        const float   dz    = worldXZ.y - feature.centerXZ.y;
        const float   s     = dx * dir.x + dz * dir.y;
        const float   c     = dx * right.x + dz * right.y;
        const float   absC  = std::abs(c);
        if (absC >= halfL)
            return MakeNeutralColumnSample(false, false);

        const float maxBack = std::max(halfW, feature.trailLength);
        if (s >= halfW || s <= -maxBack)
            return MakeNeutralColumnSample(false, false);

        const bool insideSeam = (feature.mode == BreakingWaveMode::PLUNGING_RIBBON) && (std::abs(s) < halfW);
        BreakingWaveColumnSample out;
        out.insideOuter = true;
        out.insideSeam  = insideSeam;

        if (feature.mode != BreakingWaveMode::PLUNGING_RIBBON || std::abs(s) >= halfW) {
            const auto    field = EvaluateBreakingWaveField(feature, worldXZ, wavePhaseSeconds);
            Vector3       n{-field.slopeXZ.x, 1.f, -field.slopeXZ.y};
            if (n.Dot(n) > 1e-8f)
                n.Normalize();
            else
                n = {0.f, 1.f, 0.f};
            const BreakingWaveVerticalInterface iface{
                .heightOffset = field.heightOffset,
                .normal       = n,
                .velocityXZ   = field.velocityXZ,
                .foamFactor   = field.foamFactor,
                .isCeiling    = false,
            };
            out.interfaces[0]  = iface;
            out.interfaceCount = 1;
            out.intervals[0]   = BreakingWaveWaterInterval{
                .bottomOffset    = -std::numeric_limits<float>::infinity(),
                .topOffset       = iface.heightOffset,
                .isBaseSea       = true,
                .bottomInterface = {},
                .topInterface    = iface,
            };
            out.intervalCount = 1;
            out.foamFactor    = field.foamFactor;
            return out;
        }

        const float p         = ResolveBreakingWavePhase(feature, wavePhaseSeconds);
        const float crestMask = 1.f - Smoothstep(0.68f * halfL, 0.96f * halfL, absC);
        const float trailFoam = EvaluateBreakingWaveTrailFoam(feature, s, crestMask, p);

        if (absC >= 0.96f * halfL)
            return MakeNeutralColumnSample(true, insideSeam);

        const float overlap = std::max(0.30f, std::min(halfL, halfW) * 0.025f);
        constexpr uint32_t kSubdiv = 128u;
        std::array<float, kSubdiv + 1u> fVals{};
        for (uint32_t i = 0u; i <= kSubdiv; ++i) {
            const float v = static_cast<float>(i) / static_cast<float>(kSubdiv);
            fVals[i]      = EvaluateRibbonSurfaceCS(feature, halfL, halfW, overlap, p, c, v).sFinal - s;
        }

        std::array<float, BreakingWaveColumnSample::MAX_INTERFACES> roots{};
        uint32_t rootCount = 0u;
        for (uint32_t i = 0u; i < kSubdiv && rootCount < BreakingWaveColumnSample::MAX_INTERFACES; ++i) {
            const float f0 = fVals[i];
            const float f1 = fVals[i + 1u];
            const bool  crosses = (f0 <= 0.f && f1 > 0.f) || (f0 >= 0.f && f1 < 0.f);
            if (!crosses)
                continue;
            float a  = static_cast<float>(i) / static_cast<float>(kSubdiv);
            float b  = static_cast<float>(i + 1u) / static_cast<float>(kSubdiv);
            float fa = f0;
            float vRoot = a;
            if (std::abs(fa) > 1e-6f) {
                for (int iter = 0; iter < 24; ++iter) {
                    const float mid  = 0.5f * (a + b);
                    const float fMid = EvaluateRibbonSurfaceCS(feature, halfL, halfW, overlap, p, c, mid).sFinal - s;
                    if (std::abs(fMid) <= 1e-6f) {
                        a = mid;
                        break;
                    }
                    if ((fa < 0.f && fMid < 0.f) || (fa > 0.f && fMid > 0.f)) {
                        a  = mid;
                        fa = fMid;
                    } else {
                        b = mid;
                    }
                }
                vRoot = 0.5f * (a + b);
            }
            if (rootCount == 0u || std::abs(vRoot - roots[rootCount - 1u]) > 1e-4f)
                roots[rootCount++] = vRoot;
        }

        if (rootCount == 0u) {
            roots[0]  = std::clamp(0.5f + s / (2.f * (halfW + overlap)), 0.f, 1.f);
            rootCount = 1u;
        }

        const float dvStep = 1e-4f;
        const float dcStep = std::min(1e-3f, 0.01f * halfL);
        for (uint32_t rIdx = 0u; rIdx < rootCount; ++rIdx) {
            const float vRoot = roots[rIdx];
            const auto  rs    = EvaluateRibbonSurfaceCS(feature, halfL, halfW, overlap, p, c, vRoot);

            const float   vM    = std::max(0.f, vRoot - dvStep);
            const float   vP    = std::min(1.f, vRoot + dvStep);
            const Vector3 pVp   = EvaluateRibbonPoint3D(feature, halfL, halfW, overlap, p, dir, right, c, vP);
            const Vector3 pVm   = EvaluateRibbonPoint3D(feature, halfL, halfW, overlap, p, dir, right, c, vM);
            const Vector3 dPdv  = (pVp - pVm) / std::max(vP - vM, 1e-6f);

            const float   cM    = std::max(-halfL, c - dcStep);
            const float   cP    = std::min(halfL, c + dcStep);
            const Vector3 pCp   = EvaluateRibbonPoint3D(feature, halfL, halfW, overlap, p, dir, right, cP, vRoot);
            const Vector3 pCm   = EvaluateRibbonPoint3D(feature, halfL, halfW, overlap, p, dir, right, cM, vRoot);
            const Vector3 dPdc  = (pCp - pCm) / std::max(cP - cM, 1e-6f);

            Vector3 n = dPdc.Cross(dPdv);
            if (n.Dot(n) > 1e-10f)
                n.Normalize();
            else
                n = {0.f, 1.f, 0.f};

            const float lipBand = Smoothstep(0.30f, 0.44f, vRoot) * (1.f - Smoothstep(0.52f, 0.62f, vRoot)) * rs.envC;
            const float toeBand = Smoothstep(0.76f, 0.81f, vRoot) * (1.f - Smoothstep(0.86f, 0.90f, vRoot)) * rs.envC;
            const float iFoam   = std::clamp(
                feature.foamIntensity * std::max(lipBand, toeBand * 0.85f) * (0.30f + 0.70f * rs.ampPhase) * rs.curlPhase, 0.f,
                1.f);
            const float surgeSpeed = std::max(rs.yFinal, 0.f) * (1.f + feature.curlStrength);

            out.interfaces[rIdx] = BreakingWaveVerticalInterface{
                .heightOffset = rs.yFinal,
                .normal       = n,
                .velocityXZ   = {dir.x * surgeSpeed, dir.y * surgeSpeed},
                .foamFactor   = iFoam,
                .isCeiling    = (n.y < 0.f),
            };
        }

        std::sort(out.interfaces.begin(), out.interfaces.begin() + rootCount,
                  [](const BreakingWaveVerticalInterface &a, const BreakingWaveVerticalInterface &b) {
                      return a.heightOffset < b.heightOffset;
                  });

        // Grazing tangent (2 roots) collapses to the primary surface interface without forming a degenerate air pocket.
        if (rootCount == 2u) {
            out.interfaces[0] = out.interfaces[1];
            rootCount         = 1u;
        }
        out.interfaceCount = rootCount;
        if (trailFoam > 0.f)
            out.interfaces[0].foamFactor = std::max(out.interfaces[0].foamFactor, trailFoam);

        float maxFoam = trailFoam;
        for (uint32_t i = 0u; i < out.interfaceCount; ++i)
            maxFoam = std::max(maxFoam, out.interfaces[i].foamFactor);
        out.foamFactor = std::clamp(maxFoam, 0.f, 1.f);

        if (out.interfaceCount >= 3u) {
            out.hasOverhang  = true;
            out.intervals[0] = BreakingWaveWaterInterval{
                .bottomOffset    = -std::numeric_limits<float>::infinity(),
                .topOffset       = out.interfaces[0].heightOffset,
                .isBaseSea       = true,
                .bottomInterface = {},
                .topInterface    = out.interfaces[0],
            };
            out.intervals[1] = BreakingWaveWaterInterval{
                .bottomOffset    = out.interfaces[1].heightOffset,
                .topOffset       = out.interfaces[2].heightOffset,
                .isBaseSea       = false,
                .bottomInterface = out.interfaces[1],
                .topInterface    = out.interfaces[2],
            };
            out.intervalCount = 2u;
        } else {
            out.hasOverhang  = false;
            out.intervals[0] = BreakingWaveWaterInterval{
                .bottomOffset    = -std::numeric_limits<float>::infinity(),
                .topOffset       = out.interfaces[0].heightOffset,
                .isBaseSea       = true,
                .bottomInterface = {},
                .topInterface    = out.interfaces[0],
            };
            out.intervalCount = 1u;
        }
        return out;
    }

    OceanAnomalyFieldSample EvaluateBreakingWaveFieldAtPoint(const OceanBreakingWaveFeature &feature,
                                                               const Vector3                  &worldPos,
                                                               float                           baseElevation,
                                                               double                          wavePhaseSeconds) noexcept
    {
        OceanAnomalyFieldSample out;
        if (!detail::FiniteVec3(worldPos) || !std::isfinite(baseElevation))
            return out;

        const auto column = EvaluateBreakingWaveColumn(feature, {worldPos.x, worldPos.z}, wavePhaseSeconds);
        if (!column.insideOuter || column.interfaceCount == 0u)
            return out;

        const float localY = worldPos.y - baseElevation;
        const BreakingWaveVerticalInterface *selected = &column.interfaces[0];
        if (column.hasOverhang && column.interfaceCount >= 3u && localY >= column.interfaces[1].heightOffset)
            selected = &column.interfaces[2];

        out.insideOuter  = column.insideOuter;
        out.insideSeam   = column.insideSeam;
        out.heightOffset = selected->heightOffset;
        if (selected->normal.y > 1e-3f && selected->normal.y < 0.999999f) {
            const float invY = 1.f / std::max(selected->normal.y, 0.1f);
            out.slopeXZ      = {-selected->normal.x * invY, -selected->normal.z * invY};
        }
        out.velocityXZ = selected->velocityXZ;
        out.foamFactor = selected->foamFactor;
        return out;
    }

    void EvaluateAnomalyEmitters(std::span<const OceanWhirlpoolFeature>    whirlpools,
                                 std::span<const OceanBreakingWaveFeature> breakingWaves,
                                 float                                     baseElevation,
                                 double                                    wavePhaseSeconds,
                                 std::vector<WaterAnomalyEmitter>         &out)
    {
        out.clear();
        if (!std::isfinite(baseElevation) || !std::isfinite(wavePhaseSeconds))
            return;

        for (uint32_t i = 0; i < static_cast<uint32_t>(whirlpools.size()); ++i) {
            const auto &wp = whirlpools[i];
            if (!wp.enabled || !detail::FiniteVec2(wp.centerXZ) || !std::isfinite(wp.outerRadius) ||
                !std::isfinite(wp.coreRadius) || !std::isfinite(wp.seamRadiusRatio) ||
                !std::isfinite(wp.drawdownDepth) || !std::isfinite(wp.throatMist) ||
                !std::isfinite(wp.foamIntensity)) {
                continue;
            }
            const float seamRadius = wp.seamRadiusRatio * wp.outerRadius;
            out.push_back(WaterAnomalyEmitter{
                .kind        = WaterAnomalyEmitterKind::WHIRLPOOL_THROAT,
                .position    = {wp.centerXZ.x, baseElevation - wp.drawdownDepth, wp.centerXZ.y},
                .direction   = {0.f, 1.f, 0.f},
                .velocity    = {},
                .intensity   = std::clamp(wp.throatMist, 0.f, 1.f),
                .width       = wp.coreRadius * 2.f,
                .sourceIndex = i,
            });
            out.push_back(WaterAnomalyEmitter{
                .kind        = WaterAnomalyEmitterKind::WHIRLPOOL_RIM,
                .position    = {wp.centerXZ.x, baseElevation, wp.centerXZ.y},
                .direction   = {0.f, 1.f, 0.f},
                .velocity    = {},
                .intensity   = std::clamp(wp.foamIntensity, 0.f, 1.f),
                .width       = seamRadius * 2.f,
                .sourceIndex = i,
            });
        }

        for (uint32_t i = 0; i < static_cast<uint32_t>(breakingWaves.size()); ++i) {
            const auto &bw = breakingWaves[i];
            if (!bw.enabled || !detail::FiniteVec2(bw.centerXZ) || !detail::FiniteVec2(bw.directionXZ) ||
                !std::isfinite(bw.crestLength) || !std::isfinite(bw.wavelength) || !std::isfinite(bw.waveHeight) ||
                !std::isfinite(bw.curlStrength) || !std::isfinite(bw.barrelThickness) ||
                !std::isfinite(bw.sprayIntensity) || !std::isfinite(bw.foamIntensity)) {
                continue;
            }
            const float   p        = ResolveBreakingWavePhase(bw, wavePhaseSeconds);
            const float   ampPhase = BreakingAmpPhase(p);
            const Vector2 dir      = NormalizeDir2(bw.directionXZ, {1.f, 0.f});
            const float   halfW    = std::max(bw.wavelength * 0.5f, 0.5f);
            float         lipFwd   = 0.f;
            float         lipY     = baseElevation + bw.waveHeight * ampPhase;
            if (bw.mode == BreakingWaveMode::PLUNGING_RIBBON) {
                const Vector2 lipPt = EvaluateBreakingWaveProfilePoint(3.f / 7.f, p, halfW, bw.waveHeight, bw.curlStrength,
                                                                        bw.barrelThickness);
                lipFwd              = lipPt.x;
                lipY                = baseElevation + lipPt.y;
            }
            const float   lipSpeed = bw.waveHeight * ampPhase * (1.f + bw.curlStrength);
            Vector3       lipDir{dir.x, 0.5f, dir.y};
            lipDir.Normalize();

            out.push_back(WaterAnomalyEmitter{
                .kind        = WaterAnomalyEmitterKind::BREAKING_LIP,
                .position    = {bw.centerXZ.x + dir.x * lipFwd, lipY, bw.centerXZ.y + dir.y * lipFwd},
                .direction   = lipDir,
                .velocity    = {dir.x * lipSpeed, 0.f, dir.y * lipSpeed},
                .intensity   = std::clamp(bw.sprayIntensity * (0.25f + 0.75f * ampPhase), 0.f, 1.f),
                .width       = bw.crestLength,
                .sourceIndex = i,
            });

            if (p >= 0.45f && p <= 0.90f) {
                const float impFwd = bw.wavelength * 0.30f;
                const float impInt = std::clamp(bw.foamIntensity * Smoothstep(0.45f, 0.60f, p) * (1.f - Smoothstep(0.80f, 0.92f, p)), 0.f, 1.f);
                out.push_back(WaterAnomalyEmitter{
                    .kind        = WaterAnomalyEmitterKind::BREAKING_IMPACT,
                    .position    = {bw.centerXZ.x + dir.x * impFwd, baseElevation, bw.centerXZ.y + dir.y * impFwd},
                    .direction   = {0.f, 1.f, 0.f},
                    .velocity    = {dir.x * lipSpeed * 0.5f, 0.f, dir.y * lipSpeed * 0.5f},
                    .intensity   = impInt,
                    .width       = bw.crestLength,
                    .sourceIndex = i,
                });
            }
        }
    }
} // namespace sky::water
