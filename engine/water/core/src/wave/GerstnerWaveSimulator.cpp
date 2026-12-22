//
// Created on 2026/12/17.
//

#include <water/wave/GerstnerWaveSimulator.h>

#include "WaterValidation.h"
#include <algorithm>
#include <cmath>
#include <water/WaterSync.h>

namespace sky::water {
    namespace {
        constexpr float  PI        = 3.14159265358979323846f;
        constexpr double PI_DOUBLE = 3.14159265358979323846;
        constexpr float  GRAVITY   = 9.81f;
    } // namespace

    WaterStatus ValidateWaveDisturbance(const WaveDisturbance &value)
    {
        if (!detail::FiniteVec2(value.originXZ) ||
            !detail::FiniteVec2(value.directionXZ) ||
            !detail::InRange(value.amplitude, -WaterStateLimits::MAX_WAVE_AMPLITUDE, WaterStateLimits::MAX_WAVE_AMPLITUDE) ||
            !detail::InRange(value.radius, 0.05, WaterStateLimits::MAX_PARTICLE_RADIUS) ||
            !detail::InRange(value.dispersionSpeed, 0.0, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(value.lifetimeSeconds, 0.01, WaterStateLimits::MAX_PARTICLE_LIFETIME) ||
            (value.spawnWavePhaseSeconds.has_value() &&
             !detail::InRange(*value.spawnWavePhaseSeconds, 0.0, WaterLimits::MAX_SIMULATION_SECONDS))) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaveDisturbance parameters"};
        }
        return {};
    }

    WaterStatus ValidateGerstnerWaveConfig(const GerstnerWaveConfig &value)
    {
        if (value.waveCount > WaterStateLimits::MAX_GERSTNER_WAVES)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Gerstner wave count exceeds maximum"};
        for (const auto &wave : value.waves) {
            if (!detail::InRange(wave.wavelength, WaterStateLimits::MIN_WAVELENGTH, WaterStateLimits::MAX_WAVELENGTH) ||
                !detail::InRange(wave.amplitude, 0.0, WaterStateLimits::MAX_WAVE_AMPLITUDE) ||
                !detail::InRange(wave.steepness, 0.0, WaterStateLimits::MAX_STEEPNESS) ||
                !std::isfinite(wave.directionRadians) ||
                !detail::InRange(wave.speedScale, 0.0, 100.0) ||
                !std::isfinite(wave.phaseOffset)) {
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid GerstnerWaveLayer parameters"};
            }
        }
        return {};
    }

    GerstnerWaveField::GerstnerWaveField(GerstnerWaveConfig cfg, double wavePhaseSeconds)
        : config(cfg), phaseSeconds(wavePhaseSeconds)
    {
    }

    WaterStatus GerstnerWaveField::SampleWave(const Vector2 &positionXZ, WaterWaveSample &out) const
    {
        if (!std::isfinite(positionXZ.x) || !std::isfinite(positionXZ.y))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Gerstner sample position must be finite"};

        Vector3 displacement{};
        Vector3 tangentX{1.f, 0.f, 0.f};
        Vector3 tangentZ{0.f, 0.f, 1.f};
        Vector3 velocity{};
        float   crestEnergy = 0.f;

        const uint32_t count = std::min<uint32_t>(config.waveCount, WaterStateLimits::MAX_GERSTNER_WAVES);
        for (uint32_t i = 0; i < count; ++i) {
            const auto &w = config.waves[i];
            if (w.amplitude <= 0.f)
                continue;
            const float k     = 2.f * PI / std::max(w.wavelength, WaterStateLimits::MIN_WAVELENGTH);
            const float omega = std::sqrt(GRAVITY * k) * w.speedScale;
            const float dx    = std::cos(w.directionRadians);
            const float dz    = std::sin(w.directionRadians);
            const float  q           = w.steepness / (k * w.amplitude * static_cast<float>(std::max(1u, count)));
            const double timePhase   = std::fmod(static_cast<double>(omega) * phaseSeconds, 2.0 * PI_DOUBLE);
            const float  phase       = k * (dx * positionXZ.x + dz * positionXZ.y) - static_cast<float>(timePhase) + w.phaseOffset;
            const float c     = std::cos(phase);
            const float s     = std::sin(phase);
            const float qa    = q * w.amplitude;

            displacement.x += qa * dx * c;
            displacement.y += w.amplitude * s;
            displacement.z += qa * dz * c;

            const float wa = k * w.amplitude;
            tangentX.x -= q * dx * dx * wa * s;
            tangentX.y += dx * wa * c;
            tangentX.z -= q * dx * dz * wa * s;

            tangentZ.x -= q * dx * dz * wa * s;
            tangentZ.y += dz * wa * c;
            tangentZ.z -= q * dz * dz * wa * s;

            const float orbital = omega * w.amplitude;
            velocity.x += dx * orbital * c;
            velocity.y += orbital * s;
            velocity.z += dz * orbital * c;
            crestEnergy += std::max(0.f, s) * w.steepness;
        }

        Vector3 normal = tangentZ.Cross(tangentX);
        if (normal.Dot(normal) <= 1e-8f) {
            normal = {0.f, 1.f, 0.f};
        } else {
            normal.Normalize();
            if (normal.y < 0.f)
                normal = -normal;
        }

        out.displacement    = displacement;
        out.normal          = normal;
        out.orbitalVelocity = velocity;
        out.crestFoam       = count > 0 ? std::clamp(crestEnergy / static_cast<float>(count), 0.f, 1.f) : 0.f;
        return {};
    }

