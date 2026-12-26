#pragma once

#include <aurora/renderer/IRenderFeature.h>
#include <optional>
#include <span>
#include <variant>

namespace sky::aurora {
    struct ShaderResources;
    struct PipelineSceneDraw;

    namespace shared {
        struct TransparentPassParams;
    } // namespace shared

    class SceneTransparentRenderer {
    public:
        void PrepareSceneCopy(FrameFeaturePrepareContext &context, const ShaderResources &shaders);
        std::variant<FrameError, GraphImageHandle>
                                               CopySceneColor(FrameGraphBuildContext &context, GraphImageHandle source, Extent2D extent, PixelFormat sourceFormat);
        std::variant<FrameError, SamplerHandle> EnsureColorSampler(FrameGraphBuildContext &context);
        void                                   Reset();

        static void                 SortDrawsBackToFront(std::span<PipelineSceneDraw> draws, const Vector3 &cameraPosition);
        static FrameOperationResult BuildPassParams(const FrameRenderTarget       &target,
                                                    const PreparedViewData        &view,
                                                    API                            backend,
                                                    bool                           reverseDepth,
                                                    shared::TransparentPassParams &out);

    private:
        ShaderHandle                sceneCopyShader;
        std::optional<FrameError>   sceneCopyError;
        SamplerHandle               colorSampler;
        std::optional<RendererInfo> preparedInfo;
    };
} // namespace sky::aurora
