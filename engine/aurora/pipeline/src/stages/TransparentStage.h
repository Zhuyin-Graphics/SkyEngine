#pragma once

#include "SceneTransparentRenderer.h"
#include "stages/DrawBindingContext.h"
#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/shader/ShaderFileSystem.h>

namespace sky::aurora {

    // Stage 8 owner: back-to-front transparent draws with optional scene-color copy and depth-write run splitting.
    class TransparentStage {
    public:
        void PrepareSceneCopy(FrameFeaturePrepareContext &context, const ShaderResources &shaders)
        {
            renderer.PrepareSceneCopy(context, shaders);
        }

        FrameOperationResult Build(FrameGraphBuildContext     &context,
                                   const PreparedViewData     &view,
                                   API                         backend,
                                   SceneBlackboard            &blackboard,
                                   DrawBindingContext         &drawBindings,
                                   GraphImageHandle            activeDepth,
                                   const PassResourceBindings &lighting,
                                   const PassResourceBindings &environment,
                                   const PassResourceBindings &gi);

        void Reset()
        {
            renderer.Reset();
        }

    private:
        SceneTransparentRenderer renderer;
    };

} // namespace sky::aurora
