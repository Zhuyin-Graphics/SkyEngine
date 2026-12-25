#pragma once

#include "SceneGiRenderer.h"
#include <aurora/pipeline/SceneBlackboard.h>

namespace sky::aurora {

    // Stage 1 GI owner: manages DDGI probes, VCT clipmap updates, and view/scene/frame lifecycle cleanup.
    class GiStage {
    public:
        FrameOperationResult Prepare(FrameFeaturePrepareContext          &context,
                                     const ShaderResources               &shaders,
                                     std::span<const ViewportId>          outputs,
                                     const SceneGiRenderer::Requirements &requirements)
        {
            return renderer.Prepare(context, shaders, outputs, requirements);
        }

        FrameOperationResult Build(FrameGraphBuildContext &context,
                                   const PreparedViewData &view,
                                   const SceneBlackboard  &blackboard,
                                   PassResourceBindings   &giBindings)
        {
            return renderer.Build(context, view, blackboard.viewSettings.gi, blackboard.mediumLighting.transmittance, giBindings,
                                  !blackboard.opaqueDraws.empty() || !blackboard.transparentDraws.empty());
        }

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
        SceneGiRenderer renderer;
    };

} // namespace sky::aurora
