//
// Created on 2026/12/15.
//

#pragma once

#include <array>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/math/Matrix4.h>
#include <core/math/Vector4.h>
#include <core/shapes/AABB.h>
#include <cstdint>
#include <span>
#include <variant>
#include <vector>

namespace sky::aurora {

    struct GpuCullCandidate {
        AABB           worldBounds;
        CmdDrawIndexed draw;
    };

    struct GpuCullStats {
        uint32_t total           = 0;
        uint32_t visible         = 0;
        uint32_t frustumCulled   = 0;
        uint32_t occlusionCulled = 0;
    };

    enum class HiZReductionMode : uint8_t { FARTHEST = 0, NEAREST, END };

    struct HiZPyramidCpu {
        uint32_t                        baseWidth  = 0;
        uint32_t                        baseHeight = 0;
        bool                            reverseZ   = false;
        HiZReductionMode                mode       = HiZReductionMode::FARTHEST;
        std::vector<Extent2D>           extents;
        std::vector<std::vector<float>> mips;
    };

    struct HiZPyramidResult {
        GraphImageHandle image;
        Extent2D         extent{0, 0};
        uint32_t         mipCount = 0;
        HiZReductionMode mode     = HiZReductionMode::FARTHEST;
    };

    struct GpuCullPassResult {
        GraphBufferHandle indirectCommands;
        GraphBufferHandle statsBuffer;
        uint32_t          drawCount = 0;
    };

    // Extracts 6 normalized inward-pointing frustum planes for [0, 1] clip-space depth.
    std::array<Vector4, 6> ExtractFrustumPlanes(const Matrix4 &viewProjection) noexcept;

    uint32_t ComputeHiZMipCount(Extent2D extent) noexcept;
    Extent2D ComputeHiZMipExtent(Extent2D baseExtent, uint32_t mip) noexcept;

    // CPU reference Hi-Z pyramid builder (FARTHEST for occlusion culling, NEAREST for SSR ray marching).
    HiZPyramidCpu BuildHiZPyramidCpu(std::span<const float> depthBuffer,
                                     Extent2D               extent,
                                     bool                   reverseZ,
                                     HiZReductionMode       mode = HiZReductionMode::FARTHEST);

    // Deterministic CPU reference matching GpuCull.slang (frustum + optional Hi-Z occlusion culling).
    void EvaluateGpuCullCpu(std::span<const GpuCullCandidate> candidates,
                            const Matrix4                    &viewProjection,
                            const HiZPyramidCpu              *hiZ,
                            std::vector<CmdDrawIndexed>      &outDraws,
                            GpuCullStats                     &outStats);

    // Manages Hi-Z depth pyramid downsample & compute frustum/occlusion culling passes.
    class SceneOcclusionCuller {
    public:
        FrameOperationResult Prepare(FrameFeaturePrepareContext &context, const ShaderResources &shaders);
        FrameOperationResult PrepareHiZ(FrameFeaturePrepareContext &context, const ShaderResources &shaders);
        FrameOperationResult PrepareGpuCull(FrameFeaturePrepareContext &context, const ShaderResources &shaders);

        std::variant<FrameError, HiZPyramidResult>
        BuildHiZPyramid(FrameGraphBuildContext &context,
                        GraphImageHandle        sceneDepth,
                        Extent2D                extent,
                        RenderDepthMode         depthMode,
                        HiZReductionMode        mode = HiZReductionMode::FARTHEST);

        std::variant<FrameError, GpuCullPassResult>
        BuildGpuCullPass(FrameGraphBuildContext           &context,
                         const Matrix4                    &viewProjection,
                         GraphImageHandle                  hiZImage,
                         Extent2D                          hiZExtent,
                         uint32_t                          hiZMipCount,
                         RenderDepthMode                   depthMode,
                         std::span<const GpuCullCandidate> candidates);

        bool IsHiZReady() const noexcept
        {
            return hiZShader.IsValid();
        }
        bool IsGpuCullReady() const noexcept
        {
            return cullShader.IsValid();
        }
        bool IsReady() const noexcept
        {
            return hiZShader.IsValid() && cullShader.IsValid();
        }

        void Reset();

    private:
        ShaderHandle  hiZShader;
        ShaderHandle  cullShader;
        SamplerHandle hiZSampler;
    };

} // namespace sky::aurora
