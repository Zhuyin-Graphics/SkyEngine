//
// Created on 2026/12/17.
//

#pragma once

#include <array>
#include <water/wave/IWaterWaveSimulator.h>

namespace sky::water {
    struct GerstnerWaveLayer {
        float wavelength       = 24.f;
        float amplitude        = 0.35f;
        float steepness        = 0.45f;
        float directionRadians = 0.f;
        float speedScale       = 1.f;
        float phaseOffset      = 0.f;
    };

    struct GerstnerWaveConfig {
        uint32_t                                                          waveCount = 2;
        std::array<GerstnerWaveLayer, WaterStateLimits::MAX_GERSTNER_WAVES> waves = {{
            {28.f, 0.42f, 0.5f, 0.2f, 1.f, 0.f},
            {13.f, 0.18f, 0.4f, 0.85f, 1.15f, 1.1f},
            {6.5f, 0.08f, 0.35f, -0.45f, 1.25f, 2.3f},
            {3.2f, 0.03f, 0.25f, 1.4f, 1.4f, 0.7f},
        }};
    };

    WaterStatus ValidateGerstnerWaveConfig(const GerstnerWaveConfig &value);

    class GerstnerWaveField final : public IWaterWaveField {
    public:
        GerstnerWaveField(GerstnerWaveConfig config, double wavePhaseSeconds);
        WaterWaveSimulatorKind GetKind() const override
        {
            return WaterWaveSimulatorKind::GERSTNER;
        }
        WaterWaveSyncCapability GetSyncCapability() const override
        {
            return {true, false};
        }
        WaterStatus SampleWave(const Vector2 &positionXZ, WaterWaveSample &out) const override;
        WaterStatus SampleNonGerstnerWave(const Vector2 &positionXZ, WaterWaveSample &out) const override;
        bool        ExtractGerstnerConfig(GerstnerWaveConfig &out) const override;
        double      GetWavePhaseSeconds() const
        {
            return phaseSeconds;
        }

    private:
        GerstnerWaveConfig config;
        double             phaseSeconds = 0.0;
    };

    class GerstnerWaveSimulator final : public IWaterWaveSimulator {
    public:
        explicit GerstnerWaveSimulator(GerstnerWaveConfig config = {});
        WaterWaveSimulatorKind GetKind() const override
        {
            return WaterWaveSimulatorKind::GERSTNER;
        }
        WaterWaveSyncCapability GetSyncCapability() const override
        {
            return {true, false};
        }
        WaterStatus                           ExportSyncState(WaterWaveSimulatorSyncState &out) const override;
        WaterStatus                           CanApplySyncState(const WaterWaveSimulatorSyncState &state) const override;
        WaterStatus                           ApplySyncState(const WaterWaveSimulatorSyncState &state, double wavePhaseSeconds) override;
        WaterStatus                           Validate() const override;
        void                                  Step(double dtSeconds, double wavePhaseSeconds) override;
        WaterStatus                           ApplyDisturbance(const WaveDisturbance &impulse) override;
        void                                  Reset() override;
        std::shared_ptr<const IWaterWaveField> CaptureField() const override;
        std::unique_ptr<IWaterWaveSimulator>  Clone() const override;
        const GerstnerWaveConfig             &GetConfig() const
        {
            return config;
        }
        void SetConfig(const GerstnerWaveConfig &value)
        {
            config = value;
        }

    private:
        GerstnerWaveConfig config;
        double             phaseSeconds = 0.0;
    };
} // namespace sky::water
