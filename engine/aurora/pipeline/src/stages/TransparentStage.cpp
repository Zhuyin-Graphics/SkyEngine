#include "stages/TransparentStage.h"

#include "TransparentPass.h"

namespace sky::aurora {

    FrameOperationResult TransparentStage::Build(FrameGraphBuildContext     &context,
                                                 const PreparedViewData     &view,
                                                 API                         backend,
                                                 SceneBlackboard            &blackboard,
                                                 DrawBindingContext         &drawBindings,
                                                 GraphImageHandle            activeDepth,
                                                 const PassResourceBindings &lighting,
                                                 const PassResourceBindings &environment,
                                                 const PassResourceBindings &gi)
    {
        auto &transparentDraws = blackboard.transparentDraws;
        if (transparentDraws.empty()) {
            return FrameOperationComplete{};
        }
        for (const auto &td : transparentDraws) {
            if (td.draw.depth.write && !td.draw.depth.test) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Transparent draw with depth write requires depth test"};
            }
            if (td.draw.depth.write &&
                DrawBindingContext::ShaderDeclaresSlot(*td.draw.shader, shared::TransparentPassBindings::gSceneDepth.set,
                                                       shared::TransparentPassBindings::gSceneDepth.binding)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Transparent draw cannot write depth while sampling gSceneDepth"};
            }
        }
        SceneTransparentRenderer::SortDrawsBackToFront(transparentDraws, view.view.cameraPosition);

        GraphImageHandle sceneColorSnapshot{};
        if (blackboard.transparentUsesSceneColor) {
            const auto copied = renderer.CopySceneColor(context, blackboard.color, blackboard.extent, blackboard.hdrFormat);
            if (const auto *error = std::get_if<FrameError>(&copied)) {
                return *error;
            }
            sceneColorSnapshot        = std::get<GraphImageHandle>(copied);
            blackboard.sceneColorCopy = sceneColorSnapshot;
        }

        shared::TransparentPassParams transparentParams{};
        if (const auto built = SceneTransparentRenderer::BuildPassParams(blackboard.target, view, backend, blackboard.reverseDepth, transparentParams);
            std::holds_alternative<FrameError>(built)) {
            return built;
        }
        const shared::OpaquePassParams unjitteredOpaque{
            .viewProjection = blackboard.stableViewProjection,
            .cameraPosition = blackboard.cameraPosition,
        };

        SamplerPtr colorSampler;
        if (DrawBindingContext::AnyDrawUsesSlot(transparentDraws, shared::TransparentPassBindings::gSceneColorSampler.set,
                                                shared::TransparentPassBindings::gSceneColorSampler.binding)) {
            const auto colorSamplerResult = renderer.EnsureColorSampler(context);
            if (const auto *error = std::get_if<FrameError>(&colorSamplerResult)) {
                return *error;
            }
            colorSampler = std::get<SamplerPtr>(colorSamplerResult);
        }

        // Split consecutive runs on depth-write vs read-only boundaries so depth writes are never stripped.
        for (size_t begin = 0; begin < transparentDraws.size();) {
            const bool runWritesDepth = transparentDraws[begin].draw.depth.write;
            size_t     end            = begin + 1;
            while (end < transparentDraws.size() && transparentDraws[end].draw.depth.write == runWritesDepth) {
                ++end;
            }
            const std::span<ResolvedRasterDraw> run(transparentDraws.data() + begin, end - begin);
            bool                                runUsesDepthAttachment = false;
            for (const auto &td : run) {
                runUsesDepthAttachment |= td.draw.depth.test || td.draw.depth.write;
            }

            FrameRasterPass transparentPass;
            transparentPass.color        = blackboard.color;
            transparentPass.load         = LoadOp::LOAD;
            transparentPass.profileLabel = "scene.transparent";
            if (activeDepth.graph != 0 && runUsesDepthAttachment) {
                transparentPass.depth = RasterDepthAttachment{.image = activeDepth, .load = LoadOp::LOAD, .readOnly = !runWritesDepth};
            }
            if (const auto bound =
                    drawBindings.BindTransparentDraws(context, transparentParams, unjitteredOpaque, run, sceneColorSnapshot, activeDepth,
                                                      colorSampler, lighting, environment, gi, transparentPass.draws);
                std::holds_alternative<FrameError>(bound)) {
                return bound;
            }
            DrawBindingContext::OrientDepthForReverseZ(transparentPass.draws, blackboard.reverseDepth);
            if (const auto result = context.Raster(std::move(transparentPass)); std::holds_alternative<FrameError>(result)) {
                return result;
            }
            begin = end;
        }
        return FrameOperationComplete{};
    }

} // namespace sky::aurora
