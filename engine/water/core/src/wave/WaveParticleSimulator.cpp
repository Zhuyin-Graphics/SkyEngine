//
// Created on 2026/12/17.
//

#include <water/wave/WaveParticleSimulator.h>

#include "WaterValidation.h"
#include <algorithm>
#include <cmath>
#include <water/WaterSync.h>

namespace sky::water {
    namespace {
        constexpr float PI = 3.14159265358979323846f;
    } // namespace

    WaterStatus ValidateWaveParticleSimulatorConfig(const WaveParticleSimulatorConfig &value)
    {
        if (value.maxParticles == 0 || value.maxParticles > WaterStateLimits::MAX_WAVE_PARTICLES ||
            !detail::InRange(value.globalDamping, 0.0, 100.0) ||
            !detail::InRange(value.foamTransferScale, 0.0, 10.0)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaveParticleSimulatorConfig"};
        }
        return {};
    }

    WaveParticleField::WaveParticleField(WaveParticleSimulatorConfig cfg, std::vector<WaveParticleRecord> list, double phaseSeconds)
        : config(cfg), particles(std::move(list)), currentPhaseSeconds(phaseSeconds)
    {
    }

    WaterStatus WaveParticleField::SampleWave(const Vector2 &positionXZ, WaterWaveSample &out) const
    {
        if (!std::isfinite(positionXZ.x) || !std::isfinite(positionXZ.y))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Wave particle sample position must be finite"};

        Vector3 displacement{};
        Vector3 slopeAccum{};
        Vector3 velocity{};
        float   foam = 0.f;

        for (const auto &wp : particles) {
            const double age = currentPhaseSeconds - wp.spawnWavePhaseSeconds;
            if (age < 0.0 || age > static_cast<double>(wp.lifetimeSeconds))
                continue;
            const float dx         = positionXZ.x - wp.originXZ.x;
            const float dz         = positionXZ.y - wp.originXZ.y;
            const float dist       = std::sqrt(dx * dx + dz * dz);
            const float ringRadius = wp.dispersionSpeed * static_cast<float>(age);
            const float delta      = dist - ringRadius;
            if (std::abs(delta) > wp.radius)
                continue;

            const float lifeFactor = std::max(0.f, 1.f - static_cast<float>(age) / wp.lifetimeSeconds);
            const float damping    = std::exp(-config.globalDamping * static_cast<float>(age));
            const float theta      = delta / wp.radius * (PI * 0.5f);
            const float envelope   = lifeFactor * damping * std::cos(theta);
            const float pulse      = wp.amplitude * envelope;
            displacement.y += pulse;

            if (dist > 1e-4f) {
                const float invD   = 1.f / dist;
                const float rx     = dx * invD;
                const float rz     = dz * invD;
                const float dPulse = -wp.amplitude * lifeFactor * damping * std::sin(theta) * (PI * 0.5f / wp.radius);
                slopeAccum.x += dPulse * rx;
                slopeAccum.z += dPulse * rz;
                displacement.x -= pulse * 0.15f * rx;
                displacement.z -= pulse * 0.15f * rz;
                const float orbitalSpeed = wp.dispersionSpeed * std::clamp(pulse / wp.radius, -1.f, 1.f) * 0.5f;
                velocity.x += rx * orbitalSpeed;
                velocity.z += rz * orbitalSpeed;
            }
            foam += std::abs(pulse) * config.foamTransferScale;
        }

        Vector3 normal{-slopeAccum.x, 1.f, -slopeAccum.z};
        normal.Normalize();
        out.displacement    = displacement;
        out.normal          = normal;
        out.orbitalVelocity = velocity;
        out.crestFoam       = std::clamp(foam, 0.f, 1.f);
        return {};
    }

    void WaveParticleField::ExportGpuImpulses(std::span<Vector4> originsAndRadii,
                                              std::span<Vector4> ampsAndDirs,
                                              uint32_t          &outCount) const
    {
        const uint32_t limit = static_cast<uint32_t>(std::min(originsAndRadii.size(), ampsAndDirs.size()));
        if (limit == 0u) {
            outCount = 0u;
            return;
        }

        std::vector<const WaveParticleRecord *> active;
        active.reserve(particles.size());
        for (const auto &wp : particles) {
            const double age = currentPhaseSeconds - wp.spawnWavePhaseSeconds;
            if (age >= 0.0 && age <= static_cast<double>(wp.lifetimeSeconds))
                active.push_back(&wp);
        }
        // Deterministic ordering guarantees identical GPU truncation across peers regardless of arrival order.
        std::sort(active.begin(), active.end(), [](const WaveParticleRecord *a, const WaveParticleRecord *b) {
            if (a->spawnWavePhaseSeconds != b->spawnWavePhaseSeconds)
                return a->spawnWavePhaseSeconds > b->spawnWavePhaseSeconds;
            return a->particleId > b->particleId;
        });

        uint32_t written = 0u;
        for (const WaveParticleRecord *wp : active) {
            if (written >= limit)
                break;
            const double age        = currentPhaseSeconds - wp->spawnWavePhaseSeconds;
            const float  lifeFactor = std::max(0.f, 1.f - static_cast<float>(age) / wp->lifetimeSeconds);
            const float  damping    = std::exp(-config.globalDamping * static_cast<float>(age));
            const float  ringRadius = wp->dispersionSpeed * static_cast<float>(age);
            originsAndRadii[written] = {wp->originXZ.x, wp->originXZ.y, wp->radius, ringRadius};
            ampsAndDirs[written]     = {wp->amplitude * lifeFactor * damping, wp->directionXZ.x, wp->directionXZ.y, 1.f};
            ++written;
        }
        outCount = written;
    }

