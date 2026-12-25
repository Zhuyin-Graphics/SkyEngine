#include "stages/OpaqueAndMotionStage.h"

#include <algorithm>
#include <map>
#include <tuple>

namespace sky::aurora {

    FrameOperationResult OpaqueAndMotionStage::BuildDepthPrepass(FrameGraphBuildContext &context,
                                                                 const PreparedViewData &view,
                                                                 SceneBlackboard        &blackboard,
                                                                 DrawBindingContext     &drawBindings,
                                                                 const ShaderVariant    &pipelineValues,
                                                                 bool                    enableDepthPrepass,
                                                                 bool                    needSampledDepth,
                                                                 bool                    hasDepthPrepassContributors)
    {
        prepassedDrawKeys.clear();
        if (!enableDepthPrepass || blackboard.tbdrSkipDepthPrepass || (blackboard.opaqueDraws.empty() && !hasDepthPrepassContributors)) {
            return FrameOperationComplete{};
        }
        std::vector<PipelineSceneDraw> depthDraws;
        if (!blackboard.opaqueDraws.empty()) {
            auto shadowResolved = drawBindings.ResolveDraws(context, view, PreparedDrawList::VISIBLE, Name("shadow"),
                                                            {.offset = {.x = 0, .y = 0}, .extent = blackboard.extent}, &pipelineValues);
            if (const auto *error = std::get_if<FrameError>(&shadowResolved)) {
                return *error;
            }
            std::map<DrawKey, const PipelineSceneDraw *> opaqueByKey;
            for (const auto &opaque : blackboard.opaqueDraws) {
                if (!opaque.material.renderState.depth.write) {
                    continue;
                }
                opaqueByKey.emplace(DrawKey{opaque.entity.scene.index, opaque.entity.scene.generation, opaque.entity.entity.index,
                                            opaque.entity.entity.generation, opaque.item.subMeshIndex},
                                    &opaque);
            }
            for (auto &candidate : std::get<std::vector<PipelineSceneDraw>>(shadowResolved)) {
                const DrawKey key{candidate.entity.scene.index, candidate.entity.scene.generation, candidate.entity.entity.index,
                                  candidate.entity.entity.generation, candidate.item.subMeshIndex};
                const auto    found = opaqueByKey.find(key);
                if (found == opaqueByKey.end()) {
                    continue;
                }
                // Match opaque cull/depth state so prepass never punches transparent holes or self-rejects in BuildOpaque.
                candidate.material.renderState.cullMode = found->second->material.renderState.cullMode;
                candidate.material.renderState.depth    = found->second->material.renderState.depth;
                depthDraws.push_back(std::move(candidate));
            }
        }
        if (depthDraws.empty() && !hasDepthPrepassContributors) {
            return FrameOperationComplete{};
        }

        Image::Descriptor depthDesc;
        depthDesc.format = PixelFormat::D32;
        depthDesc.extent = {.width = blackboard.extent.width, .height = blackboard.extent.height, .depth = 1};
        depthDesc.usage  = ImageUsageFlagBit::DEPTH_STENCIL;
        if (needSampledDepth) {
            depthDesc.usage |= ImageUsageFlagBit::SAMPLED;
        }
        const auto created = context.CreateImage(depthDesc);
        if (const auto *error = std::get_if<FrameError>(&created)) {
            return *error;
        }
        blackboard.sceneDepth = std::get<GraphImageHandle>(created);

        FrameRasterPass prepass;
        prepass.depth        = RasterDepthAttachment{.image = blackboard.sceneDepth, .clear = blackboard.reverseDepth ? 0.f : 1.f};
        prepass.profileLabel = "scene.depth.prepass";
        if (!depthDraws.empty()) {
            if (const auto bound = drawBindings.BindShadowDraws(context, depthDraws, blackboard.jitteredViewProjection, false, prepass.draws);
                std::holds_alternative<FrameError>(bound)) {
                return bound;
            }
            prepassedDrawKeys.reserve(depthDraws.size());
            for (const auto &d : depthDraws) {
                prepassedDrawKeys.push_back(DrawKey{d.entity.scene.index, d.entity.scene.generation, d.entity.entity.index,
                                                    d.entity.entity.generation, d.item.subMeshIndex});
            }
            std::ranges::sort(prepassedDrawKeys);
            DrawBindingContext::OrientDepthForReverseZ(prepass.draws, blackboard.reverseDepth);
        }
        return context.Raster(std::move(prepass));
    }

