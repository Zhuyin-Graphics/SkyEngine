#pragma once

#include "SceneHighlightRenderer.h"
#include "stages/DrawBindingContext.h"
#include <aurora/pipeline/SceneBlackboard.h>

namespace sky::aurora {

    // Stage 11 owner: selection outline highlight supporting static, skinned, and instanced draws.
    class HighlightStage {
    public:
        FrameOperationResult Prepare(FrameFeaturePrepareContext &context, const ShaderResources &shaders)
        {
            return renderer.Prepare(context, shaders);
        }

        FrameOperationResult
        Build(FrameGraphBuildContext &context, const PreparedViewData &view, const SceneBlackboard &blackboard, DrawBindingContext &drawBindings)
        {
            if (blackboard.selectedDraws.empty()) {
                return FrameOperationComplete{};
            }
            const GraphImageHandle activeDepth =
                blackboard.stableDepth.graph != 0 ? blackboard.stableDepth : blackboard.sceneDepth;
            return renderer.Render(context, blackboard.target, blackboard.stableViewProjection, activeDepth, view.view.depthMode,
                                   blackboard.highlightStyle, blackboard.selectedDraws, &drawBindings.SkinningCache(),
                                   &drawBindings.InstanceCache());
        }

        void Reset()
        {
            renderer.Reset();
        }

    private:
        SceneHighlightRenderer renderer;
    };

} // namespace sky::aurora
