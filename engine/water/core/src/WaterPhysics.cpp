//
// Created on 2026/12/17.
//

#include <water/WaterPhysics.h>

#include "WaterValidation.h"
#include <algorithm>
#include <cmath>

namespace sky::water {
    WaterStatus ValidateBuoyancySettings(const BuoyancySettings &value)
    {
        if (!detail::InRange(value.fluidDensity, 1.0, 50000.0) ||
            !detail::InRange(value.gravity, 0.0, 1000.0) ||
            !detail::InRange(value.linearDrag, 0.0, 1000.0) ||
            !detail::InRange(value.angularDrag, 0.0, 1000.0) ||
            !detail::InRange(value.flowDriveScale, 0.0, 100.0) ||
            !detail::InRange(value.maxAcceleration, 0.0, 100000.0)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid buoyancy settings"};
        }
        return {};
    }

    WaterStatus ValidateWaterWakeSettings(const WaterWakeSettings &value)
    {
        if (!detail::InRange(value.minRelativeSpeed, 0.0, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(value.emitIntervalSeconds, 0.01, 60.0) ||
            !detail::InRange(value.amplitudeScale, 0.0, 10.0) ||
            !detail::InRange(value.maxAmplitude, 0.005, WaterStateLimits::MAX_WAVE_AMPLITUDE) ||
            !detail::InRange(value.baseRadius, 0.05, WaterStateLimits::MAX_PARTICLE_RADIUS) ||
            !detail::InRange(value.dispersionSpeed, 0.05, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(value.lifetimeSeconds, 0.05, WaterStateLimits::MAX_PARTICLE_LIFETIME)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid water wake settings"};
        }
        return {};
    }

    WaterStatus EvaluateWaterSubmersion(const WaterSnapshot &snapshot, const WaterSubmersionQuery &query, WaterSubmersionResult &out)
    {
        if (!detail::FiniteVec3(query.center) || !detail::InRange(query.radius, 0.001, 10000.0))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid water submersion query"};
        WaterSurfaceSample sample;
        if (const auto error = snapshot.SampleSurface(query.center, sample))
            return error;

        const float bottomY        = query.center.y - query.radius;
        float       immersionDepth = std::max(0.f, sample.surfaceHeight - bottomY);
        if (sample.insideWaterBody && sample.waterDepth > 0.f)
            immersionDepth = std::min(immersionDepth, sample.waterDepth);
        const float ratio          = std::clamp(immersionDepth / (2.f * query.radius), 0.f, 1.f);
        out.surfaceHeight          = sample.surfaceHeight;
        out.immersionDepth         = immersionDepth;
        out.submergedRatio         = ratio;
        out.surfaceNormal          = sample.normal;
        out.waterVelocity          = sample.velocity;
        out.submerged              = sample.insideWaterBody && ratio > 0.f;
        return {};
    }

    namespace {
        WaterStatus EvaluateBuoyancyInternal(const WaterSnapshot              &snapshot,
                                             const WaterRigidBodyState        &body,
                                             const BuoyancySettings           &settings,
                                             std::span<const BuoyancyPontoon>  pontoons,
                                             BuoyancyForceResult              &out,
                                             std::span<BuoyancyPontoonForce>   outPontoonForces)
        {
            if (const auto error = ValidateBuoyancySettings(settings))
                return error;
            if (!detail::FiniteVec3(body.position) || !detail::FiniteVec3(body.linearVelocity) || !detail::FiniteVec3(body.angularVelocity) ||
                !detail::InRange(body.mass, 0.001, 1e9)) {
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid rigid body state for buoyancy evaluation"};
            }
            if (pontoons.empty())
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Buoyancy evaluation requires at least one pontoon"};
            if (!outPontoonForces.empty() && outPontoonForces.size() != pontoons.size())
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Pontoon force output size must match pontoon count"};

            float totalWeight = 0.f;
            for (const auto &p : pontoons) {
                if (!detail::FiniteVec3(p.localOffset) || !detail::InRange(p.radius, 0.001, 1000.0) ||
                    !detail::InRange(p.volumeWeight, 0.0, 1000.0))
                    return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid buoyancy pontoon"};
                totalWeight += p.volumeWeight;
            }
            if (totalWeight <= 0.f)
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Buoyancy pontoon weights must sum above zero"};

            // Compute displaced volume scaled so full pontoon weight yields neutral equilibrium at fluidDensity = 1025.
            const float nominalDisplacedVolume = body.mass / 512.5f;
            Vector3     forceAccum{};
            Vector3     torqueAccum{};
            Vector3     velocityAccum{};
            float       weightedSubmersion = 0.f;
            uint32_t    submergedCount     = 0;

            for (size_t i = 0; i < pontoons.size(); ++i) {
                const auto            &p     = pontoons[i];
                const Vector3          arm   = body.rotation * p.localOffset;
                const Vector3          world = body.position + arm;
                WaterSubmersionResult  sub;
                if (const auto error = EvaluateWaterSubmersion(snapshot, {world, p.radius}, sub))
                    return error;
                if (!outPontoonForces.empty())
                    outPontoonForces[i] = BuoyancyPontoonForce{world, {}, sub.submergedRatio, sub.submerged};

                const float weightFraction = p.volumeWeight / totalWeight;
                if (!sub.submerged)
                    continue;
                ++submergedCount;
                weightedSubmersion += sub.submergedRatio * weightFraction;
                velocityAccum += sub.waterVelocity * weightFraction;

                const float   buoyantMag = settings.fluidDensity * settings.gravity * nominalDisplacedVolume * weightFraction * sub.submergedRatio;
                const Vector3 pointVel   = body.linearVelocity + body.angularVelocity.Cross(arm);
                const Vector3 relVel     = pointVel - sub.waterVelocity * settings.flowDriveScale;
                const Vector3 dragForce  = -relVel * (settings.linearDrag * body.mass * weightFraction * sub.submergedRatio);
                const Vector3 pForce     = Vector3{0.f, buoyantMag, 0.f} + dragForce;
                forceAccum += pForce;
                torqueAccum += arm.Cross(pForce);
                if (!outPontoonForces.empty())
                    outPontoonForces[i].force = pForce;
            }

            if (weightedSubmersion > 0.f)
                torqueAccum -= body.angularVelocity * (settings.angularDrag * body.mass * weightedSubmersion);

            const float maxForce = settings.maxAcceleration * body.mass;
            const float fLen     = forceAccum.Length();
            if (fLen > maxForce && fLen > 1e-6f) {
                const float scale = maxForce / fLen;
                forceAccum *= scale;
                for (auto &pf : outPontoonForces)
                    pf.force *= scale;
            }

            out.netForce             = forceAccum;
            out.netTorque            = torqueAccum;
            out.submergedRatio       = std::clamp(weightedSubmersion, 0.f, 1.f);
            out.averageWaterVelocity = weightedSubmersion > 0.f ? velocityAccum / weightedSubmersion : Vector3{};
            out.submergedPontoons    = submergedCount;
            return {};
        }
    } // namespace

    WaterStatus EvaluateBuoyancy(const WaterSnapshot              &snapshot,
                                 const WaterRigidBodyState        &body,
                                 const BuoyancySettings           &settings,
                                 std::span<const BuoyancyPontoon>  pontoons,
                                 BuoyancyForceResult              &out)
    {
        return EvaluateBuoyancyInternal(snapshot, body, settings, pontoons, out, {});
    }

    WaterStatus EvaluateBuoyancyDetailed(const WaterSnapshot              &snapshot,
                                         const WaterRigidBodyState        &body,
                                         const BuoyancySettings           &settings,
                                         std::span<const BuoyancyPontoon>  pontoons,
                                         BuoyancyForceResult              &out,
                                         std::span<BuoyancyPontoonForce>   outPontoonForces)
    {
        return EvaluateBuoyancyInternal(snapshot, body, settings, pontoons, out, outPontoonForces);
    }

    WaterStatus EvaluateWakeDisturbance(const WaterSnapshot       &snapshot,
                                        const WaterRigidBodyState &body,
                                        const BuoyancyForceResult &buoyancy,
                                        const WaterWakeSettings   &settings,
                                        double                     dtSeconds,
                                        WaterWakeEmitterState     &state,
                                        WaveDisturbance           &outDisturbance,
                                        bool                      &outEmitted)
    {
        outEmitted = false;
        if (const auto error = ValidateWaterWakeSettings(settings))
            return error;
        if (!detail::FiniteVec3(body.position) || !detail::FiniteVec3(body.linearVelocity) || !std::isfinite(dtSeconds) || dtSeconds < 0.0)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid wake disturbance evaluation input"};

        state.cooldownSeconds = std::max(0.0, state.cooldownSeconds - dtSeconds);
        if (!settings.enabled || buoyancy.submergedPontoons == 0 || buoyancy.submergedRatio <= 0.f) {
            state.wasSubmerged = false;
            return {};
        }

        const Vector2 relXZ{
            body.linearVelocity.x - buoyancy.averageWaterVelocity.x,
            body.linearVelocity.z - buoyancy.averageWaterVelocity.z,
        };
        const float horizSpeed  = relXZ.Length();
        const float splashSpeed = std::max(0.f, -body.linearVelocity.y);
        const bool  splashEntry = !state.wasSubmerged && splashSpeed >= settings.minRelativeSpeed;
        const bool  movingWake  = state.cooldownSeconds <= 0.0 && horizSpeed >= settings.minRelativeSpeed;
        state.wasSubmerged      = true;
        if (!splashEntry && !movingWake)
            return {};

        const float triggerSpeed = splashEntry ? std::max(splashSpeed, horizSpeed) : horizSpeed;
        const float amp          = std::clamp(triggerSpeed * settings.amplitudeScale * std::max(0.25f, buoyancy.submergedRatio),
                                              0.005f, settings.maxAmplitude);

        WaveDisturbance disturbance;
        disturbance.originXZ              = {body.position.x, body.position.z};
        disturbance.directionXZ           = horizSpeed > 1e-4f ? Vector2{relXZ.x / horizSpeed, relXZ.y / horizSpeed} : Vector2{0.f, 0.f};
        disturbance.amplitude             = amp;
        disturbance.radius                = settings.baseRadius;
        disturbance.dispersionSpeed       = settings.dispersionSpeed;
        disturbance.lifetimeSeconds       = settings.lifetimeSeconds;
        disturbance.spawnWavePhaseSeconds = snapshot.wavePhaseSeconds;
        if (const auto error = ValidateWaveDisturbance(disturbance))
            return error;

        state.cooldownSeconds = settings.emitIntervalSeconds;
        ++state.emittedCount;
        outDisturbance = disturbance;
        outEmitted     = true;
        return {};
    }
} // namespace sky::water
