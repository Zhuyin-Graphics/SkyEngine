//
// Created on 2026/12/17.
//

#include <water/WaterCommon.h>

#include "WaterValidation.h"

namespace sky::water {
    WaterStatus ValidateWaterGlobalState(const WaterGlobalState &value)
    {
        if (!detail::FiniteVec3(value.wind) ||
            !detail::InRange(value.wind.x, -WaterStateLimits::MAX_SPEED, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(value.wind.y, -WaterStateLimits::MAX_SPEED, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(value.wind.z, -WaterStateLimits::MAX_SPEED, WaterStateLimits::MAX_SPEED) ||
            !detail::FiniteVec2(value.ambientCurrent) ||
            !detail::InRange(value.ambientCurrent.x, -WaterStateLimits::MAX_SPEED, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(value.ambientCurrent.y, -WaterStateLimits::MAX_SPEED, WaterStateLimits::MAX_SPEED) ||
            !detail::InRange(value.waterLevelOffset, -WaterStateLimits::MAX_ELEVATION, WaterStateLimits::MAX_ELEVATION) ||
            !detail::InRange(value.foamScale, 0.0, 10.0)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaterGlobalState values"};
        }
        return {};
    }

    WaterStatus ValidateWaterWaveSync(const WaterWaveSyncState &value)
    {
        if (!detail::InRange(value.serverWaveSeconds, 0.0, 1.e12) ||
            !detail::InRange(value.phaseOffsetSeconds, -1.e12, 1.e12)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "WaterWaveSyncState values must be finite and within range"};
        }
        return {};
    }
} // namespace sky::water
