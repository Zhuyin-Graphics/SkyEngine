//
// Created on 2026/12/17.
//

#pragma once

#include <vector>
#include <water/wave/IWaterWaveSimulator.h>

namespace sky::water {
    struct WaveParticleSimulatorConfig {
        uint32_t maxParticles      = WaterStateLimits::MAX_WAVE_PARTICLES;
        float    globalDamping     = 0.15f;
        float    foamTransferScale = 0.6f;
    };

    struct WaveParticleRecord {
        uint64_t particleId            = 0;
        Vector2  originXZ{};
        Vector2  directionXZ{1.f, 0.f};
        float    amplitude             = 0.15f;
        float    radius                = 6.f;
        float    dispersionSpeed       = 4.f;
        float    lifetimeSeconds       = 4.f;
        double   spawnWavePhaseSeconds = 0.0;
    };

    WaterStatus ValidateWaveParticleSimulatorConfig(const WaveParticleSimulatorConfig &value);

    class WaveParticleField final : public IWaterWaveField {
    public:
        WaveParticleField(WaveParticleSimulatorConfig config, std::vector<WaveParticleRecord> particles, double currentPhaseSeconds);
        WaterWaveSimulatorKind GetKind() const override
        {
            return WaterWaveSimulatorKind::WAVE_PARTICLE;
        }
        WaterWaveSyncCapability GetSyncCapability() const override
        {
            return {true, false};
        }
        WaterStatus SampleWave(const Vector2 &positionXZ, WaterWaveSample &out) const override;
        void        ExportGpuImpulses(std::span<Vector4> originsAndRadii,
                                      std::span<Vector4> ampsAndDirs,
                                      uint32_t          &outCount) const override;
        uint32_t    GetParticleCount() const
        {
            return static_cast<uint32_t>(particles.size());
        }
        double GetWavePhaseSeconds() const
        {
            return currentPhaseSeconds;
        }

    private:
        WaveParticleSimulatorConfig     config;
        std::vector<WaveParticleRecord> particles;
        double                          currentPhaseSeconds = 0.0;
    };

    class WaveParticleSimulator final : public IWaterWaveSimulator {
    public:
        explicit WaveParticleSimulator(WaveParticleSimulatorConfig config = {});
        WaterWaveSimulatorKind GetKind() const override
        {
            return WaterWaveSimulatorKind::WAVE_PARTICLE;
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
        const WaveParticleSimulatorConfig    &GetConfig() const
        {
            return config;
        }
        uint32_t GetActiveParticleCount() const
        {
            return static_cast<uint32_t>(particles.size());
        }

    private:
        void                            PruneExpired();
        WaveParticleSimulatorConfig     config;
        std::vector<WaveParticleRecord> particles;
        double                          currentPhaseSeconds = 0.0;
        uint64_t                        nextParticleId      = 1;
    };
} // namespace sky::water
