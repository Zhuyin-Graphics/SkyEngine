#include <algorithm>
#include <aurora/renderer/SceneViewSettings.h>
#include <cmath>

namespace sky::aurora {
    std::optional<RendererError> ValidateSceneExposure(const SceneViewSettings &settings)
    {
        if (const auto error = ValidateSceneTsaa(settings.tsaa))
            return error;
        if (settings.tsaa.mode != SceneTsaaMode::NONE && !settings.hdr)
            return RendererError{RendererErrorCode::UNSUPPORTED, "TSAA requires HDR scene rendering"};
        if (const auto error = ValidateSceneBloom(settings.bloom))
            return error;
        if (settings.bloom.enabled && !settings.hdr)
            return RendererError{RendererErrorCode::UNSUPPORTED, "Bloom requires HDR scene rendering"};
        if (settings.environmentEnabled > 1)
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Scene environment lighting flag must be zero or one"};
        if (settings.referenceMedium > 1)
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Scene reference medium flag must be zero or one"};
        if (settings.atmosphereMultipleScattering > 1)
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Scene atmosphere multiple scattering flag must be zero or one"};
        if (settings.cloudMultipleScattering > 1)
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Scene cloud multiple scattering flag must be zero or one"};
        for (uint32_t channel = 0; channel < 3; ++channel)
            if (!std::isfinite(settings.groundAlbedo[channel]) || settings.groundAlbedo[channel] < 0.f || settings.groundAlbedo[channel] > 1.f)
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Scene ground albedo must be finite and between zero and one"};
        const float maximum = settings.exposureMode == RenderExposureMode::EV100 ? 32.f : 16.f;
        if (settings.hdr > 1 || settings.exposureMode >= RenderExposureMode::END || !std::isfinite(settings.exposure) || settings.exposure < -16.f ||
            settings.exposure > maximum || (settings.exposureMode == RenderExposureMode::EV100 && !settings.hdr) ||
            !std::isfinite(settings.lensTransmittance) || settings.lensTransmittance < 0.01f || settings.lensTransmittance > 1.f ||
            settings.toneMap >= RenderToneMapMode::END || (settings.toneMap != RenderToneMapMode::REINHARD && !settings.hdr))
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Invalid scene exposure mode, range or HDR state"};
        return {};
    }

    float SceneExposureLog2(const SceneViewSettings &settings)
    {
        return settings.exposureMode == RenderExposureMode::EV100
                   ? std::log2(PHYSICAL_LUMINANCE_SCALE * settings.lensTransmittance / 0.78f) - settings.exposure
                   : settings.exposure;
    }

    SceneFrameExposure ComputeSceneFrameExposure(const SceneViewSettings &settings, bool hdr) noexcept
    {
        if (!hdr) {
            return {};
        }
        const float totalExposureLog2 = SceneExposureLog2(settings);
        if (!std::isfinite(totalExposureLog2)) {
            return {};
        }
        const float preExposureLog2      = std::clamp(totalExposureLog2, SCENE_PRE_EXPOSURE_MIN_LOG2, SCENE_PRE_EXPOSURE_MAX_LOG2);
        const float preExposure          = std::exp2(preExposureLog2);
        const float invPreExposure       = std::exp2(-preExposureLog2);
        const float residualExposureLog2 = totalExposureLog2 - preExposureLog2;
        return SceneFrameExposure{
            .preExposure          = preExposure,
            .invPreExposure       = invPreExposure,
            .preExposureLog2      = preExposureLog2,
            .residualExposureLog2 = residualExposureLog2,
            .totalExposureLog2    = totalExposureLog2,
        };
    }
} // namespace sky::aurora
