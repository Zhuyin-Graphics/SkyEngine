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

    WaterStatus EvaluateWaterSubmersion(const WaterSnapshot &snapshot, const WaterSubmersionQuery &query, WaterSubmersionResult &out)
    {
        if (!detail::FiniteVec3(query.center) || !detail::InRange(query.radius, 0.001, 10000.0))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid water submersion query"};
        WaterSurfaceSample sample;
        if (const auto error = snapshot.SampleSurface(query.center, sample))
            return error;

        const float bottomY        = query.center.y - query.radius;
        const float immersionDepth = std::max(0.f, sample.surfaceHeight - bottomY);
        const float ratio          = std::clamp(immersionDepth / (2.f * query.radius), 0.f, 1.f);
        out.surfaceHeight          = sample.surfaceHeight;
        out.immersionDepth         = immersionDepth;
        out.submergedRatio         = ratio;
        out.surfaceNormal          = sample.normal;
        out.waterVelocity          = sample.velocity;
        out.submerged              = sample.insideWaterBody && ratio > 0.f;
        return {};
    }

    WaterStatus EvaluateBuoyancy(const WaterSnapshot              &snapshot,
                                 const WaterRigidBodyState        &body,
                                 const BuoyancySettings           &settings,
                                 std::span<const BuoyancyPontoon>  pontoons,
                                 BuoyancyForceResult              &out)
    {
        if (const auto error = ValidateBuoyancySettings(settings))
            return error;
        if (!detail::FiniteVec3(body.position) || !detail::FiniteVec3(body.linearVelocity) || !detail::FiniteVec3(body.angularVelocity) ||
            !detail::InRange(body.mass, 0.001, 1e9)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid rigid body state for buoyancy evaluation"};
        }
        if (pontoons.empty())
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Buoyancy evaluation requires at least one pontoon"};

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

        for (const auto &p : pontoons) {
            const Vector3          arm   = body.rotation * p.localOffset;
            const Vector3          world = body.position + arm;
            WaterSubmersionResult  sub;
            if (const auto error = EvaluateWaterSubmersion(snapshot, {world, p.radius}, sub))
                return error;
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
        }

        if (weightedSubmersion > 0.f)
            torqueAccum -= body.angularVelocity * (settings.angularDrag * body.mass * weightedSubmersion);

        const float maxForce = settings.maxAcceleration * body.mass;
        const float fLen     = forceAccum.Length();
        if (fLen > maxForce && fLen > 1e-6f)
            forceAccum *= (maxForce / fLen);

        out.netForce             = forceAccum;
        out.netTorque            = torqueAccum;
        out.submergedRatio       = std::clamp(weightedSubmersion, 0.f, 1.f);
        out.averageWaterVelocity = weightedSubmersion > 0.f ? velocityAccum / weightedSubmersion : Vector3{};
        out.submergedPontoons    = submergedCount;
        return {};
    }
} // namespace sky::water
