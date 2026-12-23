#include "VulkanGraphCompiler.h"

#include <VulkanConversion.h>
#include <VulkanDevice.h>
#include <algorithm>
#include <common/FrameObjectCache.h>
#include <common/RenderPassPlanner.h>
#include <rdg/VulkanDeviceFrameContext.h>

namespace sky::aurora {
    namespace {
        struct DynamicClearSubresource {
            VkExtent2D                extent{};
            bool                      isDepth = false;
            VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        };

        struct DynamicClearStep {
            uint32_t                             logicalPass = UINT32_MAX;
            VulkanBarriers                       before;
            std::vector<DynamicClearSubresource> clears;
            void                                 Encode(const VulkanDeviceFunctions &fn,
                                                        VkCommandBuffer              command,
                                                        VkQueryPool                  pool,
                                                        uint32_t                     querySlot) const noexcept
            {
                before.Encode(fn, command);
                const bool profiled = pool && querySlot != UINT32_MAX;
                if (profiled)
                    fn.vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, querySlot);
                for (const auto &sub : clears) {
                    VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
                    info.renderArea.extent    = sub.extent;
                    info.layerCount           = 1;
                    info.colorAttachmentCount = sub.isDepth ? 0 : 1;
                    info.pColorAttachments    = sub.isDepth ? nullptr : &sub.attachment;
                    info.pDepthAttachment     = sub.isDepth ? &sub.attachment : nullptr;
                    fn.vkCmdBeginRendering(command, &info);
                    fn.vkCmdEndRendering(command);
                }
                if (profiled)
                    fn.vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, querySlot + 1);
            }
        };

        struct DynamicSubpass {
            uint32_t                   logicalPass        = 0;
            VulkanDynamicLocalReadInfo localRead{};
            bool                       needsBarrierBefore = false;
            VkPipelineStageFlags2      barrierSrcStage    = 0;
            VkAccessFlags2             barrierSrcAccess   = 0;
            VkPipelineStageFlags2      barrierDstStage    = 0;
            VkAccessFlags2             barrierDstAccess   = 0;
            std::vector<VulkanDraw>    draws;
            VulkanFragmentRange        fragments;
        };

        // Contiguous subpass run sharing secondary vs inline execution inside one vkCmdBeginRendering.
        struct DynamicRenderSegment {
            uint32_t firstSubpass = 0;
            uint32_t subpassCount = 0;
            bool     isSecondary  = false;
        };

        struct DynamicRasterStep {
            VulkanBarriers                                               before;
            std::array<VkRenderingAttachmentInfo, MAX_COLOR_ATTACHMENTS> colors{};
            uint32_t                                                     colorCount = 0;
            VkRenderingAttachmentInfo                                    depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            VkExtent2D                                                   extent{};
            bool                                                         depthReadOnly           = false;
            bool                                                         requiresInline          = false;
            bool                                                         hasMemorylessAttachment = false;
            std::vector<DynamicSubpass>                                  subpasses;
            std::vector<DynamicRenderSegment>                            segments;
        };

        uint64_t HashLocalReadScope(const VulkanDynamicLocalReadInfo &info) noexcept
        {
            uint64_t h = 0x517cc1b727220a95ull;
            h          = detail::MixHash64(h, info.colorAttachmentCount);
            for (uint32_t i = 0; i < info.colorAttachmentCount; ++i) {
                h = detail::MixHash64(h, info.colorLocations[i]);
                h = detail::MixHash64(h, info.colorInputIndices[i]);
            }
            h = detail::MixHash64(h, info.hasDepthInputIndex ? 1ull : 0ull);
            h = detail::MixHash64(h, info.depthInputIndex);
            return h ? h : 1ull;
        }

        void EmitInterSegmentBarrier(const VulkanDeviceFunctions &fn, VkCommandBuffer command, const DynamicRasterStep &raster) noexcept
        {
            VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            if (raster.colorCount > 0) {
                barrier.srcStageMask |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
                barrier.srcAccessMask |= VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
                barrier.dstStageMask |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
                barrier.dstAccessMask |= VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            }
            if (raster.depth.imageView && !raster.depthReadOnly) {
                barrier.srcStageMask |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                barrier.srcAccessMask |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                barrier.dstStageMask |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                barrier.dstAccessMask |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            }
            if (!barrier.srcStageMask)
                return;
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.memoryBarrierCount = 1;
            dep.pMemoryBarriers    = &barrier;
            fn.vkCmdPipelineBarrier2(command, &dep);
        }

        class VulkanDynamicRenderingEncoder final : public VulkanFrameEncoder {
        public:
            explicit VulkanDynamicRenderingEncoder(std::shared_ptr<const IVulkanBindingBackend> backend) : bindingBackend(std::move(backend))
            {
            }

            void Encode(const VulkanDeviceFunctions    &fn,
                        VkCommandBuffer                 command,
                        CommandBuffer                  &rhi,
                        std::span<const VkCommandBuffer> fragments,
                        const VulkanFrameHeapBindState *heapBind = nullptr) noexcept override
            {
                const auto querySlotOf = [this](uint32_t logicalPass) { return QuerySlot(logicalPass); };
                for (const auto &step : steps) {
                    if (EncodeVulkanCommonStep<decltype(step), DynamicClearStep>(fn, command, rhi, *bindingBackend, heapBind, profilePool,
                                                                                 querySlotOf, step, encodeError)) {
                        if (encodeError)
                            return;
                        continue;
                    }
                    const auto &raster = std::get<DynamicRasterStep>(step);
                    raster.before.Encode(fn, command);
                    const bool singleSubpass = raster.subpasses.size() == 1;

                    // Fall back to a single inline segment when no segments were built or fragments are absent.
                    const DynamicRenderSegment fallbackSeg{0u, static_cast<uint32_t>(raster.subpasses.size()), false};
                    const bool                 usePlannedSegments = !raster.segments.empty() && !fragments.empty();
                    const auto                 segSpan            = usePlannedSegments ? std::span<const DynamicRenderSegment>(raster.segments)
                                                                                       : std::span<const DynamicRenderSegment>(&fallbackSeg, 1);

                    for (size_t segIdx = 0; segIdx < segSpan.size(); ++segIdx) {
                        if (segIdx > 0)
                            EmitInterSegmentBarrier(fn, command, raster);

                        const auto &seg            = segSpan[segIdx];
                        const bool  inlineCommands = !seg.isSecondary || raster.requiresInline || fragments.empty();
                        const bool  isFirstSeg     = segIdx == 0;
                        const bool  isLastSeg      = segIdx + 1 == segSpan.size();

                        const uint32_t singleQuerySlot =
                            (singleSubpass && inlineCommands) ? QuerySlot(raster.subpasses[0].logicalPass) : UINT32_MAX;
                        if (profilePool && singleQuerySlot != UINT32_MAX)
                            fn.vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, profilePool, singleQuerySlot);

                        std::array<VkRenderingAttachmentInfo, MAX_COLOR_ATTACHMENTS> segColors = raster.colors;
                        VkRenderingAttachmentInfo                                    segDepth  = raster.depth;
                        if (segSpan.size() > 1) {
                            for (uint32_t c = 0; c < raster.colorCount; ++c) {
                                if (!isFirstSeg)
                                    segColors[c].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                                if (!isLastSeg) {
                                    segColors[c].storeOp          = VK_ATTACHMENT_STORE_OP_STORE;
                                    segColors[c].resolveMode      = VK_RESOLVE_MODE_NONE;
                                    segColors[c].resolveImageView = VK_NULL_HANDLE;
                                }
                            }
                            if (segDepth.imageView) {
                                if (!isFirstSeg)
                                    segDepth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                                if (!isLastSeg) {
                                    if (!raster.depthReadOnly)
                                        segDepth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                                    segDepth.resolveMode      = VK_RESOLVE_MODE_NONE;
                                    segDepth.resolveImageView = VK_NULL_HANDLE;
                                }
                            }
                        }

                        VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
                        info.flags                = inlineCommands ? 0 : VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
                        info.renderArea.extent    = raster.extent;
                        info.layerCount           = 1;
                        info.colorAttachmentCount = raster.colorCount;
                        info.pColorAttachments    = raster.colorCount ? segColors.data() : nullptr;
                        info.pDepthAttachment     = segDepth.imageView ? &segDepth : nullptr;
                        fn.vkCmdBeginRendering(command, &info);
                        if (inlineCommands) {
                            bool mappingActive = false;
                            for (uint32_t s = seg.firstSubpass; s < seg.firstSubpass + seg.subpassCount; ++s) {
                                const auto &sub = raster.subpasses[s];
                                if (sub.needsBarrierBefore) {
                                    VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
                                    barrier.srcStageMask  = sub.barrierSrcStage;
                                    barrier.srcAccessMask = sub.barrierSrcAccess;
                                    barrier.dstStageMask  = sub.barrierDstStage;
                                    barrier.dstAccessMask = sub.barrierDstAccess;
                                    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                                    dep.dependencyFlags    = VK_DEPENDENCY_BY_REGION_BIT;
                                    dep.memoryBarrierCount = 1;
                                    dep.pMemoryBarriers    = &barrier;
                                    fn.vkCmdPipelineBarrier2(command, &dep);
                                }
#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
                                if (sub.localRead.enabled || mappingActive) {
                                    VkRenderingAttachmentLocationInfoKHR locInfo{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO_KHR};
                                    locInfo.colorAttachmentCount      = raster.colorCount;
                                    locInfo.pColorAttachmentLocations = raster.colorCount ? sub.localRead.colorLocations.data() : nullptr;
                                    fn.vkCmdSetRenderingAttachmentLocations(command, &locInfo);

                                    VkRenderingInputAttachmentIndexInfoKHR inInfo{VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO_KHR};
                                    inInfo.colorAttachmentCount         = raster.colorCount;
                                    inInfo.pColorAttachmentInputIndices = raster.colorCount ? sub.localRead.colorInputIndices.data() : nullptr;
                                    inInfo.pDepthInputAttachmentIndex   = sub.localRead.hasDepthInputIndex ? &sub.localRead.depthInputIndex : nullptr;
                                    fn.vkCmdSetRenderingInputAttachmentIndices(command, &inInfo);
                                    mappingActive = true;
                                }
#endif
                                const uint32_t subQuery = !singleSubpass ? QuerySlot(sub.logicalPass) : UINT32_MAX;
                                if (profilePool && subQuery != UINT32_MAX)
                                    fn.vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, profilePool, subQuery);
                                EncodeVulkanDraws(fn, command, *bindingBackend, raster.extent, sub.draws);
                                if (profilePool && subQuery != UINT32_MAX)
                                    fn.vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, profilePool, subQuery + 1);
                            }
                        } else {
                            for (uint32_t s = seg.firstSubpass; s < seg.firstSubpass + seg.subpassCount; ++s) {
                                const auto &sub = raster.subpasses[s];
                                if (sub.fragments.count > 0)
                                    fn.vkCmdExecuteCommands(command, sub.fragments.count, fragments.data() + sub.fragments.first);
                            }
                        }
                        fn.vkCmdEndRendering(command);
                        if (profilePool && singleQuerySlot != UINT32_MAX)
                            fn.vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, profilePool, singleQuerySlot + 1);
                    }
                }
                finalBarriers.Encode(fn, command);
            }

            void EncodeFragment(const VulkanDeviceFunctions &fn,
                                VkCommandBuffer              command,
                                const VulkanRasterPassPlan  &pass,
                                const VulkanEncodeTask      &task) const noexcept override
            {
                const auto    &raster    = std::get<DynamicRasterStep>(steps[pass.nativeScope]);
                const uint32_t subpass   = std::get<VulkanRenderingInheritance>(pass.inheritance).subpass;
                const uint32_t querySlot = QuerySlot(pass.logicalPass);
                if (profilePool && querySlot != UINT32_MAX && task.firstDraw == 0)
                    fn.vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, profilePool, querySlot);
                EncodeVulkanDraws(fn, command, *bindingBackend, raster.extent,
                                  std::span<const VulkanDraw>(raster.subpasses[subpass].draws).subspan(task.firstDraw, task.drawCount));
                if (profilePool && querySlot != UINT32_MAX && task.firstDraw + task.drawCount == raster.subpasses[subpass].draws.size())
                    fn.vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, profilePool, querySlot + 1);
            }

            std::shared_ptr<const IVulkanBindingBackend>                                                                           bindingBackend;
            std::vector<std::variant<VulkanTransferStep, DynamicRasterStep, VulkanComputeStep, VulkanCustomStep, DynamicClearStep>> steps;
            VulkanBarriers                                                                                                          finalBarriers;
        };

        class VulkanDynamicScopeEmitter final : public IVulkanScopeEmitter {
        public:
            VulkanDynamicScopeEmitter(VulkanDevice &device, std::shared_ptr<const IVulkanBindingBackend> backend)
                : device(device), bindingBackend(std::move(backend)), encoder(std::make_unique<VulkanDynamicRenderingEncoder>(bindingBackend))
            {
            }

            std::optional<FrameError> EmitTransfer(VulkanTransferStep &&step) override
            {
                encoder->steps.emplace_back(std::move(step));
                return {};
            }
            std::optional<FrameError> EmitCompute(VulkanComputeStep &&step) override
            {
                encoder->steps.emplace_back(std::move(step));
                return {};
            }
            std::optional<FrameError> EmitCustom(VulkanCustomStep &&step) override
            {
                encoder->steps.emplace_back(std::move(step));
                return {};
            }

            std::optional<FrameError> EmitClear(VulkanGraphResources &resources,
                                                const ClearImagePass &clear,
                                                uint32_t              logicalPass,
                                                uint64_t              /*deviceEpoch*/) override
            {
                auto            *image   = resources.images[clear.image.index];
                const auto      &desc    = image->GetDescriptor();
                const bool       isDepth = desc.format == PixelFormat::D32;
                DynamicClearStep step;
                step.logicalPass = clear.profileLabel.empty() ? UINT32_MAX : logicalPass;
                resources.ImageBarrier(clear.image.index, isDepth ? ImageLayout::DEPTH_STENCIL_ATTACHMENT : ImageLayout::COLOR_ATTACHMENT,
                                       step.before, clear.range);
                step.clears.reserve(static_cast<size_t>(clear.range.layers) * clear.range.levels);
                for (uint32_t layer = clear.range.baseLayer; layer < clear.range.baseLayer + clear.range.layers; ++layer) {
                    for (uint32_t mip = clear.range.baseLevel; mip < clear.range.baseLevel + clear.range.levels; ++mip) {
                        auto view = resources.AttachmentView(clear.image, {mip, layer});
                        if (auto *error = std::get_if<FrameError>(&view))
                            return std::move(*error);
                        DynamicClearSubresource sub;
                        sub.extent                 = {std::max(1u, desc.extent.width >> mip), std::max(1u, desc.extent.height >> mip)};
                        sub.isDepth                = isDepth;
                        sub.attachment.imageView   = std::get<VkImageView>(view);
                        sub.attachment.imageLayout = isDepth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                                                             : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                        sub.attachment.loadOp      = VK_ATTACHMENT_LOAD_OP_CLEAR;
                        sub.attachment.storeOp     = VK_ATTACHMENT_STORE_OP_STORE;
                        if (isDepth) {
                            sub.attachment.clearValue.depthStencil = {clear.depth, 0};
                        } else {
                            for (uint32_t c = 0; c < 4; ++c)
                                sub.attachment.clearValue.color.float32[c] = clear.color.color.float32[c];
                        }
                        step.clears.push_back(sub);
                    }
                }
                encoder->steps.emplace_back(std::move(step));
                return {};
            }

            std::optional<FrameError> EmitRenderPass(VulkanDeviceFrameContext &context,
                                                     const DeviceFrameLease   &lease,
                                                     VulkanGraphResources     &resources,
                                                     const FrameGraphData     &data,
                                                     const FrameGraphAnalysis &semantic,
                                                     const PlannedRenderPass  &rp,
                                                     VulkanCompiledFrame      &plan,
                                                     std::vector<uint32_t>    &rasterDrawCounts) override
            {
                const bool     hasLocalRead = device.GetCapability().supportsTileLocalRead;
                const uint32_t subpassCount = static_cast<uint32_t>(rp.subpasses.size());

                DynamicRasterStep step;
                step.extent     = {rp.extent.width, rp.extent.height};
                step.colorCount = rp.colorAttachmentCount;

                uint32_t                depthAttIdx = UINT32_MAX;
                std::optional<uint32_t> readOnlyDepthPhysical;
                for (uint32_t a = rp.colorAttachmentCount; a < rp.attachments.size(); ++a) {
                    if (rp.attachments[a].isDepth && !rp.attachments[a].isResolve) {
                        depthAttIdx = a;
                        if (rp.attachments[a].isReadOnly)
                            readOnlyDepthPhysical = resources.bindings.imageBacking[rp.attachments[a].image.index];
                        break;
                    }
                }
                for (const auto &sub : rp.subpasses) {
                    if (auto error = resources.RasterInputs(semantic.passResourceUses[sub.logicalPass], step.before, readOnlyDepthPhysical))
                        return std::move(*error);
                }

                std::vector<uint8_t> writtenAsColor(rp.colorAttachmentCount, 0u);
                for (const auto &sub : rp.subpasses)
                    for (const uint32_t cIdx : sub.colorAttachments)
                        if (cIdx != UINT32_MAX)
                            writtenAsColor[cIdx] = 1u;

                AttachmentFormat unionFormat{};
                unionFormat.numColors    = rp.colorAttachmentCount;
                unionFormat.sampleCount  = rp.samples;
                unionFormat.depthStencil = depthAttIdx != UINT32_MAX ? PixelFormat::D32 : PixelFormat::UNDEFINED;

                VulkanRenderingInheritance baseInheritance{};
                baseInheritance.colorAttachmentCount = rp.colorAttachmentCount;
                baseInheritance.samples              = FromSampleCount(rp.samples);
                baseInheritance.depthFormat          = depthAttIdx != UINT32_MAX ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_UNDEFINED;

                for (uint32_t u = 0; u < rp.colorAttachmentCount; ++u) {
                    const auto &pa    = rp.attachments[u];
                    auto       *image = resources.images[pa.image.index];
                    const auto &desc  = image->GetDescriptor();
                    if (desc.usage.TestBit(ImageUsageFlagBit::TRANSIENT))
                        step.hasMemorylessAttachment = true;
                    if (writtenAsColor[u] && !desc.usage.TestBit(ImageUsageFlagBit::RENDER_TARGET))
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Color attachment lacks RENDER_TARGET usage"};
                    if (pa.usedAsInput && !desc.usage.TestBit(ImageUsageFlagBit::INPUT_ATTACHMENT))
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Input attachment lacks INPUT_ATTACHMENT usage"};
                    auto vkView = resources.AttachmentView(pa.image, pa.view);
                    if (auto *error = std::get_if<FrameError>(&vkView))
                        return std::move(*error);

                    VkImageLayout layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
                    if (pa.usedAsInput)
                        layout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR;
#endif
                    resources.ImageBarrier(pa.image.index, layout, step.before, {pa.view.mip, 1, pa.view.layer, 1});

                    auto &info       = step.colors[u];
                    info             = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
                    info.imageView   = std::get<VkImageView>(vkView);
                    info.imageLayout = layout;
                    info.loadOp      = FromLoadOp(pa.load);
                    info.storeOp     = FromStoreOp(pa.store);
                    for (uint32_t c = 0; c < 4; ++c)
                        info.clearValue.color.float32[c] = pa.clear.color.float32[c];
                    unionFormat.colors[u]           = desc.format;
                    baseInheritance.colorFormats[u] = image->GetVkFormat();

                    if (subpassCount == 1) {
                        const auto &sub0 = rp.subpasses[0];
                        for (size_t i = 0; i < sub0.colorAttachments.size(); ++i) {
                            if (sub0.colorAttachments[i] == u && sub0.colorResolveAttachments[i] != UINT32_MAX) {
                                const auto &ra          = rp.attachments[sub0.colorResolveAttachments[i]];
                                auto        resolveView = resources.AttachmentView(ra.image, ra.view);
                                if (auto *error = std::get_if<FrameError>(&resolveView))
                                    return std::move(*error);
                                resources.ImageBarrier(ra.image.index, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, step.before,
                                                       {ra.view.mip, 1, ra.view.layer, 1});
                                info.resolveMode        = VK_RESOLVE_MODE_AVERAGE_BIT;
                                info.resolveImageView   = std::get<VkImageView>(resolveView);
                                info.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                            }
                        }
                    }
                }

                bool depthUsesLocalRead = false;
                if (depthAttIdx != UINT32_MAX) {
                    const auto &da    = rp.attachments[depthAttIdx];
                    auto       *depth = resources.images[da.image.index];
                    if (depth->GetDescriptor().usage.TestBit(ImageUsageFlagBit::TRANSIENT))
                        step.hasMemorylessAttachment = true;
                    if (!depth->GetDescriptor().usage.TestBit(ImageUsageFlagBit::DEPTH_STENCIL))
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Depth attachment lacks DEPTH_STENCIL usage"};
                    if (da.usedAsInput && !depth->GetDescriptor().usage.TestBit(ImageUsageFlagBit::INPUT_ATTACHMENT))
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Depth input attachment lacks INPUT_ATTACHMENT usage"};
                    auto depthView = resources.AttachmentView(da.image, da.view);
                    if (auto *error = std::get_if<FrameError>(&depthView))
                        return std::move(*error);

                    VkImageLayout vkDepthLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                    if (da.isReadOnly) {
                        vkDepthLayout      = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
                        step.depthReadOnly = true;
                    } else if (da.usedAsInput) {
#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
                        vkDepthLayout      = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR;
                        depthUsesLocalRead = true;
#endif
                    }
                    resources.ImageBarrier(da.image.index, vkDepthLayout, step.before, {da.view.mip, 1, da.view.layer, 1});
                    step.depth.imageView               = std::get<VkImageView>(depthView);
                    step.depth.imageLayout             = vkDepthLayout;
                    step.depth.loadOp                  = FromLoadOp(da.load);
                    step.depth.storeOp                 = (da.isReadOnly && device.HasStoreOpNone()) ? VK_ATTACHMENT_STORE_OP_NONE : FromStoreOp(da.store);
                    step.depth.clearValue.depthStencil = {da.depthClear, 0};

                    if (subpassCount == 1 && rp.subpasses[0].depthResolveAttachment != UINT32_MAX) {
                        const auto &ra           = rp.attachments[rp.subpasses[0].depthResolveAttachment];
                        auto        resolvedView = resources.AttachmentView(ra.image, ra.view);
                        if (auto *error = std::get_if<FrameError>(&resolvedView))
                            return std::move(*error);
                        resources.ImageBarrier(ra.image.index, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, step.before,
                                               {ra.view.mip, 1, ra.view.layer, 1});
                        step.depth.resolveMode        = ra.depthResolveMode == DepthResolveMode::MINIMUM ? VK_RESOLVE_MODE_MIN_BIT : VK_RESOLVE_MODE_MAX_BIT;
                        step.depth.resolveImageView   = std::get<VkImageView>(resolvedView);
                        step.depth.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                    }
                }

                VulkanInputAttachmentContext inputCtx{};
                inputCtx.dynamicLocalRead   = hasLocalRead;
                inputCtx.depthUsesLocalRead = depthUsesLocalRead;

                bool anyPriorColorWrite = false;
                bool anyPriorDepthWrite = false;
                step.subpasses.reserve(subpassCount);
                const uint32_t stepIndex = static_cast<uint32_t>(encoder->steps.size());
                for (uint32_t s = 0; s < subpassCount; ++s) {
                    const auto &plannedSub = rp.subpasses[s];
                    const auto &rasterPass = std::get<FrameRasterPass>(data.passes[plannedSub.logicalPass]);
                    const auto  subColors  = std::get<ResolvedRasterColors>(ResolveColorAttachments(rasterPass));

                    DynamicSubpass sub;
                    sub.logicalPass                    = plannedSub.logicalPass;
                    sub.localRead.colorAttachmentCount = rp.colorAttachmentCount;
                    sub.localRead.colorLocations.fill(VK_ATTACHMENT_UNUSED);
                    sub.localRead.colorInputIndices.fill(VK_ATTACHMENT_UNUSED);
                    bool subWritesColor = false;
                    for (uint32_t loc = 0; loc < plannedSub.colorAttachments.size(); ++loc) {
                        const uint32_t attIdx = plannedSub.colorAttachments[loc];
                        if (attIdx != UINT32_MAX) {
                            sub.localRead.colorLocations[attIdx] = loc;
                            subWritesColor                       = true;
                        }
                    }

                    bool hasInput = false;
                    for (uint32_t slot = 0; slot < plannedSub.inputAttachments.size(); ++slot) {
                        const uint32_t attIdx = plannedSub.inputAttachments[slot];
                        if (attIdx == UINT32_MAX)
                            continue;
                        hasInput = true;
                        if (rp.attachments[attIdx].isDepth) {
                            sub.localRead.hasDepthInputIndex = true;
                            sub.localRead.depthInputIndex    = slot;
                        } else {
                            sub.localRead.colorInputIndices[attIdx] = slot;
                        }
                    }

                    bool isIdentity = !hasInput;
                    if (isIdentity) {
                        for (uint32_t u = 0; u < rp.colorAttachmentCount; ++u) {
                            if (sub.localRead.colorLocations[u] != u) {
                                isIdentity = false;
                                break;
                            }
                        }
                    }
                    sub.localRead.enabled = !isIdentity;
                    if (sub.localRead.enabled && !device.HasDynamicRenderingLocalRead())
                        return FrameError{FrameErrorCode::UNSUPPORTED,
                                          "Dynamic rendering attachment remapping requires VK_KHR_dynamic_rendering_local_read"};

                    if (hasInput || plannedSub.hasColorLocalRead) {
                        VkPipelineStageFlags2 srcStage  = 0;
                        VkAccessFlags2        srcAccess = 0;
                        VkPipelineStageFlags2 dstStage  = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                        VkAccessFlags2        dstAccess = VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT;
                        if (anyPriorColorWrite || plannedSub.hasColorLocalRead) {
                            srcStage |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
                            srcAccess |= VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
                        }
                        if (anyPriorDepthWrite && sub.localRead.hasDepthInputIndex) {
                            srcStage |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                            srcAccess |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                        }
                        if (plannedSub.hasColorLocalRead) {
                            dstStage |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
                            dstAccess |= VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
                        }
                        if (srcStage) {
                            sub.needsBarrierBefore = true;
                            sub.barrierSrcStage    = srcStage;
                            sub.barrierSrcAccess   = srcAccess;
                            sub.barrierDstStage    = dstStage;
                            sub.barrierDstAccess   = dstAccess;
                        }
                    }

                    if (sub.localRead.enabled || sub.needsBarrierBefore)
                        step.requiresInline = true;

                    VulkanDynamicDrawScope drawScope{};
                    drawScope.unionFormat   = unionFormat;
                    drawScope.localRead     = sub.localRead;
                    drawScope.scopeIdentity = sub.localRead.enabled ? HashLocalReadScope(sub.localRead) : 0;

                    auto draws = ResolveVulkanDraws(device, context, lease, resources, *bindingBackend, rasterPass, subColors, step.extent, nullptr,
                                                    &drawScope, &inputCtx);
                    if (auto *error = std::get_if<FrameError>(&draws))
                        return std::move(*error);
                    sub.draws = std::move(std::get<std::vector<VulkanDraw>>(draws));

                    if (subWritesColor)
                        anyPriorColorWrite = true;
                    if (plannedSub.depthAttachment != UINT32_MAX && !plannedSub.depthReadOnly)
                        anyPriorDepthWrite = true;

                    auto inheritance    = baseInheritance;
                    inheritance.subpass = s;
                    plan.rasterPasses.push_back({plannedSub.logicalPass, stepIndex, inheritance});
                    step.subpasses.push_back(std::move(sub));
                }

                for (const auto &sub : step.subpasses)
                    rasterDrawCounts.push_back(step.requiresInline ? 0u : static_cast<uint32_t>(sub.draws.size()));
                encoder->steps.emplace_back(std::move(step));
                return {};
            }

            void FinalizeFragments(VulkanCompiledFrame                 &plan,
                                   std::span<const VulkanFragmentRange> initialRanges,
                                   std::vector<uint32_t>               &rasterDrawCounts,
                                   VulkanDeviceFrameContext            &context) override
            {
                std::vector<VulkanFragmentRange> ranges(initialRanges.begin(), initialRanges.end());

                // Only steps with memoryless attachments must stay a single inline scope; DRAM-backed steps split cleanly into segments.
                bool needsReplan = false;
                for (size_t sIdx = 0; sIdx < encoder->steps.size(); ++sIdx) {
                    auto *step = std::get_if<DynamicRasterStep>(&encoder->steps[sIdx]);
                    if (!step || step->requiresInline || !step->hasMemorylessAttachment || step->subpasses.size() <= 1)
                        continue;
                    bool anySecondary      = false;
                    bool anyNonEmptyInline = false;
                    for (size_t i = 0; i < plan.rasterPasses.size(); ++i) {
                        if (plan.rasterPasses[i].nativeScope != sIdx)
                            continue;
                        const uint32_t sub = std::get<VulkanRenderingInheritance>(plan.rasterPasses[i].inheritance).subpass;
                        if (ranges[i].count > 0)
                            anySecondary = true;
                        else if (!step->subpasses[sub].draws.empty())
                            anyNonEmptyInline = true;
                    }
                    if (anySecondary && anyNonEmptyInline) {
                        step->requiresInline = true;
                        needsReplan          = true;
                        for (size_t i = 0; i < plan.rasterPasses.size(); ++i)
                            if (plan.rasterPasses[i].nativeScope == sIdx)
                                rasterDrawCounts[i] = 0u;
                    }
                }
                if (needsReplan) {
                    plan.encodeTasks.clear();
                    ranges = PlanVulkanDrawChunks(plan, rasterDrawCounts, context.GetParallelWorkerCount(), context.GetMaxRecordings());
                }

                for (size_t i = 0; i < plan.rasterPasses.size(); ++i) {
                    auto      &step               = std::get<DynamicRasterStep>(encoder->steps[plan.rasterPasses[i].nativeScope]);
                    const auto sub                = std::get<VulkanRenderingInheritance>(plan.rasterPasses[i].inheritance).subpass;
                    step.subpasses[sub].fragments = ranges[i];
                }

                // Partition each DynamicRasterStep into maximal contiguous secondary vs inline execution segments.
                for (auto &variantStep : encoder->steps) {
                    auto *step = std::get_if<DynamicRasterStep>(&variantStep);
                    if (!step || step->subpasses.empty())
                        continue;
                    step->segments.clear();
                    if (step->requiresInline) {
                        step->segments.push_back({0u, static_cast<uint32_t>(step->subpasses.size()), false});
                        continue;
                    }
                    bool segHasNonEmpty = false;
                    for (uint32_t s = 0; s < static_cast<uint32_t>(step->subpasses.size()); ++s) {
                        const bool subSecondary = step->subpasses[s].fragments.count > 0;
                        const bool subEmpty     = !subSecondary && step->subpasses[s].draws.empty();
                        if (step->segments.empty()) {
                            step->segments.push_back({s, 1u, subSecondary});
                            segHasNonEmpty = !subEmpty;
                            continue;
                        }
                        if (subEmpty) {
                            ++step->segments.back().subpassCount;
                        } else if (!segHasNonEmpty) {
                            step->segments.back().isSecondary = subSecondary;
                            ++step->segments.back().subpassCount;
                            segHasNonEmpty = true;
                        } else if (step->segments.back().isSecondary == subSecondary) {
                            ++step->segments.back().subpassCount;
                        } else {
                            step->segments.push_back({s, 1u, subSecondary});
                            segHasNonEmpty = true;
                        }
                    }
                }
            }

            std::unique_ptr<VulkanFrameEncoder> Finish(VulkanBarriers &&finalBarriers) override
            {
                encoder->finalBarriers = std::move(finalBarriers);
                uint32_t barriers      = encoder->finalBarriers.Count();
                for (const auto &step : encoder->steps) {
                    barriers += std::visit(
                        [](const auto &s) -> uint32_t {
                            uint32_t count = s.before.Count();
                            if constexpr (std::is_same_v<std::decay_t<decltype(s)>, DynamicRasterStep>) {
                                for (const auto &sub : s.subpasses)
                                    if (sub.needsBarrierBefore)
                                        ++count;
                                if (s.segments.size() > 1)
                                    count += static_cast<uint32_t>(s.segments.size() - 1);
                            }
                            return count;
                        },
                        step);
                }
                encoder->totalBarrierCount = barriers;
                return std::move(encoder);
            }

        private:
            VulkanDevice                                   &device;
            std::shared_ptr<const IVulkanBindingBackend>    bindingBackend;
            std::unique_ptr<VulkanDynamicRenderingEncoder>  encoder;
        };
    } // namespace

    std::unique_ptr<IVulkanScopeEmitter> CreateVulkanDynamicScopeEmitter(VulkanDevice                                &device,
                                                                         std::shared_ptr<const IVulkanBindingBackend> bindingBackend)
    {
        return std::make_unique<VulkanDynamicScopeEmitter>(device, std::move(bindingBackend));
    }
} // namespace sky::aurora
