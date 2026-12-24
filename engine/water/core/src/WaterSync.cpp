//
// Created on 2026/12/21.
//

#include <water/WaterSync.h>

#include "WaterValidation.h"
#include <cmath>
#include <unordered_set>

namespace sky::water {
    namespace {
        WaterStatus ValidateSimulatorSyncRecursive(const WaterWaveSimulatorSyncState &value,
                                                   uint32_t                           depth,
                                                   uint32_t                          &remainingNodes)
        {
            if (remainingNodes == 0u)
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Water simulator sync node count exceeds maximum limit"};
            --remainingNodes;
            if (depth > WaterStateLimits::MAX_SYNC_COMPOSITE_DEPTH)
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Water simulator sync nesting exceeds maximum depth"};
            if (static_cast<uint32_t>(value.kind) >= static_cast<uint32_t>(WaterWaveSimulatorKind::END))
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaterWaveSimulatorKind in sync state"};
            if (value.kind != WaterWaveSimulatorKind::COMPOSITE && !value.children.empty())
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Non-composite simulator sync state cannot have children"};
            if (value.children.size() > WaterStateLimits::MAX_COMPOSITE_CHILDREN)
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Composite simulator sync child count exceeds maximum limit"};

            // Validate populated payloads and children even when syncable is false to reject corrupt state early.
            if (value.gerstner.has_value()) {
                if (const auto error = ValidateGerstnerWaveConfig(*value.gerstner))
                    return error;
            }
            if (value.waveParticles.has_value()) {
                if (const auto error = ValidateWaveParticleSyncState(*value.waveParticles))
                    return error;
            }
            WaterWaveSyncCapability combined;
            for (const auto &child : value.children) {
                if (const auto error = ValidateSimulatorSyncRecursive(child, depth + 1u, remainingNodes))
                    return error;
                combined = CombineSyncCapability(combined, child.capability);
            }
            if (!value.capability.syncable)
                return {};

            switch (value.kind) {
            case WaterWaveSimulatorKind::GERSTNER:
                if (!value.gerstner.has_value())
                    return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Syncable Gerstner sync state missing config"};
                return {};
            case WaterWaveSimulatorKind::WAVE_PARTICLE:
                if (!value.waveParticles.has_value())
                    return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Syncable WaveParticle sync state missing state"};
                return {};
            case WaterWaveSimulatorKind::COMPOSITE:
                if (!combined.syncable)
                    return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Composite sync state marked syncable with non-syncable child"};
                return {};
            default:
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Unsupported WaterWaveSimulatorKind in sync state"};
            }
        }
    } // namespace

