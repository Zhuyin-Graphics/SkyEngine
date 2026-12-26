#include <aurora/renderer/ScenePostProcessSettings.h>
#include <cmath>

namespace sky::aurora {
    std::optional<RendererError> ValidateScenePostProcessSettings(const ScenePostProcessSettings &s)
    {
        const auto invalid = [](const char *msg) { return RendererError{RendererErrorCode::INVALID_ARGUMENT, msg}; };
        if (!std::isfinite(s.gtao.radius) || s.gtao.radius <= 0.f || !std::isfinite(s.gtao.intensity) || s.gtao.intensity < 0.f ||
            !std::isfinite(s.gtao.falloff) || s.gtao.falloff <= 0.f || s.gtao.directions == 0 || s.gtao.directions > 8 || s.gtao.steps == 0 ||
            s.gtao.steps > 8 || !std::isfinite(s.gtao.maxScreenRadius) || s.gtao.maxScreenRadius < 4.f) {
            return invalid("Invalid GTAO post-process settings");
        }
        if (!std::isfinite(s.ssr.maxDistance) || s.ssr.maxDistance <= 0.f || !std::isfinite(s.ssr.thickness) || s.ssr.thickness <= 0.f ||
            !std::isfinite(s.ssr.intensity) || s.ssr.intensity < 0.f || s.ssr.intensity > 1.f || !std::isfinite(s.ssr.roughnessCutoff) ||
            s.ssr.roughnessCutoff < 0.f || s.ssr.roughnessCutoff > 1.f || s.ssr.maxSteps < 4 || s.ssr.maxSteps > 64) {
            return invalid("Invalid SSR post-process settings");
        }
        return {};
    }
} // namespace sky::aurora
