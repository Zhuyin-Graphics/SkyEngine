#pragma once

#include "SceneDecalRenderer.h"
#include <aurora/pipeline/SceneBlackboard.h>

namespace sky::aurora {

    // Stage 5 owner: deferred screen-scissored decal projection over scene depth.
    class DecalStage {
    public:
        FrameOperationResult Prepare(FrameFeaturePrepareContext &context, const ShaderResources &shaders)
        {
            return renderer.Prepare(context, shaders);
        }

        FrameOperationResult Build(FrameGraphBuildContext &context, const PreparedViewData &view, const SceneBlackboard &blackboard)
        {
            if (blackboard.decals.empty()) {
                return FrameOperationComplete{};
            }
            return renderer.Render(context, blackboard.color, blackboard.sceneDepth, blackboard.extent, blackboard.jitteredViewProjection,
                                   view.view.depthMode, blackboard.decals, blackboard.frameExposure.preExposure);
        }

        void Reset()
        {
            renderer.Reset();
        }

    private:
        SceneDecalRenderer renderer;
    };

} // namespace sky::aurora
