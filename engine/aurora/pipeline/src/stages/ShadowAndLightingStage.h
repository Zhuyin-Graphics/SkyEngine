#pragma once

#include "SceneEnvironmentRenderer.h"
#include "SceneLightClusterer.h"
#include "stages/DrawBindingContext.h"
#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/shader/ShaderFileSystem.h>

namespace sky::aurora {

    // Stage 1/2 owner: atmosphere/cloud LUTs, flat clustered lighting, CSM shadow atlas, and dynamic sky IBL.
    class ShadowAndLightingStage {
    public:
        explicit ShadowAndLightingStage(const SceneEnvironmentQuality &quality = {}) : environmentRenderer(quality)
        {
        }

        const SceneEnvironmentQuality &GetQuality() const noexcept
        {
            return environmentRenderer.GetQuality();
        }

        FrameOperationResult Prepare(FrameFeaturePrepareContext &context,
                                     const ShaderResources      &shaders,
                                     bool                        physicalSky,
                                     bool                        authoredSpecular,
                                     bool                        physicalMedium,
                                     bool                        physicalCloud);

        FrameOperationResult BuildLightingResources(FrameGraphBuildContext &context, SceneBlackboard &blackboard);

        FrameOperationResult BuildLightingAndShadows(FrameGraphBuildContext &context,
                                                     const PreparedViewData &view,
                                                     SceneBlackboard        &blackboard,
                                                     DrawBindingContext     &drawBindings,
                                                     const ShaderVariant    &pipelineValues,
                                                     PassResourceBindings   &lightingBindings,
                                                     PassResourceBindings   &environmentBindings,
                                                     bool                    hasExternalShadowCasters = false);

        void Reset();

    private:
        SceneEnvironmentRenderer environmentRenderer;
        SamplerHandle            shadowSampler;
        ClusteredLightScratch    clusterScratch;
        ClusteredLightBuffers    clusterBuffers;
    };

} // namespace sky::aurora
