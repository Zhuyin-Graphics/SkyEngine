//
// Created on 2026/12/17.
//

#pragma once

#include <core/math/Vector2.h>
#include <core/math/Vector3.h>
#include <core/math/Vector4.h>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <water/WaterCommon.h>

namespace sky::water {
    struct GerstnerWaveConfig;
    struct WaterWaveSimulatorSyncState;

    enum class WaterWaveSimulatorKind : uint32_t {
        GERSTNER,
        WAVE_PARTICLE,
        COMPOSITE,
        END
    };

    struct WaterWaveSample {
        Vector3 displacement{};
        Vector3 normal{0.f, 1.f, 0.f};
        Vector3 orbitalVelocity{};
        float   crestFoam = 0.f;
    };

    struct WaveDisturbance {
        Vector2               originXZ{};
        Vector2               directionXZ{1.f, 0.f};
        float                 amplitude       = 0.15f;
        float                 radius          = 6.f;
        float                 dispersionSpeed = 4.f;
        float                 lifetimeSeconds = 4.f;
        std::optional<double> spawnWavePhaseSeconds;
    };

    WaterStatus ValidateWaveDisturbance(const WaveDisturbance &value);

    // Immutable spatial wave field captured from a simulator; safe across threads.
    class IWaterWaveField {
    public:
        virtual ~IWaterWaveField()                                                            = default;
        virtual WaterWaveSimulatorKind  GetKind() const                                       = 0;
        virtual WaterWaveSyncCapability GetSyncCapability() const
        {
            return {true, false};
        }
        bool IsSyncable() const
        {
            return GetSyncCapability().syncable;
        }
        bool HasTimeIntegration() const
        {
            return GetSyncCapability().hasTimeIntegration;
        }
        virtual WaterStatus SampleWave(const Vector2 &positionXZ, WaterWaveSample &out) const = 0;
        virtual WaterStatus SampleNonGerstnerWave(const Vector2 &positionXZ, WaterWaveSample &out) const
        {
            return SampleWave(positionXZ, out);
        }
        virtual void        ExportGpuImpulses(std::span<Vector4> originsAndRadii,
                                              std::span<Vector4> ampsAndDirs,
                                              uint32_t          &outCount) const
        {
            (void)originsAndRadii;
            (void)ampsAndDirs;
            outCount = 0;
        }
        virtual bool ExtractGerstnerConfig(GerstnerWaveConfig &out) const
        {
            (void)out;
            return false;
        }
    };

    // Stateful wave simulator decoupled from water geometry and World session logic.
    class IWaterWaveSimulator {
    public:
        virtual ~IWaterWaveSimulator()                                                = default;
        virtual WaterWaveSimulatorKind  GetKind() const                               = 0;
        virtual WaterWaveSyncCapability GetSyncCapability() const
        {
            return {true, false};
        }
        bool IsSyncable() const
        {
            return GetSyncCapability().syncable;
        }
        bool HasTimeIntegration() const
        {
            return GetSyncCapability().hasTimeIntegration;
        }
        virtual WaterStatus ExportSyncState(WaterWaveSimulatorSyncState &out) const
        {
            (void)out;
            return WaterError{WaterErrorCode::INCOMPATIBLE, "Wave simulator does not support sync export"};
        }
        virtual WaterStatus CanApplySyncState(const WaterWaveSimulatorSyncState &state) const
        {
            (void)state;
            return WaterError{WaterErrorCode::INCOMPATIBLE, "Wave simulator does not support sync import"};
        }
        virtual WaterStatus ApplySyncState(const WaterWaveSimulatorSyncState &state, double wavePhaseSeconds)
        {
            (void)state;
            (void)wavePhaseSeconds;
            return WaterError{WaterErrorCode::INCOMPATIBLE, "Wave simulator does not support sync import"};
        }
        virtual WaterStatus                           Validate() const                = 0;
        virtual void                                  Step(double dtSeconds, double wavePhaseSeconds) = 0;
        virtual WaterStatus                           ApplyDisturbance(const WaveDisturbance &impulse) = 0;
        virtual void                                  Reset()                         = 0;
        virtual std::shared_ptr<const IWaterWaveField> CaptureField() const           = 0;
        virtual std::unique_ptr<IWaterWaveSimulator>  Clone() const                   = 0;
    };
} // namespace sky::water
