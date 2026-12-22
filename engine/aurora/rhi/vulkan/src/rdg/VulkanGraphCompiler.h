#pragma once

#include "VulkanBindingBackend.h"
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
        virtual std::optional<FrameError> EmitCustom(VulkanCustomStep &&step)     = 0;
        virtual std::optional<FrameError> EmitClear(VulkanGraphResources &resources,
                                                    const ClearImagePass &clear,
                                                    uint32_t              logicalPass,
                                                    uint64_t              deviceEpoch) = 0;
        virtual std::optional<FrameError> EmitRenderPass(VulkanDeviceFrameContext &context,
                                                         const DeviceFrameLease   &lease,
                                                         VulkanGraphResources     &resources,
                                                         const FrameGraphData     &data,
                                                         const FrameGraphAnalysis &semantic,
                                                         const PlannedRenderPass  &rp,
                                                         VulkanCompiledFrame      &plan,
                                                         std::vector<uint32_t>    &rasterDrawCounts) = 0;

        virtual void FinalizeFragments(VulkanCompiledFrame                 &plan,
                                       std::span<const VulkanFragmentRange> ranges,
                                       std::vector<uint32_t>               &rasterDrawCounts,
                                       VulkanDeviceFrameContext            &context) = 0;

        virtual std::unique_ptr<VulkanFrameEncoder> Finish(VulkanBarriers &&finalBarriers) = 0;
    };

    std::unique_ptr<IVulkanScopeEmitter> CreateVulkanDynamicScopeEmitter(VulkanDevice                                &device,
                                                                         std::shared_ptr<const IVulkanBindingBackend> bindingBackend);
    std::unique_ptr<IVulkanScopeEmitter> CreateVulkanRenderPassScopeEmitter(VulkanDevice                                &device,
                                                                            std::shared_ptr<const IVulkanBindingBackend> bindingBackend);
} // namespace sky::aurora
