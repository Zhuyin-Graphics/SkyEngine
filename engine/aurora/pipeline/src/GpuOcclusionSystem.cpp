#include "GpuOcclusionSystem.h"

namespace sky::aurora {

    FrameOperationResult GpuOcclusionSystem::Prepare(FrameFeaturePrepareContext &context, const ShaderResources &shaders, const Requirements &req)
    {
        if (req.hiZ) {
            if (auto r = culler.PrepareHiZ(context, shaders); std::holds_alternative<FrameError>(r)) {
                return r;
            }
        }
        if (req.gpuCull) {
            if (auto r = culler.PrepareGpuCull(context, shaders); std::holds_alternative<FrameError>(r)) {
                return r;
            }
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, HiZPyramidResult> GpuOcclusionSystem::EnsureHiZPyramid(FrameGraphBuildContext &context,
                                                                                    SceneBlackboard        &blackboard,
                                                                                    GraphImageHandle        sourceDepth,
                                                                                    Extent2D                extent,
                                                                                    RenderDepthMode         depthMode,
                                                                                    HiZReductionMode        mode)
    {
        auto &slot = mode == HiZReductionMode::NEAREST ? cachedNearest : cachedFarthest;
        if (slot.result.image.graph != 0 && slot.result.image.graph == sourceDepth.graph && slot.graphId == sourceDepth.graph &&
            slot.depthSource == sourceDepth && slot.result.extent.width == extent.width && slot.result.extent.height == extent.height) {
            if (mode == HiZReductionMode::FARTHEST) {
                blackboard.hiZ = slot.result;
            }
            return slot.result;
        }
        auto built = culler.BuildHiZPyramid(context, sourceDepth, extent, depthMode, mode);
        if (const auto *error = std::get_if<FrameError>(&built)) {
            return *error;
        }
        slot.result      = std::get<HiZPyramidResult>(built);
        slot.depthSource = sourceDepth;
        slot.graphId     = sourceDepth.graph;
        if (mode == HiZReductionMode::FARTHEST) {
            blackboard.hiZ = slot.result;
        }
        return slot.result;
    }

    std::variant<FrameError, GpuCullPassResult> GpuOcclusionSystem::BuildGpuCullPass(FrameGraphBuildContext           &context,
                                                                                     const SceneBlackboard            &blackboard,
                                                                                     const Matrix4                    &viewProjection,
                                                                                     RenderDepthMode                   depthMode,
                                                                                     std::span<const GpuCullCandidate> candidates)
    {
        return culler.BuildGpuCullPass(context, viewProjection, blackboard.hiZ.image, blackboard.hiZ.extent, blackboard.hiZ.mipCount, depthMode,
                                       candidates);
    }

    void GpuOcclusionSystem::Reset()
    {
        culler.Reset();
        cachedFarthest = {};
        cachedNearest  = {};
    }

} // namespace sky::aurora
