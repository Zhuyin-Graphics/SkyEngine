#pragma once

#include "VulkanFrameCompiler.h"
#include "VulkanGraphResources.h"

#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace sky::aurora {
    // Abstracts Vulkan rendering-scope lowering (DynamicRendering vs RenderPass2) for VulkanGraphCompiler.
    class IVulkanScopeEmitter {
    public:
        virtual ~IVulkanScopeEmitter() = default;

        virtual std::optional<FrameError> EmitTransfer(VulkanTransferStep &&step) = 0;
        virtual std::optional<FrameError> EmitCompute(VulkanComputeStep &&step)   = 0;
        virtual std::optional<FrameError> EmitClear(VulkanGraphResources &resources, const ClearImagePass &clear, uint32_t logicalPass) = 0;
        virtual std::optional<FrameError> EmitRenderPass(VulkanFrameContext       &ctx,
                                                         BackendFrameSlot          slot,
                                                         VulkanGraphResources     &resources,
                                                         const FrameGraphData     &data,
                                                         const FrameGraphAnalysis &semantic,
                                                         const PlannedRenderPass  &rp,
                                                         VulkanCompiledFrame      &plan,
                                                         std::vector<uint32_t>    &rasterDrawCounts) = 0;

        virtual void FinalizeFragments(VulkanCompiledFrame                 &plan,
                                       std::span<const VulkanFragmentRange> ranges,
                                       std::vector<uint32_t>               &rasterDrawCounts,
                                       VulkanFrameContext                  &ctx) = 0;

        virtual std::unique_ptr<VulkanFrameEncoder> Finish(VulkanBarriers &&finalBarriers) = 0;
    };

    std::unique_ptr<IVulkanScopeEmitter> CreateVulkanDynamicScopeEmitter(VulkanDevice &device, bool bindlessEnabled);
    std::unique_ptr<IVulkanScopeEmitter> CreateVulkanRenderPassScopeEmitter(VulkanDevice &device, bool bindlessEnabled);
} // namespace sky::aurora