    WaterStatus ValidateWaveParticleSyncRecord(const WaveParticleSyncRecord &value)
    {
        if (value.particleId == 0u ||
            !detail::FiniteVec2(value.originXZ) ||
            !detail::FiniteVec2(value.directionXZ) ||
            !detail::InRange(value.amplitude, -WaterStateLimits::MAX_WAVE_AMPLITUDE, WaterStateLimits::MAX_WAVE_AMPLITUDE) ||
            !detail::InRange(value.radius, 0.05, WaterStateLimits::MAX_PARTICLE_RADIUS) ||
            !detail::InRange(value.dispersionSpeed, 0.0, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(value.lifetimeSeconds, 0.01, WaterStateLimits::MAX_PARTICLE_LIFETIME) ||
            !detail::InRange(value.spawnWavePhaseSeconds, 0.0, WaterLimits::MAX_SIMULATION_SECONDS)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaveParticleSyncRecord"};
        }
        return {};
    }

    WaterStatus ValidateWaveParticleSyncState(const WaveParticleSyncState &value)
    {
        if (const auto error = ValidateWaveParticleSimulatorConfig(value.config))
            return error;
        if (value.nextParticleId == 0u || value.particles.size() > value.config.maxParticles)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaveParticleSyncState counters or capacity"};
        for (const auto &rec : value.particles) {
            if (const auto error = ValidateWaveParticleSyncRecord(rec))
                return error;
        }
        return {};
    }

    WaterStatus ValidateWaterWaveSimulatorSyncState(const WaterWaveSimulatorSyncState &value)
    {
        uint32_t remainingNodes = WaterStateLimits::MAX_COMPOSITE_NODES;
        return ValidateSimulatorSyncRecursive(value, 0u, remainingNodes);
    }

    WaterStatus ValidateWaterBodySyncState(const WaterBodySyncState &value)
    {
        if (!value.bodyId || static_cast<uint32_t>(value.bodyType) >= static_cast<uint32_t>(WaterBodyType::END))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaterBodySyncState identity or type"};
        if (value.capability.syncable) {
            if (!value.wave.has_value())
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Syncable WaterBodySyncState missing wave state"};
            if (const auto error = ValidateWaterWaveSimulatorSyncState(*value.wave))
                return error;
            if (!value.wave->capability.syncable)
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Body sync state marked syncable with non-syncable wave state"};
        } else if (value.wave.has_value()) {
            if (const auto error = ValidateWaterWaveSimulatorSyncState(*value.wave))
                return error;
        }
        if (value.oceanFft.has_value()) {
            if (const auto error = ValidateOceanFftSettings(*value.oceanFft))
                return error;
        }
        if (value.oceanAnomalies.has_value()) {
            if (const auto error = ValidateOceanAnomalies(value.oceanAnomalies->whirlpools, value.oceanAnomalies->breakingWaves))
                return error;
        }
        return {};
    }

    WaterStatus ValidateWaterSessionSyncState(const WaterSessionSyncState &value)
    {
        if (!detail::InRange(value.clock.wavePhaseSeconds, 0.0, WaterLimits::MAX_SIMULATION_SECONDS) ||
            !detail::InRange(value.clock.simulationSeconds, 0.0, WaterLimits::MAX_SIMULATION_SECONDS) ||
            !detail::InRange(value.clock.timeScale, 0.0, WaterLimits::MAX_TIME_SCALE) ||
            value.clock.authorityTick > WaterLimits::MAX_TICK) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaterClockSyncPayload"};
        }
        if (const auto error = ValidateWaterGlobalState(value.source))
            return error;
        if (const auto error = ValidateWaterGlobalState(value.target))
            return error;
        if (!detail::InRange(value.transitionStart, 0.0, WaterLimits::MAX_SIMULATION_SECONDS) ||
            !detail::InRange(value.transitionDuration, 0.0, WaterLimits::MAX_TRANSITION_SECONDS)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid transition window in WaterSessionSyncState"};
        }
        if (value.externalWind.has_value() &&
            (!detail::FiniteVec3(*value.externalWind) ||
             !detail::InRange(value.externalWind->x, -WaterStateLimits::MAX_SPEED, WaterStateLimits::MAX_SPEED) ||
             !detail::InRange(value.externalWind->y, -WaterStateLimits::MAX_SPEED, WaterStateLimits::MAX_SPEED) ||
             !detail::InRange(value.externalWind->z, -WaterStateLimits::MAX_SPEED, WaterStateLimits::MAX_SPEED))) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid externalWind in WaterSessionSyncState"};
        }
        if (value.bodies.size() > WaterStateLimits::MAX_WATER_BODIES)
            return WaterError{WaterErrorCode::CAPACITY, "WaterSessionSyncState body count exceeds limit"};
        std::unordered_set<Uuid> seenBodyIds;
        seenBodyIds.reserve(value.bodies.size());
        for (const auto &body : value.bodies) {
            if (const auto error = ValidateWaterBodySyncState(body))
                return error;
            if (!seenBodyIds.insert(body.bodyId).second)
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Duplicate bodyId in WaterSessionSyncState"};
            if (value.capability.syncable && !body.capability.syncable)
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Session sync state marked syncable with non-syncable body"};
        }
        return {};
    }
} // namespace sky::water
