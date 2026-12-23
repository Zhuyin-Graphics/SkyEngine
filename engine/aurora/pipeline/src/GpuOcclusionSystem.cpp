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
                                                                                    RenderDepthMode         depthMode)
    {
        if (blackboard.hiZ.image.graph != 0 && blackboard.hiZ.image.graph == sourceDepth.graph && cachedGraphId == sourceDepth.graph &&
            cachedDepthSource == sourceDepth && blackboard.hiZ.extent.width == extent.width && blackboard.hiZ.extent.height == extent.height) {
            return blackboard.hiZ;
        }
        auto built = culler.BuildHiZPyramid(context, sourceDepth, extent, depthMode);
        if (const auto *error = std::get_if<FrameError>(&built)) {
            return *error;
        }
        blackboard.hiZ    = std::get<HiZPyramidResult>(built);
        cachedDepthSource = sourceDepth;
        cachedGraphId     = sourceDepth.graph;
        return blackboard.hiZ;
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
        cachedDepthSource = {};
        cachedGraphId     = 0;
    }

} // namespace sky::aurora
