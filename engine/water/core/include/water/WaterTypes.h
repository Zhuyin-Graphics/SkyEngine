//
// Created on 2026/12/17.
//

#pragma once

#include <water/WaterCommon.h>
#include <water/body/OceanWaterBody.h>
#include <water/wave/GerstnerWaveSimulator.h>

namespace sky::water {
    struct WaterLimits {
        static constexpr double   MIN_STEP_SECONDS       = 0.001;
        static constexpr double   MAX_STEP_SECONDS       = 60.0;
        static constexpr double   MAX_TIME_SCALE         = 10000.0;
        static constexpr uint32_t MAX_STEPS              = 1024;
        static constexpr uint32_t MAX_COMMAND_CAPACITY   = 4096;
        static constexpr double   MAX_SIMULATION_SECONDS = 1.e12;
        static constexpr double   MAX_TRANSITION_SECONDS = 1.e9;
        static constexpr double   MAX_ELAPSED_SECONDS    = 1.e6;
        static constexpr uint64_t MAX_TICK               = 1000000000000000ULL;
        static constexpr uint64_t MAX_COMMAND_ID         = 1000000000000000ULL;
    };

    struct WaterConfig {
        WaterGlobalState   initial;
        OceanBodyParams    defaultOcean;
        GerstnerWaveConfig defaultGerstner;
        bool               enableDefaultOcean = true;
        double             stepSeconds        = 0.05;
        double             timeScale          = 1.0;
        uint32_t           maxSteps           = 4;
        uint32_t           commandCapacity    = 256;
        bool               paused             = false;
    };

    enum class WaterCommandType : uint32_t {
        TRANSITION,
        PAUSE,
        RESUME,
        SEEK,
        SET_TIME_SCALE,
        SYNC_WAVE_CLOCK,
        APPLY_WAVE_DISTURBANCE,
        END
    };

    struct WaterCommand {
        WaterCommandType   type = WaterCommandType::TRANSITION;
        WaterGlobalState   target;
        WaterWaveSyncState sync;
        WaveDisturbance    disturbance;
        Uuid               targetBodyId;
        // Transition duration, absolute seek seconds or time scale, according to type.
        double             value = 0.0;
    };

    enum class WaterCommandOutcome : uint32_t {
        APPLIED,
        CANCELLED,
        END
    };

    struct WaterCommandCompletion {
        uint64_t            id      = 0;
        WaterCommandOutcome outcome = WaterCommandOutcome::APPLIED;
    };

    struct WaterCheckpoint {
        WaterConfig        config;
        WaterGlobalState   source;
        WaterGlobalState   target;
        WaterWaveSyncState sync;
        double             simulationSeconds  = 0.0;
        double             syncAnchorSeconds  = 0.0;
        double             transitionStart    = 0.0;
        double             transitionDuration = 0.0;
        double             timeDebt           = 0.0;
        double             timeScale          = 1.0;
        uint64_t           tick               = 0;
        uint64_t           nextCommandId      = 1;
        bool               paused             = false;
    };

    struct WaterDiagnostics {
        double   timeDebt           = 0.0;
        uint32_t pendingCommands    = 0;
        uint32_t unreadCompletions  = 0;
        uint32_t activeBodyCount    = 0;
        bool     ready              = false;
        bool     stopped            = false;
        bool     allBodiesSyncable  = true;
        bool     hasTimeIntegration = false;
    };

    WaterStatus      ValidateWaterConfig(const WaterConfig &value);
    WaterStatus      ValidateWaterCheckpoint(const WaterCheckpoint &value);
    WaterGlobalState EvaluateWater(const WaterCheckpoint &value);
    double           ComputeWavePhaseSeconds(const WaterCheckpoint &value);
} // namespace sky::water
