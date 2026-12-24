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
        if (!detail::InRange(value.minRelativeSpeed, 0.0f, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(value.emitIntervalSeconds, 0.01f, 60.0f) ||
            !detail::InRange(value.amplitudeScale, 0.0f, 10.0f) ||
            !detail::InRange(value.maxAmplitude, 0.005f, WaterStateLimits::MAX_WAVE_AMPLITUDE) ||
            !detail::InRange(value.baseRadius, 0.05f, WaterStateLimits::MAX_PARTICLE_RADIUS) ||
            !detail::InRange(value.dispersionSpeed, 0.05f, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(value.lifetimeSeconds, 0.05f, WaterStateLimits::MAX_PARTICLE_LIFETIME)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid water wake settings"};
        }
        return {};
    }

    WaterStatus EvaluateWaterSubmersion(const WaterSnapshot &snapshot, const WaterSubmersionQuery &query, WaterSubmersionResult &out)
    {
        if (!detail::FiniteVec3(query.center) || !detail::InRange(query.radius, 0.001f, 10000.0f))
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
                !detail::InRange(body.mass, 0.001f, 1e9f)) {
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid rigid body state for buoyancy evaluation"};
            }
            if (!std::isfinite(body.rotation.x) || !std::isfinite(body.rotation.y) ||
                !std::isfinite(body.rotation.z) || !std::isfinite(body.rotation.w)) {
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid rigid body rotation for buoyancy evaluation"};
            }
            const float rotNormSq = body.rotation.Dot(body.rotation);
            if (!std::isfinite(rotNormSq) || std::abs(rotNormSq - 1.f) > 1e-2f) {
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Rigid body rotation must be unit-length"};
            }
            if (pontoons.empty())
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Buoyancy evaluation requires at least one pontoon"};
            if (!outPontoonForces.empty() && outPontoonForces.size() != pontoons.size())
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Pontoon force output size must match pontoon count"};

            double totalWeight = 0.0;
            for (const auto &p : pontoons) {
                if (!detail::FiniteVec3(p.localOffset) || !detail::InRange(p.radius, 0.001f, 1000.0f) ||
                    !detail::InRange(p.volumeWeight, 0.0f, 1000.0f))
                    return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid buoyancy pontoon"};
                totalWeight += static_cast<double>(p.volumeWeight);
            }
            if (totalWeight <= 0.0)
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Buoyancy pontoon weights must sum above zero"};

            struct Double3 {
                double x = 0.0;
                double y = 0.0;
                double z = 0.0;
            };
            const auto add3 = [](Double3 a, Double3 b) noexcept -> Double3 { return {a.x + b.x, a.y + b.y, a.z + b.z}; };
            const auto cross3 = [](Double3 a, Double3 b) noexcept -> Double3 {
                return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
            };
            const auto scale3 = [](Double3 a, double s) noexcept -> Double3 { return {a.x * s, a.y * s, a.z * s}; };
            const auto finite3 = [](Double3 a) noexcept -> bool {
                return std::isfinite(a.x) && std::isfinite(a.y) && std::isfinite(a.z);
            };
            const auto toVec3 = [](Double3 a) noexcept -> Vector3 {
                return {static_cast<float>(a.x), static_cast<float>(a.y), static_cast<float>(a.z)};
            };

            std::vector<BuoyancyPontoonForce> stagedPontoons;
            if (!outPontoonForces.empty())
                stagedPontoons.resize(pontoons.size());
            std::vector<Double3> stagedForces(pontoons.size());

            // Compute displaced volume scaled so full pontoon weight yields neutral equilibrium at fluidDensity = 1025.
            const double nominalDisplacedVolume = static_cast<double>(body.mass) / 512.5;
            Double3      forceAccum{};
            Double3      forceTorqueAccum{};
            Double3      velocityAccum{};
            double       weightedSubmersion = 0.0;
            uint32_t     submergedCount     = 0;

            const Double3 linVel{body.linearVelocity.x, body.linearVelocity.y, body.linearVelocity.z};
            const Double3 angVel{body.angularVelocity.x, body.angularVelocity.y, body.angularVelocity.z};

            for (size_t i = 0; i < pontoons.size(); ++i) {
                const auto   &p     = pontoons[i];
                const Vector3 arm   = body.rotation * p.localOffset;
                const Vector3 world = body.position + arm;
                if (!detail::FiniteVec3(arm) || !detail::FiniteVec3(world))
                    return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Buoyancy pontoon world position overflowed"};

                WaterSubmersionResult sub;
                if (const auto error = EvaluateWaterSubmersion(snapshot, {world, p.radius}, sub))
                    return error;
                if (!outPontoonForces.empty())
                    stagedPontoons[i] = BuoyancyPontoonForce{world, {}, sub.submergedRatio, sub.submerged};

                const double weightFraction = static_cast<double>(p.volumeWeight) / totalWeight;
                if (!sub.submerged)
                    continue;
                ++submergedCount;
                const double subRatio = static_cast<double>(sub.submergedRatio);
                weightedSubmersion += subRatio * weightFraction;
                velocityAccum = add3(velocityAccum, {static_cast<double>(sub.waterVelocity.x) * weightFraction,
                                                     static_cast<double>(sub.waterVelocity.y) * weightFraction,
                                                     static_cast<double>(sub.waterVelocity.z) * weightFraction});

                const double  buoyantMag = static_cast<double>(settings.fluidDensity) * static_cast<double>(settings.gravity) *
                                           nominalDisplacedVolume * weightFraction * subRatio;
                const Double3 armD{arm.x, arm.y, arm.z};
                const Double3 pointVel   = add3(linVel, cross3(angVel, armD));
                const double  flowScale  = static_cast<double>(settings.flowDriveScale);
                const Double3 relVel{pointVel.x - static_cast<double>(sub.waterVelocity.x) * flowScale,
                                     pointVel.y - static_cast<double>(sub.waterVelocity.y) * flowScale,
                                     pointVel.z - static_cast<double>(sub.waterVelocity.z) * flowScale};
                const double  dragCoeff  = static_cast<double>(settings.linearDrag) * static_cast<double>(body.mass) *
                                           weightFraction * subRatio;
                const Double3 dragForce  = scale3(relVel, -dragCoeff);
                const Double3 pForce{dragForce.x, buoyantMag + dragForce.y, dragForce.z};
                if (!finite3(pForce))
                    return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Buoyancy pontoon force overflowed"};

                forceAccum       = add3(forceAccum, pForce);
                forceTorqueAccum = add3(forceTorqueAccum, cross3(armD, pForce));
                stagedForces[i]  = pForce;
            }

            if (!finite3(forceAccum) || !finite3(forceTorqueAccum))
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Buoyancy force or torque overflowed"};

            const double maxForce = static_cast<double>(settings.maxAcceleration) * static_cast<double>(body.mass);
            const double fLenSq   = forceAccum.x * forceAccum.x + forceAccum.y * forceAccum.y + forceAccum.z * forceAccum.z;
            const double fLen     = std::sqrt(fLenSq);
            if (std::isfinite(fLen) && fLen > maxForce && fLen > 1e-6) {
                const double scale = maxForce / fLen;
                forceAccum         = scale3(forceAccum, scale);
                forceTorqueAccum   = scale3(forceTorqueAccum, scale);
                for (auto &sf : stagedForces)
                    sf = scale3(sf, scale);
            }

            Double3 netTorque = forceTorqueAccum;
            if (weightedSubmersion > 0.0) {
                const double angCoeff = static_cast<double>(settings.angularDrag) * static_cast<double>(body.mass) * weightedSubmersion;
                netTorque             = add3(netTorque, scale3(angVel, -angCoeff));
            }

            const Vector3 finalForce  = toVec3(forceAccum);
            const Vector3 finalTorque = toVec3(netTorque);
            const Vector3 finalAvgVel = weightedSubmersion > 0.0 ? toVec3(scale3(velocityAccum, 1.0 / weightedSubmersion)) : Vector3{};
            if (!detail::FiniteVec3(finalForce) || !detail::FiniteVec3(finalTorque) || !detail::FiniteVec3(finalAvgVel))
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Buoyancy result overflowed float range"};

            if (!outPontoonForces.empty()) {
                for (size_t i = 0; i < stagedPontoons.size(); ++i) {
                    const Vector3 pf = toVec3(stagedForces[i]);
                    if (!detail::FiniteVec3(pf))
                        return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Buoyancy pontoon force overflowed float range"};
                    stagedPontoons[i].force = pf;
                }
                std::copy(stagedPontoons.begin(), stagedPontoons.end(), outPontoonForces.begin());
            }

            out.netForce             = finalForce;
            out.netTorque            = finalTorque;
            out.submergedRatio       = std::clamp(static_cast<float>(weightedSubmersion), 0.f, 1.f);
            out.averageWaterVelocity = finalAvgVel;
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
