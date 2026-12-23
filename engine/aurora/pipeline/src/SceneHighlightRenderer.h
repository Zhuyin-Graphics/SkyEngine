//
// Created on 2026/10/23.
//

#pragma once

#include "SceneTsaaRenderer.h"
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
        FrameOperationResult Render(FrameGraphBuildContext                 &,
                                    const FrameRenderTarget                &,
                                    const Matrix4                          &,
                                    GraphImageHandle                        sceneDepth,
                                    RenderDepthMode                         depthMode,
                                    const SceneHighlightStyle              &,
                                    std::span<const ResolvedRasterDraw>,
                                    SceneTsaaRenderer::SkinningUploadCache *skinningCache = nullptr,
                                    SceneTsaaRenderer::InstanceUploadCache *instanceCache = nullptr);
        void                 Reset();

    private:
        ShaderPtr maskShader, maskSkinnedShader, maskInstancedShader, outlineShader;
    };
} // namespace sky::aurora
