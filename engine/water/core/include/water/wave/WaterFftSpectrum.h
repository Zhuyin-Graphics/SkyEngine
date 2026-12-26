//
// Created on 2026/12/22.
//

#pragma once

#include <array>
#include <core/math/Vector2.h>
#include <core/math/Vector3.h>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <vector>
#include <water/WaterCommon.h>
#include <water/wave/GerstnerWaveSimulator.h>

namespace sky::water {
    struct OceanFftSettings {
        bool                    enabled           = true;
        float                   fetchMeters       = 80000.f;
        float                   amplitudeScale    = 1.f;
        float                   choppiness        = 1.f;
        float                   foamScale         = 2.8f;
        std::array<float, 3>    cascadeLengths    = {{389.f, 79.f, 13.7f}};
        std::array<float, 3>    cascadeAmpBoosts  = {{2.15f, 1.36f, 0.96f}};
        std::array<float, 3>    cascadeChopScales = {{1.42f, 1.38f, 1.18f}};
        std::array<float, 3>    cascadeFoamBiases = {{0.92f, 0.86f, 0.76f}};
        std::array<float, 3>    cascadeDirAligns  = {{0.72f, 0.48f, 0.24f}};
        std::array<uint32_t, 3> cascadeSeeds      = {{1013u, 2719u, 4099u}};
    };
    static_assert(std::is_trivially_copyable_v<OceanFftSettings>);

    struct OceanFftResolvedParams {
        bool                    active         = false;
        float                   fetchMeters    = 80000.f;
        float                   effectiveWind  = 8.f;
        float                   speedScale     = 1.f;
        float                   foamScale      = 2.8f;
        std::array<float, 3>    cascadeLengths{};
        std::array<float, 3>    kMin{};
        std::array<float, 3>    kMax{};
        std::array<float, 3>    ampScales{};
        std::array<float, 3>    lambdas{};
        std::array<float, 3>    foamBiases{};
        std::array<float, 3>    dirAligns{};
        std::array<float, 3>    windCX{};
        std::array<float, 3>    windCZ{};
        std::array<uint32_t, 3> seeds{};

        bool MatchesH0(const OceanFftResolvedParams &other) const noexcept;
    };

    struct OceanFftCpuSample {
        Vector3 displacement{};
        Vector3 normal{0.f, 1.f, 0.f};
        Vector3 orbitalVelocity{};
        float   crestFoam = 0.f;
    };

    struct OceanFftH0Table {
        static constexpr uint32_t CPU_FFT_N = 64u;
        static constexpr uint32_t CASCADES  = 3u;

        // Packed (h0Pos.re, h0Pos.im, h0Neg.re, -h0Neg.im) per cascade in row-major [c][n * CPU_FFT_N + m].
        std::vector<float> packedH0;
    };

    class OceanFftCpuField {
    public:
        static constexpr uint32_t CPU_FFT_N = OceanFftH0Table::CPU_FFT_N;
        static constexpr uint32_t CASCADES  = OceanFftH0Table::CASCADES;

        static std::shared_ptr<const OceanFftCpuField> Evaluate(const OceanFftResolvedParams &params,
                                                                const OceanFftH0Table        &h0,
                                                                double                        wavePhaseSeconds);

        OceanFftCpuSample Sample(const Vector2 &worldXZ) const noexcept;
        double            GetWavePhaseSeconds() const noexcept { return phaseSeconds; }

    private:
        struct RawSample {
            Vector3 displacement{};
            Vector2 slope{};
            float   fold = 0.f;
        };

        RawSample SampleCascade(uint32_t c, const Vector2 &rotatedXZ) const noexcept;
        RawSample SampleRaw(const Vector2 &xz) const noexcept;

        // Per texel: [dx, h, dz, fold, slopeX, slopeZ].
        std::vector<float>   grid;
        std::array<float, 3> invLengths{};
        double               phaseSeconds = 0.0;
    };

    WaterStatus                            ValidateOceanFftSettings(const OceanFftSettings &value);
    float                                  EstimateJonswapRms(float windSpeed, float fetchMeters) noexcept;
    OceanFftResolvedParams                 ResolveOceanFftRuntimeParams(const OceanFftSettings   &fft,
                                                                        const GerstnerWaveConfig &gerstner,
                                                                        const Vector3            &wind) noexcept;
    std::shared_ptr<const OceanFftH0Table> BuildOceanFftH0Table(const OceanFftResolvedParams &params);
} // namespace sky::water