    FrameOperationResult OpaqueAndMotionStage::BuildOpaque(FrameGraphBuildContext     &context,
                                                           SceneBlackboard            &blackboard,
                                                           DrawBindingContext         &drawBindings,
                                                           const PassResourceBindings &lighting,
                                                           const PassResourceBindings &environment,
                                                           const PassResourceBindings &gi,
                                                           bool                        needDepth,
                                                           bool                        needSampledDepth)
    {
        FrameRasterPass pass;
        pass.color        = blackboard.color;
        pass.profileLabel = "scene.opaque";
        pass.load         = (!blackboard.hdr && blackboard.target.exportRequested) ? LoadOp::LOAD : LoadOp::CLEAR;

        const shared::OpaquePassParams opaqueParams{
            .viewProjection = blackboard.jitteredViewProjection,
            .cameraPosition = blackboard.cameraPosition,
        };
        if (const auto bound = drawBindings.BindOpaqueDraws(context, opaqueParams, blackboard.opaqueDraws, lighting, environment, gi, pass.draws);
            std::holds_alternative<FrameError>(bound)) {
            return bound;
        }
        DrawBindingContext::OrientDepthForReverseZ(pass.draws, blackboard.reverseDepth);

        const bool anyDrawDepth = std::ranges::any_of(pass.draws, [](const auto &draw) { return draw.depth.test || draw.depth.write; });
        if (blackboard.sceneDepth.graph != 0) {
            // Prepass already wrote exact depth values; avoid strict < / > self-rejection and skip redundant depth writes.
            const bool canMatchPrepassed = !prepassedDrawKeys.empty() && pass.draws.size() == blackboard.opaqueDraws.size();
            for (size_t i = 0; i < pass.draws.size(); ++i) {
                auto &draw = pass.draws[i];
                if (!draw.depth.test) {
                    continue;
                }
                if (draw.depth.compare == CompareOp::LESS) {
                    draw.depth.compare = CompareOp::LESS_OR_EQUAL;
                } else if (draw.depth.compare == CompareOp::GREATER) {
                    draw.depth.compare = CompareOp::GREATER_OR_EQUAL;
                }
                if (canMatchPrepassed) {
                    const auto &src = blackboard.opaqueDraws[i];
                    const DrawKey key{src.entity.scene.index, src.entity.scene.generation, src.entity.entity.index, src.entity.entity.generation,
                                      src.item.subMeshIndex};
                    if (std::ranges::binary_search(prepassedDrawKeys, key)) {
                        draw.depth.write = false;
                    }
                }
            }
            pass.depth = RasterDepthAttachment{.image = blackboard.sceneDepth, .load = LoadOp::LOAD, .store = StoreOp::STORE};
        } else if (needDepth || anyDrawDepth) {
            Image::Descriptor depth;
            depth.format = PixelFormat::D32;
            depth.extent = {.width = blackboard.extent.width, .height = blackboard.extent.height, .depth = 1};
            depth.usage  = ImageUsageFlagBit::DEPTH_STENCIL;
            if (needSampledDepth) {
                depth.usage |= ImageUsageFlagBit::SAMPLED;
            }
            const auto image = context.CreateImage(depth);
            if (const auto *error = std::get_if<FrameError>(&image)) {
                return *error;
            }
            blackboard.sceneDepth = std::get<GraphImageHandle>(image);
            pass.depth            = RasterDepthAttachment{.image = blackboard.sceneDepth, .clear = blackboard.reverseDepth ? 0.f : 1.f};
        }
        return context.Raster(std::move(pass));
    }

