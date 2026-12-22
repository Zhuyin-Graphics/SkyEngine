//
// Created on 2026/12/17.
//

#pragma once

#include <vector>
#include <water/wave/IWaterWaveSimulator.h>

namespace sky::water {
    class CompositeWaveField final : public IWaterWaveField {
    public:
        explicit CompositeWaveField(std::vector<std::shared_ptr<const IWaterWaveField>> fields);
        WaterWaveSimulatorKind GetKind() const override
        {
            return WaterWaveSimulatorKind::COMPOSITE;
        }
        WaterWaveSyncCapability GetSyncCapability() const override;
        WaterStatus SampleWave(const Vector2 &positionXZ, WaterWaveSample &out) const override;
        WaterStatus SampleNonGerstnerWave(const Vector2 &positionXZ, WaterWaveSample &out) const override;
        void        ExportGpuImpulses(std::span<Vector4> originsAndRadii,
                                      std::span<Vector4> ampsAndDirs,
                                      uint32_t          &outCount) const override;
        bool        ExtractGerstnerConfig(GerstnerWaveConfig &out) const override;

    private:
        std::vector<std::shared_ptr<const IWaterWaveField>> fields;
    };

    class CompositeWaveSimulator final : public IWaterWaveSimulator {
    public:
        CompositeWaveSimulator() = default;
        void AddSimulator(std::unique_ptr<IWaterWaveSimulator> simulator);

        WaterWaveSimulatorKind GetKind() const override
        {
            return WaterWaveSimulatorKind::COMPOSITE;
        }
        WaterWaveSyncCapability               GetSyncCapability() const override;
        WaterStatus                           ExportSyncState(WaterWaveSimulatorSyncState &out) const override;
        WaterStatus                           CanApplySyncState(const WaterWaveSimulatorSyncState &state) const override;
        WaterStatus                           ApplySyncState(const WaterWaveSimulatorSyncState &state, double wavePhaseSeconds) override;
        WaterStatus                           Validate() const override;
        void                                  Step(double dtSeconds, double wavePhaseSeconds) override;
        WaterStatus                           ApplyDisturbance(const WaveDisturbance &impulse) override;
        void                                  Reset() override;
        std::shared_ptr<const IWaterWaveField> CaptureField() const override;
        std::unique_ptr<IWaterWaveSimulator>  Clone() const override;
        size_t                                GetSimulatorCount() const
        {
            return simulators.size();
        }
        const std::vector<std::unique_ptr<IWaterWaveSimulator>> &GetSimulators() const
        {
            return simulators;
        }

    private:
        std::vector<std::unique_ptr<IWaterWaveSimulator>> simulators;
    };
} // namespace sky::water
