#pragma once

#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/pipeline/SceneOcclusionCuller.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <span>
#include <variant>

namespace sky::aurora {

    // Pipeline-level shared Hi-Z pyramid and GPU culling service; caches per-view Hi-Z on SceneBlackboard.
    class GpuOcclusionSystem {
    public:
        struct Requirements {
            bool hiZ     = false;
            bool gpuCull = false;
        };

        FrameOperationResult Prepare(FrameFeaturePrepareContext &context, const ShaderResources &shaders, const Requirements &req);

        // Builds or reuses the view's Hi-Z pyramid for `sourceDepth`, publishing it on `blackboard.hiZ`.
        std::variant<FrameError, HiZPyramidResult> EnsureHiZPyramid(FrameGraphBuildContext &context,
                                                                    SceneBlackboard        &blackboard,
                                                                    GraphImageHandle        sourceDepth,
                                                                    Extent2D                extent,
                                                                    RenderDepthMode         depthMode);

        std::variant<FrameError, GpuCullPassResult> BuildGpuCullPass(FrameGraphBuildContext           &context,
                                                                     const SceneBlackboard            &blackboard,
                                                                     const Matrix4                    &viewProjection,
                                                                     RenderDepthMode                   depthMode,
                                                                     std::span<const GpuCullCandidate> candidates);

        bool IsHiZReady() const noexcept
        {
            return culler.IsHiZReady();
        }
        bool IsGpuCullReady() const noexcept
        {
            return culler.IsGpuCullReady();
        }

        void Reset();

    private:
        SceneOcclusionCuller culler;
        GraphImageHandle     cachedDepthSource{};
        uint64_t             cachedGraphId = 0;
    };

} // namespace sky::aurora
