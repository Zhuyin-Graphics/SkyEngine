//
// Created on 2026/12/17.
//

#include <water/WaterTypes.h>

#include "WaterValidation.h"
#include <algorithm>
#include <cmath>

namespace sky::water {
    namespace {
        float Lerp(float a, float b, float w)
        {
            return std::lerp(a, b, w);
        }

        Vector3 LerpVec3(const Vector3 &a, const Vector3 &b, float w)
        {
            return {Lerp(a.x, b.x, w), Lerp(a.y, b.y, w), Lerp(a.z, b.z, w)};
        }

        Vector2 LerpVec2(const Vector2 &a, const Vector2 &b, float w)
        {
            return {Lerp(a.x, b.x, w), Lerp(a.y, b.y, w)};
        }
    } // namespace

    WaterStatus ValidateWaterConfig(const WaterConfig &value)
    {
        if (const auto error = ValidateWaterGlobalState(value.initial))
            return error;
        if (const auto error = ValidateOceanBodyParams(value.defaultOcean))
            return error;
        if (const auto error = ValidateGerstnerWaveConfig(value.defaultGerstner))
            return error;
        if (!detail::InRange(value.stepSeconds, WaterLimits::MIN_STEP_SECONDS, WaterLimits::MAX_STEP_SECONDS) ||
            !detail::InRange(value.timeScale, 0.0, WaterLimits::MAX_TIME_SCALE) ||
            value.maxSteps == 0 || value.maxSteps > WaterLimits::MAX_STEPS ||
            value.commandCapacity == 0 || value.commandCapacity > WaterLimits::MAX_COMMAND_CAPACITY) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Water step, scale or capacity is outside its supported range"};
        }
        return {};
    }

    WaterStatus ValidateWaterCheckpoint(const WaterCheckpoint &value)
    {
        if (const auto error = ValidateWaterConfig(value.config))
            return error;
        if (const auto error = ValidateWaterGlobalState(value.source))
            return error;
        if (const auto error = ValidateWaterGlobalState(value.target))
            return error;
        if (const auto error = ValidateWaterWaveSync(value.sync))
            return error;
        if (!detail::InRange(value.simulationSeconds, 0.0, WaterLimits::MAX_SIMULATION_SECONDS) ||
            !detail::InRange(value.syncAnchorSeconds, 0.0, WaterLimits::MAX_SIMULATION_SECONDS) ||
            !detail::InRange(value.transitionStart, 0.0, WaterLimits::MAX_SIMULATION_SECONDS) ||
            !detail::InRange(value.transitionDuration, 0.0, WaterLimits::MAX_TRANSITION_SECONDS) ||
            !detail::InRange(value.timeDebt, 0.0, WaterLimits::MAX_SIMULATION_SECONDS - value.simulationSeconds) ||
            !detail::InRange(value.timeScale, 0.0, WaterLimits::MAX_TIME_SCALE) ||
            value.tick > WaterLimits::MAX_TICK ||
            value.nextCommandId == 0 || value.nextCommandId > WaterLimits::MAX_COMMAND_ID) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Water checkpoint has invalid time or counters"};
        }
        return {};
    }

    WaterGlobalState EvaluateWater(const WaterCheckpoint &value)
    {
        if (value.transitionDuration == 0.0)
            return value.target;
        const double t = std::clamp((value.simulationSeconds - value.transitionStart) / value.transitionDuration, 0.0, 1.0);
        if (t <= 0.0)
            return value.source;
        if (t >= 1.0)
            return value.target;

        const float weight = static_cast<float>(t * t * (3.0 - 2.0 * t));
        const auto &a      = value.source;
        const auto &b      = value.target;
        return {
            LerpVec3(a.wind, b.wind, weight),
            LerpVec2(a.ambientCurrent, b.ambientCurrent, weight),
            Lerp(a.waterLevelOffset, b.waterLevelOffset, weight),
            Lerp(a.foamScale, b.foamScale, weight),
        };
    }

    double ComputeWavePhaseSeconds(const WaterCheckpoint &value)
    {
        if (!value.sync.synchronized)
            return value.simulationSeconds;
        return std::max(0.0, value.sync.serverWaveSeconds + value.sync.phaseOffsetSeconds +
                                 (value.simulationSeconds - value.syncAnchorSeconds));
    }
} // namespace sky::water
