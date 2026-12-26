#pragma once

#include <aurora/renderer/RendererTypes.h>
#include <cstdint>
#include <optional>

namespace sky::aurora {

    struct SceneGtaoSettings {
        bool     enabled         = false;
        float    radius          = 1.5f;
        float    intensity       = 1.0f;
        float    falloff         = 1.0f;
        uint32_t directions      = 4;
        uint32_t steps           = 4;
        float    maxScreenRadius = 32.f;
    };

    struct SceneSsrSettings {
        bool     enabled         = false;
        float    maxDistance     = 80.f;
        float    thickness       = 0.35f;
        float    intensity       = 0.85f;
        float    roughnessCutoff = 0.65f;
        uint32_t maxSteps        = 32;
    };

    struct ScenePostProcessSettings {
        SceneGtaoSettings gtao;
        SceneSsrSettings  ssr;

        bool AnyEnabled() const noexcept
        {
            return gtao.enabled || ssr.enabled;
        }
    };

    std::optional<RendererError> ValidateScenePostProcessSettings(const ScenePostProcessSettings &settings);

} // namespace sky::aurora
