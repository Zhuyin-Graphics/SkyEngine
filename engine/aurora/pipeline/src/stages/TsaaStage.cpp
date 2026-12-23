#include "stages/TsaaStage.h"

namespace sky::aurora {

    FrameOperationResult TsaaStage::BuildMotionAndReactiveMask(FrameGraphBuildContext             &context,
                                                               const PreparedViewData             &view,
                                                               SceneTsaaRenderer::Session         &session,
                                                               SceneBlackboard                    &blackboard,
                                                               DrawBindingContext                 &drawBindings,
                                                               std::span<const ResolvedRasterDraw> temporalDraws)
    {
        auto motion = renderer.Motion(context, view, session, blackboard.sceneDepth, temporalDraws, &drawBindings.SkinningCache(),
                                      &drawBindings.MaterialSchemaCache(), &drawBindings.InstanceCache());
        if (const auto *error = std::get_if<FrameError>(&motion)) {
            return *error;
        }
        blackboard.motionVectors = session.motion;

        Image::Descriptor desc;
        desc.format = PixelFormat::RGBA8_UNORM;
        desc.extent = {blackboard.extent.width, blackboard.extent.height, 1};
        desc.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
        auto mask   = context.CreateImage(desc);
        if (const auto *error = std::get_if<FrameError>(&mask)) {
            return *error;
        }
        blackboard.reactiveMask = std::get<GraphImageHandle>(mask);

        ClearImagePass clear;
        clear.image        = blackboard.reactiveMask;
        clear.color        = {0.f, 0.f, 0.f, 0.f};
        clear.profileLabel = "scene.tsaa.reactive.clear";
        return context.ClearImage(std::move(clear));
    }

    FrameOperationResult TsaaStage::Resolve(FrameGraphBuildContext     &context,
                                            SceneTsaaRenderer::Session &session,
                                            SceneBlackboard            &blackboard,
                                            bool                        detachDisplayOutput)
    {
        const auto resolvedColor = renderer.Resolve(context, session, blackboard.color, blackboard.sceneDepth, blackboard.reactiveMask,
                                                    blackboard.unknownTemporalResponse, detachDisplayOutput);
        if (const auto *error = std::get_if<FrameError>(&resolvedColor)) {
            return *error;
        }
        blackboard.color = std::get<GraphImageHandle>(resolvedColor);
        return FrameOperationComplete{};
    }

} // namespace sky::aurora
