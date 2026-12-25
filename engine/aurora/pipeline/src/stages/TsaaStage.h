#pragma once

#include "SceneTsaaRenderer.h"
#include "stages/DrawBindingContext.h"
#include <aurora/pipeline/SceneBlackboard.h>
#include <span>

namespace sky::aurora {

    // Stage 9 owner: Halton jitter setup, motion vectors + reactive mask, temporal resolve, and history lifecycle.
    class TsaaStage {
    public:
        FrameOperationResult Prepare(FrameFeaturePrepareContext &context, const ShaderResources &shaders)
        {
            return renderer.Prepare(context, shaders);
        }

        std::variant<FrameError, SceneTsaaRenderer::Session> Begin(FrameGraphBuildContext &context,
                                                                   const PreparedViewData &view,
                                                                   SceneBlackboard        &blackboard)
        {
            auto session = renderer.Begin(context, view, blackboard.target, blackboard.viewSettings.tsaa, blackboard.hdrFormat,
                                          blackboard.viewSettings.exposureMode);
            if (const auto *error = std::get_if<FrameError>(&session)) {
                return *error;
            }
            auto result                       = std::get<SceneTsaaRenderer::Session>(std::move(session));
            blackboard.tsaaActive             = true;
            blackboard.jitteredProjection     = result.projection;
            blackboard.jitteredViewProjection = result.rasterViewProjection;
            return result;
        }

        void Disable(uint64_t sequence, ViewId view)
        {
            renderer.Disable(sequence, view);
        }

        ViewObjectMotionInfo LookupObjectMotion(const SceneTsaaRenderer::Session                &session,
                                                const PreparedObjectData                        &obj,
                                                const std::shared_ptr<const RenderSkinningData> &skin,
                                                const std::shared_ptr<const RenderInstanceData> &instances) const
        {
            return renderer.LookupObjectMotion(session, obj, skin, instances);
        }

        FrameOperationResult BuildMotionAndReactiveMask(FrameGraphBuildContext            &context,
                                                        const PreparedViewData            &view,
                                                        SceneTsaaRenderer::Session        &session,
                                                        SceneBlackboard                   &blackboard,
                                                        DrawBindingContext                &drawBindings,
                                                        std::span<const PipelineSceneDraw> temporalDraws);

        FrameOperationResult Resolve(FrameGraphBuildContext     &context,
                                     SceneTsaaRenderer::Session &session,
                                     SceneBlackboard            &blackboard,
                                     bool                        detachDisplayOutput);

        void OnFrameSubmitted(uint64_t sequence)
        {
            renderer.OnFrameSubmitted(sequence);
        }
        void OnFrameDiscarded(uint64_t sequence)
        {
            renderer.OnFrameDiscarded(sequence);
        }
        void OnViewDestroyed(ViewId view)
        {
            renderer.OnViewDestroyed(view);
        }
        void OnSceneDestroyed(SceneId scene)
        {
            renderer.OnSceneDestroyed(scene);
        }
        void Reset()
        {
            renderer.Reset();
        }

    private:
        SceneTsaaRenderer renderer;
    };

} // namespace sky::aurora
