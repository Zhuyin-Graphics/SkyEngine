//
// Created on 2026/12/23.
//

#pragma once

#include <core/math/Vector3.h>
#include <framework/asset/AssetRef.h>
#include <weather/WeatherSnapshot.h>

#include <cstdint>
#include <string_view>

namespace sky::weather {

    inline constexpr std::string_view kWeatherVolumeComponentName = "WeatherVolumeComponent";

    struct WeatherVolumeSettings {
        bool                            enabled       = true;
        WeatherVolumeShape              shape         = WeatherVolumeShape::BOX;
        Vector3                         halfExtents   = {10.f, 10.f, 10.f};
        float                           radius        = 10.f;
        float                           blendDistance = 2.f;
        int32_t                         priority      = 0;
        float                           weight        = 1.f;
        TaggedAssetRef<"WeatherPreset"> presetAsset;
        WeatherState                    state;
    };

    WeatherStatus ValidateWeatherVolumeSettings(const WeatherVolumeSettings &settings);

} // namespace sky::weather
