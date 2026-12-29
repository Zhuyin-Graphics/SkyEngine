//
// Created on 2026/12/21.
//

#pragma once

#include <cstdint>
#include <optional>
#include <vector>
#include <water/WaterCommon.h>
#include <water/WaterTypes.h>
#include <water/body/OceanAnomaly.h>
#include <water/wave/GerstnerWaveSimulator.h>
#include <water/wave/WaterFftSpectrum.h>
#include <water/wave/WaveParticleSimulator.h>

namespace sky::water {
    struct WaveParticleSyncRecord {
        uint64_t particleId            = 0;
        Vector2  originXZ{};
        Vector2  directionXZ{1.f, 0.f};
        float    amplitude             = 0.15f;
        float    radius                = 6.f;
        float    dispersionSpeed       = 4.f;
        float    lifetimeSeconds       = 4.f;
        double   spawnWavePhaseSeconds = 0.0;
    };

    struct WaveParticleSyncState {
        WaveParticleSimulatorConfig         config;
        uint64_t                            nextParticleId = 1;
        std::vector<WaveParticleSyncRecord> particles;
    };

    struct WaterWaveSimulatorSyncState {
        WaterWaveSimulatorKind                   kind = WaterWaveSimulatorKind::END;
        WaterWaveSyncCapability                  capability;
        std::optional<GerstnerWaveConfig>        gerstner;
        std::optional<WaveParticleSyncState>     waveParticles;
        std::vector<WaterWaveSimulatorSyncState> children;
    };

    struct WaterBodySyncState {
        Uuid                                       bodyId;
        WaterBodyType                              bodyType = WaterBodyType::OCEAN;
        WaterWaveSyncCapability                    capability;
        std::optional<WaterWaveSimulatorSyncState> wave;
        std::optional<OceanFftSettings>            oceanFft;
        std::optional<OceanAnomalySyncState>       oceanAnomalies;
    };

    struct WaterClockSyncPayload {
        double   wavePhaseSeconds  = 0.0;
        double   simulationSeconds = 0.0;
        double   timeScale         = 1.0;
        uint64_t authorityTick     = 0;
        uint64_t clockRevision     = 0;
        bool     paused            = false;
    };

    struct WaterSessionSyncState {
        WaterClockSyncPayload           clock;
        WaterGlobalState                source;
        WaterGlobalState                target;
        double                          transitionStart    = 0.0;
        double                          transitionDuration = 0.0;
        std::optional<Vector3>          externalWind;
        WaterWaveSyncCapability         capability;
        std::vector<WaterBodySyncState> bodies;
    };

    WaterStatus ValidateWaveParticleSyncRecord(const WaveParticleSyncRecord &value);
    WaterStatus ValidateWaveParticleSyncState(const WaveParticleSyncState &value);
    WaterStatus ValidateWaterWaveSimulatorSyncState(const WaterWaveSimulatorSyncState &value);
    WaterStatus ValidateWaterBodySyncState(const WaterBodySyncState &value);
    WaterStatus ValidateWaterSessionSyncState(const WaterSessionSyncState &value);
} // namespace sky::water
