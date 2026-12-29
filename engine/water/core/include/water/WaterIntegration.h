//
// Created on 2026/12/17.
//

#pragma once

#include <cstdint>
#include <span>
#include <water/WaterCommon.h>
#include <water/WaterSnapshot.h>

namespace sky::water {
    enum class SwimmingPhase : uint32_t {
        OUT_OF_WATER,
        WADING,
        SURFACE_SWIMMING,
        DIVING,
        END
    };

    struct SwimmingSettings {
        float wadingDepth    = 0.35f;
        float swimDepth      = 1.15f;
        float diveSubmersion = 0.92f;
        float waterDrag      = 2.2f;
        float buoyancyAssist = 1.f;
    };

    struct SwimmingSampleInput {
        Vector3 feetPosition{};
        Vector3 chestPosition{};
        Vector3 headPosition{};
    };

    struct SwimmingEvaluation {
        SwimmingPhase phase          = SwimmingPhase::OUT_OF_WATER;
        float         immersionDepth = 0.f;
        float         submergedRatio = 0.f;
        float         targetSurfaceY = 0.f;
        Vector3       flowVelocity{};
        float         effectiveDrag  = 0.f;
    };

    struct SurfaceDrifterInput {
        Vector3 position{};
        float   driftScale  = 1.f;
        float   normalBlend = 1.f;
    };

    struct SurfaceDrifterState {
        Vector3 snappedPosition{};
        Vector3 surfaceNormal{0.f, 1.f, 0.f};
        Vector3 advectionVelocity{};
        float   foamWeight = 0.f;
        bool    onWater    = false;
    };

    WaterStatus EvaluateSwimming(const WaterSnapshot       &snapshot,
                                 const SwimmingSampleInput &input,
                                 const SwimmingSettings    &settings,
                                 SwimmingEvaluation        &out);
    WaterStatus EvaluateSurfaceDrifters(const WaterSnapshot                  &snapshot,
                                        std::span<const SurfaceDrifterInput>  inputs,
                                        std::span<SurfaceDrifterState>        outputs);
} // namespace sky::water
