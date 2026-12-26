//
// Created on 2026/12/15.
//

#pragma once

#include "SceneShadow.h"

#include <aurora/pipeline/SceneOcclusionCuller.h>
#include <aurora/pipeline/ScenePostProcess.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <optional>
#include <variant>

namespace sky::aurora {

    bool                                        IsScenePostProcessInput(const FrameExtensionPayload &input);
    std::optional<RendererError>                ValidateScenePostProcessInput(const FrameExtensionPayload &input);
    std::variant<FrameError, ScenePostProcessSettings>
    ReadScenePostProcessInput(const FrameGraphBuildContext &context, Name feature, ViewportId output);

    class ScenePostProcessRenderer {
    public:
        struct Requirements {
            bool gtao    = false;
            bool ssr     = false;
            bool godRays = false;
        };

        struct GodRaysLightingInput {
            bool                             valid = false;
            Vector3                          toSun{0.f, 1.f, 0.f};
            Vector3                          sunColor{1.f, 1.f, 1.f};
            float                            sunIntensity = 0.f;
            bool                             hasShadow    = false;
            GraphImageHandle                 shadowMap{};
            SamplerPtr                       shadowSampler{};
            std::optional<ShadowCascadePlan> shadowPlan;
            API                              backend    = API::VULKAN;
            float                            framePhase = 0.f;
        };

        static void AccumulateRequirements(const FrameExtensionPayload &payload, Requirements &req);

        FrameOperationResult Prepare(FrameFeaturePrepareContext &context, const ShaderResources &shaders, const Requirements &req);

        // Executes enabled GTAO -> Hi-Z SSR -> CSM Volumetric GodRays passes on `colorTarget`.
        std::variant<FrameError, GraphImageHandle> Render(FrameGraphBuildContext         &context,
                                                          GraphImageHandle                colorTarget,
                                                          GraphImageHandle                sceneDepth,
                                                          Extent2D                        extent,
                                                          PixelFormat                     hdrFormat,
                                                          const Matrix4                  &viewProjection,
                                                          const Matrix4                  &projection,
                                                          const Vector3                  &cameraPosition,
                                                          RenderDepthMode                 depthMode,
                                                          const ScenePostProcessSettings &settings,
                                                          const GodRaysLightingInput     &godRaysLighting = {});

        // Stage-split entry points allow GTAO pre-environment/pre-TSAA, GodRays pre-TSAA, and SSR post-TSAA.
        std::variant<FrameError, GraphImageHandle> RenderGtao(FrameGraphBuildContext  &context,
                                                              GraphImageHandle         colorTarget,
                                                              GraphImageHandle         sceneDepth,
                                                              Extent2D                 extent,
                                                              const Matrix4           &projection,
                                                              RenderDepthMode          depthMode,
                                                              const SceneGtaoSettings &settings,
                                                              float                    framePhase     = 0.f,
                                                              const Vector4           &sunContactView = {0.f, 0.f, 0.f, 0.f});

        std::variant<FrameError, GraphImageHandle> RenderSsr(FrameGraphBuildContext &context,
                                                             GraphImageHandle        colorTarget,
                                                             GraphImageHandle        sceneDepth,
                                                             Extent2D                extent,
                                                             PixelFormat             hdrFormat,
                                                             const Matrix4          &viewProjection,
                                                             const Vector3          &cameraPosition,
                                                             RenderDepthMode         depthMode,
                                                             const SceneSsrSettings &settings);

        std::variant<FrameError, GraphImageHandle> RenderGodRays(FrameGraphBuildContext     &context,
                                                                 GraphImageHandle            colorTarget,
                                                                 GraphImageHandle            sceneDepth,
                                                                 Extent2D                    extent,
                                                                 const Matrix4              &viewProjection,
                                                                 const Vector3              &cameraPosition,
                                                                 RenderDepthMode             depthMode,
                                                                 const SceneGodRaysSettings &settings,
                                                                 const GodRaysLightingInput &godRaysLighting);

        void Reset();

    private:
        FrameOperationResult EnsureSamplers(FrameGraphBuildContext &context);
        SceneOcclusionCuller occlusionCuller;
        ShaderPtr            gtaoShader;
        ShaderPtr            gtaoCompositeShader;
        ShaderPtr            ssrShader;
        ShaderPtr            godRaysShader;
        ShaderPtr            godRaysCompositeShader;
        SamplerPtr           nearestClampSampler;
    };

} // namespace sky::aurora