    WaveParticleSimulator::WaveParticleSimulator(WaveParticleSimulatorConfig cfg) : config(cfg)
    {
    }

    WaterStatus WaveParticleSimulator::Validate() const
    {
        return ValidateWaveParticleSimulatorConfig(config);
    }

    WaterStatus WaveParticleSimulator::ExportSyncState(WaterWaveSimulatorSyncState &out) const
    {
        WaterWaveSimulatorSyncState state;
        state.kind       = WaterWaveSimulatorKind::WAVE_PARTICLE;
        state.capability = GetSyncCapability();

        WaveParticleSyncState wpState;
        wpState.config         = config;
        wpState.nextParticleId = nextParticleId;
        wpState.particles.reserve(particles.size());
        for (const auto &wp : particles) {
            const double age = currentPhaseSeconds - wp.spawnWavePhaseSeconds;
            if (age > static_cast<double>(wp.lifetimeSeconds))
                continue;
            wpState.particles.push_back({
                wp.particleId,
                wp.originXZ,
                wp.directionXZ,
                wp.amplitude,
                wp.radius,
                wp.dispersionSpeed,
                wp.lifetimeSeconds,
                wp.spawnWavePhaseSeconds,
            });
        }
        state.waveParticles = std::move(wpState);
        out                 = std::move(state);
        return {};
    }

    WaterStatus WaveParticleSimulator::CanApplySyncState(const WaterWaveSimulatorSyncState &state) const
    {
        if (state.kind != WaterWaveSimulatorKind::WAVE_PARTICLE || !state.capability.syncable || !state.waveParticles.has_value())
            return WaterError{WaterErrorCode::INCOMPATIBLE, "Sync state is incompatible with WaveParticleSimulator"};
        return ValidateWaveParticleSyncState(*state.waveParticles);
    }

    WaterStatus WaveParticleSimulator::ApplySyncState(const WaterWaveSimulatorSyncState &state, double wavePhaseSeconds)
    {
        if (!detail::InRange(wavePhaseSeconds, 0.0, WaterLimits::MAX_SIMULATION_SECONDS))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid wavePhaseSeconds for WaveParticle sync"};
        if (const auto error = CanApplySyncState(state))
            return error;

        const auto &wpState = *state.waveParticles;
        config              = wpState.config;
        nextParticleId      = wpState.nextParticleId;
        currentPhaseSeconds = wavePhaseSeconds;
        particles.clear();
        particles.reserve(wpState.particles.size());
        for (const auto &rec : wpState.particles) {
            particles.push_back({
                rec.particleId,
                rec.originXZ,
                rec.directionXZ,
                rec.amplitude,
                rec.radius,
                rec.dispersionSpeed,
                rec.lifetimeSeconds,
                rec.spawnWavePhaseSeconds,
            });
        }
        PruneExpired();
        return {};
    }

    void WaveParticleSimulator::PruneExpired()
    {
        size_t live = 0;
        for (size_t i = 0; i < particles.size(); ++i) {
            const auto  &wp  = particles[i];
            const double age = currentPhaseSeconds - wp.spawnWavePhaseSeconds;
            if (age <= static_cast<double>(wp.lifetimeSeconds))
                particles[live++] = wp;
        }
        particles.resize(live);
    }

    void WaveParticleSimulator::Step(double, double wavePhaseSeconds)
    {
        currentPhaseSeconds = wavePhaseSeconds;
        PruneExpired();
    }

    WaterStatus WaveParticleSimulator::ApplyDisturbance(const WaveDisturbance &impulse)
    {
        if (const auto error = ValidateWaveDisturbance(impulse))
            return error;
        WaveParticleRecord rec;
        rec.particleId            = nextParticleId++;
        rec.originXZ              = impulse.originXZ;
        rec.directionXZ           = impulse.directionXZ;
        rec.amplitude             = impulse.amplitude;
        rec.radius                = impulse.radius;
        rec.dispersionSpeed       = impulse.dispersionSpeed;
        rec.lifetimeSeconds       = impulse.lifetimeSeconds;
        rec.spawnWavePhaseSeconds = impulse.spawnWavePhaseSeconds.value_or(currentPhaseSeconds);
        if (config.maxParticles == 0)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "WaveParticle maxParticles must be positive"};
        PruneExpired();
        const auto olderRecord = [](const WaveParticleRecord &a, const WaveParticleRecord &b) {
            if (a.spawnWavePhaseSeconds != b.spawnWavePhaseSeconds)
                return a.spawnWavePhaseSeconds < b.spawnWavePhaseSeconds;
            return a.particleId < b.particleId;
        };
        while (particles.size() > config.maxParticles) {
            const auto oldest = std::min_element(particles.begin(), particles.end(), olderRecord);
            particles.erase(oldest);
        }
        if (particles.size() == config.maxParticles) {
            const auto oldest = std::min_element(particles.begin(), particles.end(), olderRecord);
            *oldest           = rec;
        } else {
            particles.push_back(rec);
        }
        return {};
    }

    void WaveParticleSimulator::Reset()
    {
        particles.clear();
        currentPhaseSeconds = 0.0;
        nextParticleId      = 1;
    }

    std::shared_ptr<const IWaterWaveField> WaveParticleSimulator::CaptureField() const
    {
        return std::make_shared<WaveParticleField>(config, particles, currentPhaseSeconds);
    }

    std::unique_ptr<IWaterWaveSimulator> WaveParticleSimulator::Clone() const
    {
        auto copy                 = std::make_unique<WaveParticleSimulator>(config);
        copy->particles           = particles;
        copy->currentPhaseSeconds = currentPhaseSeconds;
        copy->nextParticleId      = nextParticleId;
        return copy;
    }
} // namespace sky::water
