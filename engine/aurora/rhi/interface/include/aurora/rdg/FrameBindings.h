//
// Created on 2026/10/27.
//

#pragma once

#include <aurora/rdg/FrozenFrameGraph.h>
#include <functional>

namespace sky::aurora {

    struct RasterBindingDraft {
        std::vector<RasterUniformBinding> uniforms;
        std::vector<RasterUniformBinding> storage;
        std::vector<RasterImageBinding>   images;
        std::vector<RasterImageBinding>   inputAttachments;
        std::vector<RasterSamplerBinding> samplers;
    };
    struct ComputeBindingDraft {
        std::vector<FrameBufferBinding>   buffers;
        std::vector<FrameImageBinding>    images;
        std::vector<RasterSamplerBinding> samplers;
    };
    struct FrameBindingGroupLess {
        bool operator()(const FrameBindingGroup *, const FrameBindingGroup *) const noexcept;
    };
    struct FrameBindingGroupHash {
        size_t operator()(const FrameBindingGroup *group) const noexcept
        {
            return group ? static_cast<size_t>(group->GetHash()) : 0u;
        }
    };
    struct FrameBindingGroupEqual {
        bool operator()(const FrameBindingGroup *, const FrameBindingGroup *) const noexcept;
    };

    FrameOperationResult SetRasterBindings(RasterDraw &, const ShaderReflection &, RasterBindingDraft);
    std::variant<FrameError, FrameBindingGroupUse>
                              FreezeRasterBindingGroup(ShaderHandle, const ShaderReflection &, uint32_t set, RasterBindingDraft);
    FrameOperationResult      SetComputeBindings(FrameComputePass &, ComputeBindingDraft);
    std::optional<FrameError> ValidateBindingGroups(ShaderHandle, const FrameBindingGroups &) noexcept;
    // Resolved values are compilation-local; validate group shape before using them.
    RasterBindingDraft  ResolveRasterBindings(const RasterDraw &);
    ComputeBindingDraft ResolveComputeBindings(const FrameComputePass &);

    // Requires successful graph analysis. RGBA32F sampling is conservative across overlapping active stages;
    // reflection does not yet identify individual image/sampler pairs.
    std::optional<FrameError>
    ValidateFrameFormatFeatures(const FrameGraphData &, const FrameGraphAnalysis &, const std::function<PixelFormatFeatureFlags(PixelFormat)> &) noexcept;

} // namespace sky::aurora
