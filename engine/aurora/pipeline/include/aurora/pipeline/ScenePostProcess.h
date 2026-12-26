//
// Created on 2026/12/15.
//

#pragma once

#include <aurora/pipeline/SceneOcclusionCuller.h>
#include <aurora/renderer/RenderCommands.h>
#include <core/math/Matrix4.h>
#include <core/math/Vector3.h>
#include <cstdint>
#include <optional>
#include <span>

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

    struct SceneGodRaysSettings {
        bool     enabled       = false;
        float    intensity     = 0.85f;
        float    density       = 0.030f;
        float    anisotropy    = 0.76f;
        float    maxDistance   = 56.f;
        float    heightFalloff = 0.12f;
        float    baseHeight    = 0.f;
        uint32_t steps         = 32;
        Vector3  tint          = {1.0f, 0.96f, 0.85f};
    };

    struct SceneColorGradingSettings {
        bool    enabled          = false;
        float   contrast         = 1.0f;
        float   saturation       = 1.0f;
        float   vibrance         = 0.0f;
        float   temperature      = 0.0f;
        float   tint             = 0.0f;
        Vector3 shadowTint       = {1.0f, 1.0f, 1.0f};
        Vector3 midtoneTint      = {1.0f, 1.0f, 1.0f};
        Vector3 highlightTint    = {1.0f, 1.0f, 1.0f};
        float   shadowBalance    = 0.0f;
        float   vignette         = 0.0f;
        float   vignetteSoftness = 0.65f;
    };

    struct ScenePostProcessSettings {
        SceneGtaoSettings         gtao;
        SceneSsrSettings          ssr;
        SceneGodRaysSettings      godRays;
        SceneColorGradingSettings colorGrading;

        bool AnyEnabled() const noexcept
        {
            return gtao.enabled || ssr.enabled || godRays.enabled || colorGrading.enabled;
        }

        bool RequiresSceneDepth() const noexcept
        {
            return gtao.enabled || ssr.enabled || godRays.enabled;
        }
    };

    std::optional<RendererError> ValidateScenePostProcessSettings(const ScenePostProcessSettings &settings);

    // Owned per-output post-process settings extension (GTAO, Hi-Z SSR, GodRays, ColorGrading).
    FrameExtensionPayload ScenePostProcessInput(Name feature, ViewportId output, const ScenePostProcessSettings &settings);

    // CPU reference evaluators matching Gtao.slang and Ssr.slang for deterministic testing.
    float EvaluateGtaoHorizonCpu(std::span<const float>  depthBuffer,
                                 Extent2D                extent,
                                 uint32_t                px,
                                 uint32_t                py,
                                 const Matrix4          &inverseProjection,
                                 bool                    reverseZ,
                                 const SceneGtaoSettings &settings) noexcept;

    bool TraceHiZSsrCpu(const HiZPyramidCpu   &hiZ,
                        const Vector3         &originWorld,
                        const Vector3         &reflectDirWorld,
                        const Matrix4         &viewProjection,
                        const SceneSsrSettings &settings,
                        float                 &outHitU,
                        float                 &outHitV,
                        float                 &outHitT) noexcept;

} // namespace sky::aurora
