#pragma once

#include <aurora/renderer/RendererTypes.h>
#include <aurora/renderer/SceneBloom.h>
#include <aurora/renderer/SceneGi.h>
#include <aurora/renderer/SceneTsaa.h>
#include <core/math/Vector3.h>
#include <cstdint>
#include <optional>

namespace sky::aurora {
    struct SceneViewSettings {
        uint32_t           hdr                          = 0;
        float              exposure                     = 0;
        float              environmentIntensity         = 1;
        RenderExposureMode exposureMode                 = RenderExposureMode::RELATIVE_STOPS;
        uint32_t           referenceMedium              = 0;
        float              lensTransmittance            = 0.65f;
        RenderToneMapMode  toneMap                      = RenderToneMapMode::REINHARD;
        uint32_t           atmosphereMultipleScattering = 1;
        uint32_t           cloudMultipleScattering      = 1;
        Vector3            groundAlbedo{};
        uint32_t           environmentEnabled = 1;
        SceneGiSettings    gi;
        SceneTsaaSettings  tsaa;
        SceneBloomSettings bloom;
    };

    inline constexpr float SCENE_PRE_EXPOSURE_MIN_LOG2 = -12.f;
    inline constexpr float SCENE_PRE_EXPOSURE_MAX_LOG2 = 12.f;

    struct SceneFrameExposure {
        float preExposure          = 1.f;
        float invPreExposure       = 1.f;
        float preExposureLog2      = 0.f;
        float residualExposureLog2 = 0.f;
        float totalExposureLog2    = 0.f;
    };

    std::optional<RendererError> ValidateSceneExposure(const SceneViewSettings &settings);
    float                        SceneExposureLog2(const SceneViewSettings &settings);
    SceneFrameExposure           ComputeSceneFrameExposure(const SceneViewSettings &settings, bool hdr) noexcept;
} // namespace sky::aurora
