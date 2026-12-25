#pragma once

#include "stages/DrawBindingContext.h"
#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <span>
#include <tuple>
#include <vector>

namespace sky::aurora {

    // Stage 3/4 owner: optional desktop depth prepass (skipped on TBDR), opaque forward pass, and unjittered stable depth.
    class OpaqueAndMotionStage {
    public:
        FrameOperationResult BuildDepthPrepass(FrameGraphBuildContext &context,
                                               const PreparedViewData &view,
                                               SceneBlackboard        &blackboard,
                                               DrawBindingContext     &drawBindings,
                                               const ShaderVariant    &pipelineValues,
                                               bool                    enableDepthPrepass,
                                               bool                    needSampledDepth,
                                               bool                    hasDepthPrepassContributors = false);

        FrameOperationResult BuildOpaque(FrameGraphBuildContext     &context,
                                         SceneBlackboard            &blackboard,
                                         DrawBindingContext         &drawBindings,
                                         const PassResourceBindings &lighting,
                                         const PassResourceBindings &environment,
                                         const PassResourceBindings &gi,
                                         bool                        needDepth,
                                         bool                        needSampledDepth);

        // Builds unjittered depth for post-TSAA transparent/SSR/highlight passes without mutating jittered matrices.
        FrameOperationResult EnsureStableDepth(FrameGraphBuildContext            &context,
                                               const PreparedViewData            &view,
                                               SceneBlackboard                   &blackboard,
                                               DrawBindingContext                &drawBindings,
                                               const ShaderVariant               &pipelineValues,
                                               std::span<const PipelineSceneDraw> temporalDraws,
                                               const PassResourceBindings        &lighting,
                                               const PassResourceBindings        &environment,
                                               const PassResourceBindings        &gi);

    private:
        using DrawKey = std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>;
        std::vector<DrawKey> prepassedDrawKeys;
    };

} // namespace sky::aurora
