//
// Created on 2026/12/17.
//

#pragma once

#include <core/math/Quaternion.h>
#include <cstdint>
#include <span>
#include <water/WaterCommon.h>
#include <water/WaterSnapshot.h>

namespace sky::water {
    struct WaterSubmersionQuery {
        Vector3 center{};
        float   radius = 0.5f;
    };

    struct WaterSubmersionResult {
        float   surfaceHeight  = 0.f;
        float   immersionDepth = 0.f;
        float   submergedRatio = 0.f;
        Vector3 surfaceNormal{0.f, 1.f, 0.f};
        Vector3 waterVelocity{};
        bool    submerged      = false;
    };

    struct BuoyancyPontoon {
        Vector3 localOffset{};
        float   radius       = 0.35f;
        float   volumeWeight = 1.f;
    };

    struct BuoyancySettings {
        float fluidDensity    = 1025.f;
        float gravity         = 9.81f;
        float linearDrag      = 2.5f;
        float angularDrag     = 1.2f;
        float flowDriveScale  = 1.f;
        float maxAcceleration = 200.f;
    };

    struct WaterRigidBodyState {
        Vector3    position{};
        Quaternion rotation;
        Vector3    linearVelocity{};
        Vector3    angularVelocity{};
        float      mass = 100.f;
    };

    struct BuoyancyForceResult {
        Vector3  netForce{};
        Vector3  netTorque{};
        float    submergedRatio = 0.f;
        Vector3  averageWaterVelocity{};
        uint32_t submergedPontoons = 0;
    };

    WaterStatus ValidateBuoyancySettings(const BuoyancySettings &value);
    WaterStatus EvaluateWaterSubmersion(const WaterSnapshot &snapshot, const WaterSubmersionQuery &query, WaterSubmersionResult &out);
    WaterStatus EvaluateBuoyancy(const WaterSnapshot              &snapshot,
                                 const WaterRigidBodyState        &body,
                                 const BuoyancySettings           &settings,
                                 std::span<const BuoyancyPontoon>  pontoons,
                                 BuoyancyForceResult              &out);
} // namespace sky::water
