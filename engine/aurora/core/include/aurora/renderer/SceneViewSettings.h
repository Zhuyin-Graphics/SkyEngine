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

    std::optional<RendererError> ValidateSceneExposure(const SceneViewSettings &settings);
    float                        SceneExposureLog2(const SceneViewSettings &settings);
} // namespace sky::aurora
