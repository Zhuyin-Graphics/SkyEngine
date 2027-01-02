#pragma once

#include "GpuOcclusionSystem.h"
#include "SceneBloomRenderer.h"
#include "ScenePostProcessRenderer.h"
#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/shader/ShaderFileSystem.h>

namespace sky::aurora {

    // Stage 6 (GTAO) and Stage 10 (Hi-Z SSR -> Bloom -> ToneMap) owner.
    class PostProcessStage {
    public:
        struct Requirements {
            bool hdr             = false;
            bool bloom           = false;
            bool anamorphicBloom = true;
            bool gtao            = false;
            bool ssr             = false;
        };

        FrameOperationResult Prepare(FrameFeaturePrepareContext &context, const ShaderResources &shaders, const Requirements &req);

        // Stage 6: runs GTAO on opaque HDR color using the matching scene depth buffer before sky/transparent passes.
        FrameOperationResult BuildGtao(FrameGraphBuildContext &context, const PreparedViewData &view, SceneBlackboard &blackboard);

        // Stage 10: runs Hi-Z SSR (sharing GpuOcclusionSystem), Bloom, and final ToneMap to display target.
        FrameOperationResult BuildPostProcessAndToneMap(FrameGraphBuildContext &context,
                                                        const PreparedViewData &view,
                                                        GpuOcclusionSystem     &occlusionSystem,
                                                        SceneBlackboard        &blackboard);

        void Reset();

    private:
        FrameOperationResult ToneMap(FrameGraphBuildContext &context, SceneBlackboard &blackboard, GraphImageHandle bloomImage);

        ScenePostProcessRenderer postProcessRenderer;
        SceneBloomRenderer       bloomRenderer;
        ShaderHandle             toneMapShader;
        SamplerHandle            toneMapSampler;
        SamplerHandle            bloomSampler;
    };

} // namespace sky::aurora
