#pragma once

#include <array>
#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/pipeline/SceneRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <memory>
#include <vector>

namespace sky::aurora {

    struct SceneRenderPipelineConfig {
        SceneEnvironmentQuality environment{};
        // Desktop optional depth prepass; mobile TBDR tile-local-read devices always skip it.
        bool enableDepthPrepass = false;
    };

    struct SceneViewSnapshot final : SceneExtensionSnapshot<SceneViewSnapshot, MakeSceneExtensionTypeId("sky::aurora::SceneViewSnapshot")> {
        SceneViewSettings      settings{};
        SceneEnvironmentInputs environment{};
    };

    struct SceneDecalSnapshot final : SceneExtensionSnapshot<SceneDecalSnapshot, MakeSceneExtensionTypeId("sky::aurora::SceneDecalSnapshot")> {
        std::vector<SceneDecalDesc> decals;
    };

    struct ScenePostProcessSnapshot final
        : SceneExtensionSnapshot<ScenePostProcessSnapshot, MakeSceneExtensionTypeId("sky::aurora::ScenePostProcessSnapshot")> {
        ScenePostProcessSettings settings{};
    };

    struct SceneHighlightSnapshot final
        : SceneExtensionSnapshot<SceneHighlightSnapshot, MakeSceneExtensionTypeId("sky::aurora::SceneHighlightSnapshot")> {
        SceneHighlightStyle          style{};
        std::vector<RenderEntityRef> entities;
    };

    constexpr std::array<RenderStage, static_cast<size_t>(RenderStage::END)> GetSceneRenderStageOrder() noexcept
    {
        return {
            RenderStage::PRE_VIEW_COMPUTE,
            RenderStage::SHADOW,
            RenderStage::DEPTH_PREPASS,
            RenderStage::OPAQUE,
            RenderStage::DECAL,
            RenderStage::LIGHTING_AND_AO,
            RenderStage::SKY_AND_MEDIUM,
            RenderStage::TRANSPARENT,
            RenderStage::TEMPORAL_RESOLVE,
            RenderStage::POST_PROCESS,
            RenderStage::OVERLAY_AND_UI,
        };
    }

    std::shared_ptr<IFrameGraphFeature> CreateSceneRenderPipeline(Name                             name,
                                                                  ShaderResources                  shaders,
                                                                  const SceneRenderPipelineConfig &config = {});

} // namespace sky::aurora
