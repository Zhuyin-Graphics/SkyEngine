//
// Created on 2026/10/23.
//

#pragma once

#include "stages/DrawBindingContext.h"
#include <aurora/pipeline/SceneHighlight.h>
#include <aurora/renderer/IRenderFeature.h>
#include <core/file/FileSystem.h>

namespace sky::aurora {
    struct ShaderResources;
    bool                                         IsSceneHighlightInput(const FrameExtensionPayload &input);
    std::optional<RendererError>                 ValidateSceneHighlightInput(const FrameExtensionPayload &input);
    struct SceneHighlightData {
        SceneHighlightStyle          style;
        std::vector<RenderEntityRef> entities;
    };
    std::variant<FrameError, SceneHighlightData> ReadSceneHighlightInput(const FrameGraphBuildContext &, Name, ViewportId);

    class SceneHighlightRenderer {
    public:
        FrameOperationResult Prepare(FrameFeaturePrepareContext &, const ShaderResources &);
        FrameOperationResult Render(FrameGraphBuildContext            &context,
                                    const FrameRenderTarget           &target,
                                    const Matrix4                     &projection,
                                    GraphImageHandle                   sceneDepth,
                                    RenderDepthMode                    depthMode,
                                    const SceneHighlightStyle         &style,
                                    std::span<const PipelineSceneDraw> selected,
                                    DrawBindingContext                *drawBindings = nullptr);
        void                 Reset();

    private:
        ShaderHandle maskShader, maskSkinnedShader, maskInstancedShader, outlineShader;
    };
} // namespace sky::aurora