    WaterStatus GerstnerWaveField::SampleNonGerstnerWave(const Vector2 &positionXZ, WaterWaveSample &out) const
    {
        if (!std::isfinite(positionXZ.x) || !std::isfinite(positionXZ.y))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Gerstner sample position must be finite"};
        out = {};
        return {};
    }

    bool GerstnerWaveField::ExtractGerstnerConfig(GerstnerWaveConfig &out) const
    {
        out = config;
        return true;
    }

    GerstnerWaveSimulator::GerstnerWaveSimulator(GerstnerWaveConfig cfg) : config(cfg)
    {
    }

    WaterStatus GerstnerWaveSimulator::ExportSyncState(WaterWaveSimulatorSyncState &out) const
    {
        WaterWaveSimulatorSyncState state;
        state.kind       = WaterWaveSimulatorKind::GERSTNER;
        state.capability = GetSyncCapability();
        state.gerstner   = config;
        out              = std::move(state);
        return {};
    }

    WaterStatus GerstnerWaveSimulator::CanApplySyncState(const WaterWaveSimulatorSyncState &state) const
    {
        if (state.kind != WaterWaveSimulatorKind::GERSTNER || !state.capability.syncable || !state.gerstner.has_value())
            return WaterError{WaterErrorCode::INCOMPATIBLE, "Sync state is incompatible with GerstnerWaveSimulator"};
        return ValidateGerstnerWaveConfig(*state.gerstner);
    }

    WaterStatus GerstnerWaveSimulator::ApplySyncState(const WaterWaveSimulatorSyncState &state, double wavePhaseSeconds)
    {
        if (!detail::InRange(wavePhaseSeconds, 0.0, WaterLimits::MAX_SIMULATION_SECONDS))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid wavePhaseSeconds for Gerstner sync"};
        if (const auto error = CanApplySyncState(state))
            return error;
        config       = *state.gerstner;
        phaseSeconds = wavePhaseSeconds;
        return {};
    }

    WaterStatus GerstnerWaveSimulator::Validate() const
    {
        return ValidateGerstnerWaveConfig(config);
    }

    void GerstnerWaveSimulator::Step(double, double wavePhaseSeconds)
    {
        phaseSeconds = wavePhaseSeconds;
    }

    WaterStatus GerstnerWaveSimulator::ApplyDisturbance(const WaveDisturbance &impulse)
    {
        return ValidateWaveDisturbance(impulse);
    }

    void GerstnerWaveSimulator::Reset()
    {
        phaseSeconds = 0.0;
    }

    std::shared_ptr<const IWaterWaveField> GerstnerWaveSimulator::CaptureField() const
    {
        return std::make_shared<GerstnerWaveField>(config, phaseSeconds);
    }

    std::unique_ptr<IWaterWaveSimulator> GerstnerWaveSimulator::Clone() const
    {
        auto copy          = std::make_unique<GerstnerWaveSimulator>(config);
        copy->phaseSeconds = phaseSeconds;
        return copy;
    }
} // namespace sky::water
