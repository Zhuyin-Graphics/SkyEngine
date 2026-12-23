//
// Created on 2026/12/15.
//

#pragma once

#include "GpuOcclusionSystem.h"
#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/pipeline/ScenePostProcess.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <variant>

namespace sky::aurora {

    bool                                               IsScenePostProcessInput(const FrameExtensionPayload &input);
    std::optional<RendererError>                       ValidateScenePostProcessInput(const FrameExtensionPayload &input);
    std::variant<FrameError, ScenePostProcessSettings> ReadScenePostProcessInput(const FrameGraphBuildContext &context, Name feature, ViewportId output);

    class ScenePostProcessRenderer {
    public:
        struct Requirements {
            bool gtao = false;
            bool ssr  = false;
        };

        // Decodes GTAO/SSR enable flags safely from either typed snapshot or wire bytes.
        static std::optional<FrameError> InspectRequirements(const FrameExtensionPayload &input, Requirements &out);

        FrameOperationResult Prepare(FrameFeaturePrepareContext &context, const ShaderResources &shaders, const Requirements &req);

        std::variant<FrameError, GraphImageHandle> RenderGtao(FrameGraphBuildContext  &context,
                                                              GraphImageHandle         colorTarget,
                                                              GraphImageHandle         sceneDepth,
                                                              Extent2D                 extent,
                                                              PixelFormat              hdrFormat,
                                                              const Matrix4           &projection,
                                                              RenderDepthMode          depthMode,
                                                              const SceneGtaoSettings &settings);

        std::variant<FrameError, GraphImageHandle> RenderSsr(FrameGraphBuildContext &context,
                                                             GpuOcclusionSystem     &occlusionSystem,
                                                             SceneBlackboard        &blackboard,
                                                             GraphImageHandle        colorTarget,
                                                             GraphImageHandle        sceneDepth,
                                                             Extent2D                extent,
                                                             PixelFormat             hdrFormat,
                                                             const Matrix4          &viewProjection,
                                                             const Vector3          &cameraPosition,
                                                             RenderDepthMode         depthMode,
                                                             const SceneSsrSettings &settings);

        // Executes enabled GTAO -> Hi-Z SSR passes on `colorTarget`, reusing shared Hi-Z from `occlusionSystem` + `blackboard`.
        std::variant<FrameError, GraphImageHandle> Render(FrameGraphBuildContext         &context,
                                                          GpuOcclusionSystem             &occlusionSystem,
                                                          SceneBlackboard                &blackboard,
                                                          GraphImageHandle                colorTarget,
                                                          GraphImageHandle                sceneDepth,
                                                          Extent2D                        extent,
                                                          PixelFormat                     hdrFormat,
                                                          const Matrix4                  &viewProjection,
                                                          const Matrix4                  &projection,
                                                          const Vector3                  &cameraPosition,
                                                          RenderDepthMode                 depthMode,
                                                          const ScenePostProcessSettings &settings);

        void Reset();

    private:
        FrameOperationResult EnsureNearestSampler(FrameGraphBuildContext &context);
        ShaderPtr            gtaoShader;
        ShaderPtr            gtaoCompositeShader;
        ShaderPtr            ssrShader;
        SamplerPtr           nearestClampSampler;
    };

} // namespace sky::aurora
