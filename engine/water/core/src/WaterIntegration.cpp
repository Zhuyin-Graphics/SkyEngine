//
// Created on 2026/12/17.
//

#include <water/WaterIntegration.h>

#include "WaterValidation.h"
#include <algorithm>
#include <cmath>

namespace sky::water {
    WaterStatus EvaluateSwimming(const WaterSnapshot       &snapshot,
                                 const SwimmingSampleInput &input,
                                 const SwimmingSettings    &settings,
                                 SwimmingEvaluation        &out)
    {
        if (!detail::FiniteVec3(input.feetPosition) || !detail::FiniteVec3(input.chestPosition) || !detail::FiniteVec3(input.headPosition) ||
            !detail::InRange(settings.wadingDepth, 0.01, 10.0) ||
            !detail::InRange(settings.swimDepth, settings.wadingDepth, 10.0) ||
            !detail::InRange(settings.diveSubmersion, 0.01, 1.0) ||
            !detail::InRange(settings.waterDrag, 0.0, 100.0) ||
            !detail::InRange(settings.buoyancyAssist, 0.0, 10.0)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid swimming query or settings"};
        }

        WaterSurfaceSample sample;
        if (const auto error = snapshot.SampleSurface(input.chestPosition, sample))
            return error;

        if (!sample.insideWaterBody) {
            out = {};
            return {};
        }

        const float bodyHeight     = std::max(0.25f, input.headPosition.y - input.feetPosition.y);
        const float immersionDepth = std::max(0.f, sample.surfaceHeight - input.feetPosition.y);
        const float submergedRatio = std::clamp(immersionDepth / bodyHeight, 0.f, 1.f);

        SwimmingPhase phase = SwimmingPhase::OUT_OF_WATER;
        if (submergedRatio >= settings.diveSubmersion)
            phase = SwimmingPhase::DIVING;
        else if (immersionDepth >= settings.swimDepth)
            phase = SwimmingPhase::SURFACE_SWIMMING;
        else if (immersionDepth >= settings.wadingDepth)
            phase = SwimmingPhase::WADING;

        out.phase          = phase;
        out.immersionDepth = immersionDepth;
        out.submergedRatio = submergedRatio;
        out.targetSurfaceY = sample.surfaceHeight;
        out.flowVelocity   = sample.velocity;
        out.effectiveDrag  = phase == SwimmingPhase::OUT_OF_WATER ? 0.f : settings.waterDrag * submergedRatio;
        return {};
    }

    WaterStatus EvaluateSurfaceDrifters(const WaterSnapshot                  &snapshot,
                                        std::span<const SurfaceDrifterInput>  inputs,
                                        std::span<SurfaceDrifterState>        outputs)
    {
        if (inputs.size() != outputs.size())
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Surface drifter batch requires matching input and output sizes"};

        std::vector<SurfaceDrifterState> staging(inputs.size());
        for (size_t i = 0; i < inputs.size(); ++i) {
            const auto &in = inputs[i];
            if (!detail::FiniteVec3(in.position) || !std::isfinite(in.driftScale) || in.driftScale < 0.f ||
                !std::isfinite(in.normalBlend) || in.normalBlend < 0.f || in.normalBlend > 1.f) {
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid surface drifter input"};
            }
            WaterSurfaceSample sample;
            if (const auto error = snapshot.SampleSurface(in.position, sample))
                return error;

            auto &dst = staging[i];
            dst.onWater = sample.insideWaterBody && in.position.y <= sample.surfaceHeight + 2.f;
            if (dst.onWater) {
                dst.snappedPosition   = {in.position.x, sample.surfaceHeight, in.position.z};
                Vector3     blended   = Vector3{0.f, 1.f, 0.f} * (1.f - in.normalBlend) + sample.normal * in.normalBlend;
                const float lenSq     = blended.Dot(blended);
                if (!std::isfinite(lenSq) || lenSq <= 1e-8f)
                    blended = {0.f, 1.f, 0.f};
                else
                    blended.Normalize();
                dst.surfaceNormal     = blended;
                dst.advectionVelocity = sample.velocity * in.driftScale;
                dst.foamWeight        = sample.foamFactor;
            } else {
                dst.snappedPosition   = in.position;
                dst.surfaceNormal     = {0.f, 1.f, 0.f};
                dst.advectionVelocity = {};
                dst.foamWeight        = 0.f;
            }
        }

        std::copy(staging.begin(), staging.end(), outputs.begin());
        return {};
    }
} // namespace sky::water
