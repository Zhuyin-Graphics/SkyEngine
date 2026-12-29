//
// Created on 2026/12/22.
//

#pragma once

#include <array>
#include <core/math/Vector2.h>
#include <core/math/Vector3.h>
#include <cstdint>
#include <span>
#include <vector>
#include <water/WaterCommon.h>

namespace sky::water {
    enum class BreakingWaveMode : uint32_t {
        SPILLING        = 0,
        PLUNGING_RIBBON = 1,
        END             = 2
    };

    enum class WhirlpoolMode : uint32_t {
        HEIGHTFIELD  = 0,
        POLAR_FUNNEL = 1,
        END          = 2
    };

    enum class WaterAnomalyEmitterKind : uint32_t {
        BREAKING_LIP     = 0,
        BREAKING_IMPACT  = 1,
        WHIRLPOOL_RIM    = 2,
        WHIRLPOOL_THROAT = 3,
        END              = 4
    };

    struct OceanWhirlpoolFeature {
        bool          enabled         = false;
        WhirlpoolMode mode            = WhirlpoolMode::POLAR_FUNNEL;
        Vector2       centerXZ{};
        float         outerRadius     = 32.f;
        float         coreRadius      = 3.5f;
        float         seamRadiusRatio = 0.78f;
        float         tangentialSpeed = 8.f;
        float         inflowSpeed     = 2.f;
        float         drawdownDepth   = 6.f;
        uint32_t      spiralArms      = 4;
        float         spiralTwist     = 2.5f;
        float         spiralWaveAmp   = 0.35f;
        float         foamIntensity   = 0.85f;
        float         throatMist      = 0.65f;
        uint32_t      seed            = 1;
    };

    struct OceanBreakingWaveFeature {
        bool             enabled          = false;
        BreakingWaveMode mode             = BreakingWaveMode::PLUNGING_RIBBON;
        Vector2          centerXZ{};
        Vector2          directionXZ{1.f, 0.f};
        float            crestLength      = 36.f;
        float            wavelength       = 18.f;
        float            waveHeight       = 4.5f;
        float            curlStrength     = 0.85f;
        float            barrelThickness  = 0.65f;
        float            phase            = 0.5f;
        float            cycleDuration    = 8.f;
        float            phaseOffset      = 0.f;
        bool             autoLoop         = true;
        float            foamIntensity    = 0.9f;
        float            sprayIntensity   = 0.75f;
        float            trailLength      = 14.f;
        bool             emitImpactRipple = false;
    };

    struct OceanAnomalyFieldSample {
        float   heightOffset   = 0.f;
        Vector2 slopeXZ{};
        Vector2 velocityXZ{};
        float   foamFactor     = 0.f;
        float   fftAttenuation = 1.f;
        bool    insideOuter    = false;
        bool    insideSeam     = false;
    };

    struct BreakingWaveVerticalInterface {
        float   heightOffset = 0.f;
        Vector3 normal{0.f, 1.f, 0.f};
        Vector2 velocityXZ{};
        float   foamFactor   = 0.f;
        bool    isCeiling    = false;
    };

    struct BreakingWaveWaterInterval {
        float                         bottomOffset = 0.f;
        float                         topOffset    = 0.f;
        bool                          isBaseSea    = false;
        BreakingWaveVerticalInterface bottomInterface{};
        BreakingWaveVerticalInterface topInterface{};
    };

    struct BreakingWaveColumnSample {
        static constexpr uint32_t MAX_INTERFACES = 4;
        static constexpr uint32_t MAX_INTERVALS  = 2;

        std::array<BreakingWaveVerticalInterface, MAX_INTERFACES> interfaces{};
        uint32_t                                                  interfaceCount = 0;
        std::array<BreakingWaveWaterInterval, MAX_INTERVALS>      intervals{};
        uint32_t                                                  intervalCount  = 0;
        float                                                     foamFactor     = 0.f;
        bool                                                      insideOuter    = false;
        bool                                                      insideSeam     = false;
        bool                                                      hasOverhang    = false;
    };

    struct WaterAnomalyEmitter {
        WaterAnomalyEmitterKind kind        = WaterAnomalyEmitterKind::BREAKING_LIP;
        Vector3                 position{};
        Vector3                 direction{0.f, 1.f, 0.f};
        Vector3                 velocity{};
        float                   intensity   = 0.f;
        float                   width       = 0.f;
        uint32_t                sourceIndex = 0;
    };

    struct OceanAnomalySyncState {
        std::vector<OceanWhirlpoolFeature>    whirlpools;
        std::vector<OceanBreakingWaveFeature> breakingWaves;
    };

    WaterStatus ValidateOceanWhirlpoolFeature(const OceanWhirlpoolFeature &value);
    WaterStatus ValidateOceanBreakingWaveFeature(const OceanBreakingWaveFeature &value);
    WaterStatus ValidateOceanAnomalies(std::span<const OceanWhirlpoolFeature>    whirlpools,
                                       std::span<const OceanBreakingWaveFeature> breakingWaves);

    float                    ResolveBreakingWavePhase(const OceanBreakingWaveFeature &feature, double wavePhaseSeconds) noexcept;
    Vector2                  EvaluateBreakingWaveProfilePoint(float v,
                                                               float localPhase,
                                                               float halfW,
                                                               float waveHeight,
                                                               float curlStrength,
                                                               float barrelThickness) noexcept;
    OceanAnomalyFieldSample  EvaluateWhirlpoolField(const OceanWhirlpoolFeature &feature,
                                                    const Vector2               &worldXZ,
                                                    double                       wavePhaseSeconds) noexcept;
    OceanAnomalyFieldSample  EvaluateBreakingWaveField(const OceanBreakingWaveFeature &feature,
                                                       const Vector2                  &worldXZ,
                                                       double                          wavePhaseSeconds) noexcept;
    BreakingWaveColumnSample EvaluateBreakingWaveColumn(const OceanBreakingWaveFeature &feature,
                                                        const Vector2                  &worldXZ,
                                                        double                          wavePhaseSeconds) noexcept;
    OceanAnomalyFieldSample  EvaluateBreakingWaveFieldAtPoint(const OceanBreakingWaveFeature &feature,
                                                               const Vector3                  &worldPos,
                                                               float                           baseElevation,
                                                               double                          wavePhaseSeconds) noexcept;
    void                     EvaluateAnomalyEmitters(std::span<const OceanWhirlpoolFeature>    whirlpools,
                                                     std::span<const OceanBreakingWaveFeature> breakingWaves,
                                                     float                                     baseElevation,
                                                     double                                    wavePhaseSeconds,
                                                     std::vector<WaterAnomalyEmitter>         &out);
} // namespace sky::water
