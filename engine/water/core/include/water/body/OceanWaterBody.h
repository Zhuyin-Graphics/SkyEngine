//
// Created on 2026/12/17.
//

#pragma once

#include <array>
#include <optional>
#include <vector>
#include <water/body/IWaterBody.h>
#include <water/body/OceanAnomaly.h>
#include <water/wave/WaterFftSpectrum.h>

namespace sky::water {
    struct WaveletSettings {
        bool  enabled          = false;
        float amplitude        = 0.06f;
        float frequencyScale   = 1.5f;
        float propagationSpeed = 3.5f;
        float damping          = 0.2f;
    };

    struct ShorelineSettings {
        bool  enabled         = true;
        float depthThreshold  = 4.f;
        float surgeAmplitude  = 0.2f;
        float foamIntensity   = 0.85f;
        float falloffDistance = 12.f;
    };

    struct OceanCurrentSettings {
        bool    enabled    = false;
        Vector2 velocity{0.4f, 0.1f};
        float   swirlScale = 0.05f;
    };

    struct BreakingWaveSettings {
        bool  enabled        = false;
        float crestThreshold = 0.72f;
        float forwardRoll    = 0.35f;
        float foamGeneration = 0.8f;
    };

    struct WhirlpoolSettings {
        bool    enabled         = false;
        Vector2 centerXZ{};
        float   outerRadius     = 20.f;
        float   coreRadius      = 3.f;
        float   tangentialSpeed = 6.f;
        float   drawdownDepth   = 2.5f;
    };

    struct OceanProceduralSettings {
        ShorelineSettings    shoreline;
        OceanCurrentSettings current;
        BreakingWaveSettings breakingWave;
        WhirlpoolSettings    whirlpool;
    };

    struct OceanBodyParams {
        bool                    enabled      = true;
        bool                    infinite     = true;
        float                   seaLevel     = 0.f;
        float                   bedElevation = -50.f;
        Vector3                 boundsMin{-1000.f, -100.f, -1000.f};
        Vector3                 boundsMax{1000.f, 100.f, 1000.f};
        OceanFftSettings                      fft;
        WaveletSettings                       wavelet;
        OceanProceduralSettings               procedural;
        std::vector<OceanWhirlpoolFeature>    whirlpools;
        std::vector<OceanBreakingWaveFeature> breakingWaves;
    };

    WaterStatus ValidateOceanBodyParams(const OceanBodyParams &value);

    class OceanWaterBody final : public IWaterBody {
    public:
        OceanWaterBody(Uuid                                id,
                       OceanBodyParams                     params,
                       std::unique_ptr<IWaterWaveSimulator> simulator,
                       std::unique_ptr<IWaterGeometry>      geometry,
                       WaterShadingSettings                shading = {});

        Uuid          GetId() const override { return id; }
        WaterBodyType GetType() const override { return WaterBodyType::OCEAN; }
        int32_t       GetPriority() const override { return 0; }
        bool          IsEnabled() const override { return params.enabled; }
        WaterStatus   ExportSyncState(WaterBodySyncState &out) const override;
        WaterStatus   CanApplySyncState(const WaterBodySyncState &state) const override;
        WaterStatus   ApplySyncState(const WaterBodySyncState &state, double wavePhaseSeconds) override;
        WaterStatus   Validate() const override;
        void          Step(double dtSeconds, double wavePhaseSeconds) override;
        WaterStatus   ApplyDisturbance(const WaveDisturbance &impulse) override;
        std::shared_ptr<const IWaterBodySurface> CaptureSurface() const override;
        const IWaterWaveSimulator               *GetWaveSimulator() const override { return simulator.get(); }
        const IWaterGeometry                    *GetGeometry() const override { return geometry.get(); }
        const WaterShadingSettings              &GetShading() const override { return shading; }
        const OceanBodyParams                   &GetParams() const { return params; }
        std::unique_ptr<IWaterBody>              Clone() const override;

    private:
        Uuid                                 id;
        OceanBodyParams                      params;
        std::unique_ptr<IWaterWaveSimulator> simulator;
        std::unique_ptr<IWaterGeometry>      geometry;
        WaterShadingSettings                 shading;
        std::shared_ptr<void>                                                              fftCache;
        double                                                                             latestPhaseSeconds = 0.0;
        std::array<std::optional<uint64_t>, WaterStateLimits::MAX_OCEAN_BREAKING_WAVES>    lastImpactCycles{};
    };
} // namespace sky::water