    FrameOperationResult OpaqueAndMotionStage::EnsureStableDepth(FrameGraphBuildContext            &context,
                                                                 const PreparedViewData            &view,
                                                                 SceneBlackboard                   &blackboard,
                                                                 DrawBindingContext                &drawBindings,
                                                                 const ShaderVariant               &pipelineValues,
                                                                 std::span<const PipelineSceneDraw> temporalDraws,
                                                                 const PassResourceBindings        &lighting,
                                                                 const PassResourceBindings        &environment,
                                                                 const PassResourceBindings        &gi)
    {
        if (!blackboard.tsaaActive) {
            blackboard.stableDepth      = blackboard.sceneDepth;
            blackboard.stableDepthBuilt = true;
            return FrameOperationComplete{};
        }
        if (blackboard.stableDepthBuilt) {
            return FrameOperationComplete{};
        }
        Image::Descriptor desc;
        desc.format        = PixelFormat::D32;
        desc.extent        = {blackboard.extent.width, blackboard.extent.height, 1};
        desc.usage         = ImageUsageFlagBit::DEPTH_STENCIL | ImageUsageFlagBit::SAMPLED;
        const auto created = context.CreateImage(desc);
        if (const auto *error = std::get_if<FrameError>(&created)) {
            return *error;
        }
        blackboard.stableDepth = std::get<GraphImageHandle>(created);

        FrameRasterPass stable;
        stable.depth        = RasterDepthAttachment{.image = blackboard.stableDepth, .clear = blackboard.reverseDepth ? 0.f : 1.f};
        stable.profileLabel = "scene.tsaa.overlay.depth";

        auto shadowResolved = drawBindings.ResolveDraws(context, view, PreparedDrawList::VISIBLE, Name("shadow"),
                                                        {.offset = {.x = 0, .y = 0}, .extent = blackboard.extent}, &pipelineValues);
        if (const auto *error = std::get_if<FrameError>(&shadowResolved)) {
            return *error;
        }
        auto      &shadowCandidates = std::get<std::vector<PipelineSceneDraw>>(shadowResolved);
        const auto drawKey          = [](const PipelineSceneDraw &draw) {
            return DrawKey{draw.entity.scene.index, draw.entity.scene.generation, draw.entity.entity.index, draw.entity.entity.generation,
                           draw.item.subMeshIndex};
        };
        std::map<DrawKey, PipelineSceneDraw *> shadowByDraw;
        for (auto &candidate : shadowCandidates) {
            shadowByDraw.emplace(drawKey(candidate), &candidate);
        }
        std::vector<PipelineSceneDraw> depthOnlyDraws, fallbackDraws;
        depthOnlyDraws.reserve(temporalDraws.size());
        for (const auto &source : temporalDraws) {
            if (const auto found = shadowByDraw.find(drawKey(source)); found != shadowByDraw.end()) {
                auto draw                        = *found->second;
                draw.material.renderState.depth  = source.material.renderState.depth;
                depthOnlyDraws.push_back(std::move(draw));
            } else {
                fallbackDraws.push_back(source);
            }
        }
        if (!depthOnlyDraws.empty()) {
            if (const auto boundDepth =
                    drawBindings.BindShadowDraws(context, depthOnlyDraws, blackboard.stableViewProjection, false, stable.draws);
                std::holds_alternative<FrameError>(boundDepth)) {
                return boundDepth;
            }
        }
        if (!fallbackDraws.empty()) {
            const shared::OpaquePassParams stableOpaque{
                .viewProjection = blackboard.stableViewProjection,
                .cameraPosition = blackboard.cameraPosition,
            };
            if (const auto boundDepth =
                    drawBindings.BindOpaqueDraws(context, stableOpaque, fallbackDraws, lighting, environment, gi, stable.draws);
                std::holds_alternative<FrameError>(boundDepth)) {
                return boundDepth;
            }
        }
        DrawBindingContext::OrientDepthForReverseZ(stable.draws, blackboard.reverseDepth);
        if (const auto built = context.Raster(std::move(stable)); std::holds_alternative<FrameError>(built)) {
            return built;
        }
        blackboard.stableDepthBuilt = true;
        return FrameOperationComplete{};
    }

} // namespace sky::aurora
