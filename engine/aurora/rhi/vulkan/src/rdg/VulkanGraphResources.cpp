#include "VulkanGraphResources.h"
#include "VulkanBindlessTable.h"
#include "VulkanFrameContext.h"
#include "VulkanFramebufferCache.h"
#include "VulkanSync.h"

#include <aurora/rdg/FrameBindings.h>
#include <common/BindingGroupCache.h>

#include <VulkanConversion.h>
#include <VulkanDevice.h>
#include <VulkanInstance.h>
#include <VulkanSampler.h>
#include <VulkanShader.h>
#include <algorithm>
#include <core/template/SmallVector.h>
#include <map>
#include <rdg/VulkanRenderBackend.h>

namespace sky::aurora {
    static_assert(sizeof(CmdDrawLinear) == sizeof(VkDrawIndirectCommand));
    static_assert(sizeof(CmdDrawIndexed) == sizeof(VkDrawIndexedIndirectCommand));
    static_assert(sizeof(CmdDispatch) == sizeof(VkDispatchIndirectCommand));
    namespace {
        VulkanResourceAccess BufferAccess(CopyBufferState state)
        {
            switch (state) {
            case CopyBufferState::HOST_WRITE: return {VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT};
            case CopyBufferState::HOST_READ: return {VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT};
            case CopyBufferState::COPY_SOURCE: return {VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT};
            case CopyBufferState::COPY_DESTINATION: return {VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT};
            case CopyBufferState::RASTER_READ:
                return {VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_UNIFORM_READ_BIT |
                            VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
            case CopyBufferState::SHADER_READ:
                return {VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
            case CopyBufferState::UNORDERED_ACCESS:
                return {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
            default: return {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
            }
        }
        VulkanResourceAccess ImageAccess(VkImageLayout state)
        {
            switch (state) {
            case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
                return {VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT};
            case VK_IMAGE_LAYOUT_GENERAL:
                return {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                                                                  VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                                                                  VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT};
            case VK_IMAGE_LAYOUT_UNDEFINED: return {VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE};
            case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
                return {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
            case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return {VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT};
            case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return {VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT};
            case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
                // The same layout can contain fixed-function depth resolve writes at COLOR_ATTACHMENT_OUTPUT.
                return {VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
            case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
                return {VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                            VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
                            VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT};
#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
            case VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR:
                return {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                            VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT};
#endif
            default: return {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
            }
        }
        bool ImageBoundary(ImageLayout state)
        {
            return state == ImageLayout::SHADER_READ_ONLY || state == ImageLayout::UNDEFINED || state == ImageLayout::GENERAL ||
                   state == ImageLayout::COLOR_ATTACHMENT || state == ImageLayout::TRANSFER_SRC || state == ImageLayout::TRANSFER_DST ||
                   state == ImageLayout::DEPTH_STENCIL_ATTACHMENT || state == ImageLayout::DEPTH_STENCIL_READ_ONLY || state == ImageLayout::PRESENT;
        }
        BackendSamplerDesc ToBackendSamplerDesc(const Sampler::Descriptor &d) noexcept
        {
            BackendSamplerDesc out{};
            out.magFilter        = d.magFilter;
            out.minFilter        = d.minFilter;
            out.mipmapMode       = d.mipmapMode;
            out.addressModeU     = d.addressModeU;
            out.addressModeV     = d.addressModeV;
            out.addressModeW     = d.addressModeW;
            out.minLod           = d.minLod;
            out.maxLod           = d.maxLod;
            out.maxAnisotropy    = d.maxAnisotropy;
            out.anisotropyEnable = d.anisotropyEnable;
            return out;
        }
        struct VulkanGraphicsBindState {
            VkPipelineLayout layout = VK_NULL_HANDLE;
            struct BoundSet {
                VkDescriptorSet descriptor = VK_NULL_HANDLE;
                const uint32_t *offsets    = nullptr;
                uint32_t        offsetCnt  = 0;
            };
            std::array<BoundSet, MAX_SHADER_SETS> sets{};
            bool                                  boundBindlessSet = false;
        };
    } // namespace
    FrameError VulkanFrameError(VkResult error, FrameErrorCode phase) noexcept
    {
        const auto code = error == VK_ERROR_DEVICE_LOST                                                    ? GpuErrorCode::DEVICE_LOST
                          : error == VK_ERROR_OUT_OF_HOST_MEMORY || error == VK_ERROR_OUT_OF_DEVICE_MEMORY ? GpuErrorCode::OUT_OF_MEMORY
                                                                                                           : GpuErrorCode::NATIVE_ERROR;
        return {phase, {}, {code, error}};
    }
    void VulkanBarriers::FinalizeForDevice(const VulkanDevice &device, VkDependencyFlags depFlags)
    {
        if (device.IsSynchronization2Enabled() || (memory.empty() && buffers.empty() && images.empty())) {
            sync1Cache.Clear();
            sync1Cache.dependencyFlags = depFlags;
            return;
        }
        VkDependencyInfo info{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        info.dependencyFlags          = depFlags;
        info.memoryBarrierCount       = static_cast<uint32_t>(memory.size());
        info.pMemoryBarriers          = memory.data();
        info.bufferMemoryBarrierCount = static_cast<uint32_t>(buffers.size());
        info.pBufferMemoryBarriers    = buffers.data();
        info.imageMemoryBarrierCount  = static_cast<uint32_t>(images.size());
        info.pImageMemoryBarriers     = images.data();
        VulkanSync::TranslateDependencyInfo(info, sync1Cache, device.HasGeometryShader(), device.HasTessellationShader());
    }
    void VulkanBarriers::Encode(const VulkanDevice &device, VkCommandBuffer command) const noexcept
    {
        if (memory.empty() && buffers.empty() && images.empty())
            return;
        VkDependencyInfo info{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        info.dependencyFlags          = sync1Cache.dependencyFlags;
        info.memoryBarrierCount       = static_cast<uint32_t>(memory.size());
        info.pMemoryBarriers          = memory.data();
        info.bufferMemoryBarrierCount = static_cast<uint32_t>(buffers.size());
        info.pBufferMemoryBarriers    = buffers.data();
        info.imageMemoryBarrierCount  = static_cast<uint32_t>(images.size());
        info.pImageMemoryBarriers     = images.data();
        VulkanSync::CmdPipelineBarrierCached(device, command, info, sync1Cache);
    }
    void VulkanTransferStep::Encode(const VulkanDevice &device, VkCommandBuffer command, VkQueryPool pool, uint32_t querySlot) const noexcept
    {
        before.Encode(device, command);
        const auto &fn       = device.GetDeviceFn();
        const bool  profiled = pool && querySlot != UINT32_MAX;
        if (profiled)
            fn.vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, querySlot);
        if (!image)
            fn.vkCmdCopyBuffer(command, source, destination, 1, &bufferRegion);
        else if (source)
            fn.vkCmdCopyBufferToImage(command, source, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &imageRegion);
        else
            fn.vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, destination, 1, &imageRegion);
        if (profiled)
            fn.vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, querySlot + 1);
    }
    void VulkanGraphResources::ClearFrameState() noexcept
    {
        bindingGroups.clear();
        buffers.clear();
        images.clear();
        bufferStates.clear();
        for (auto &states : imageStates) {
            states.clear();
        }
        aliasBufferPreds.clear();
        aliasImagePreds.clear();
        aliasBufferActivated.clear();
        aliasImageActivated.clear();
        bindings        = {};
        data            = nullptr;
        resolvedHandles = nullptr;
    }
    void VulkanGraphResources::Reset(const FrameGraphData &dataIn, const ResolvedFrameGraphHandles &resolvedIn) noexcept
    {
        ClearFrameState();
        data                    = &dataIn;
        resolvedHandles         = &resolvedIn;
        bindingGroupCacheHits   = 0;
        bindingGroupCacheMisses = 0;
        nativeObjectsCreated    = 0;
    }
    std::optional<FrameError>
    VulkanGraphResources::Resolve(const FrameGraphAnalysis &analysis, bool allowDepthStencilResolve, const FrameTransientAcquireHints *hints)
    {
        const auto &graphData = *data;
        if (auto error = ValidateFrameFormatFeatures(graphData, analysis, [&](PixelFormat format) { return device.GetFormatFeatureFlags(format); }))
            return error;
        for (auto index : analysis.livePasses) {
            const auto *raster = std::get_if<FrameRasterPass>(&graphData.passes[index]);
            if (!raster || !raster->depth || !raster->depth->resolve)
                continue;
            if (!allowDepthStencilResolve)
                return FrameError{FrameErrorCode::UNSUPPORTED, "Depth/stencil resolve is unavailable on active Vulkan configuration"};
            const auto supportedModes = device.GetSupportedDepthResolveModes();
            const auto mode           = raster->depth->resolve->mode == DepthResolveMode::MINIMUM ? VK_RESOLVE_MODE_MIN_BIT : VK_RESOLVE_MODE_MAX_BIT;
            if (!(supportedModes & mode))
                return FrameError{FrameErrorCode::UNSUPPORTED, "Depth resolve mode is unavailable"};
        }
        for (auto index : analysis.usedImages) {
            auto desc = graphData.images[index].descriptor;
            if (hints && index < hints->transientInputAttachmentImages.size() && hints->transientInputAttachmentImages[index])
                desc.usage |= ImageUsageFlagBit::INPUT_ATTACHMENT;
            if (desc.samples == SampleCount::X1 && desc.format != PixelFormat::R8_UNORM && desc.format != PixelFormat::R16_SFLOAT &&
                desc.format != PixelFormat::RG16_SFLOAT && desc.format != PixelFormat::RG32_SFLOAT &&
                desc.format != PixelFormat::RGBA16_SFLOAT && desc.format != PixelFormat::RGBA32_SFLOAT &&
                desc.format != PixelFormat::R32_SFLOAT && !(desc.format == PixelFormat::D32 && desc.usage.TestBit(ImageUsageFlagBit::SAMPLED)))
                continue;
            VkImageFormatProperties properties{};
            const auto              status = device.GetImageFormatProperties2D(FromPixelFormat(desc.format), FromImageUsageFlags(desc.usage), properties);
            if (status == VK_ERROR_FORMAT_NOT_SUPPORTED)
                return FrameError{FrameErrorCode::UNSUPPORTED, "Image format/usage combination is unavailable"};
            if (status != VK_SUCCESS)
                return VulkanFrameError(status, FrameErrorCode::COMPILE_FAILED);
            if (!(properties.sampleCounts & FromSampleCount(desc.samples)) || desc.extent.width > properties.maxExtent.width ||
                desc.extent.height > properties.maxExtent.height || desc.arrayLayers > properties.maxArrayLayers ||
                desc.mipLevels > properties.maxMipLevels)
                return FrameError{FrameErrorCode::UNSUPPORTED, "Image exceeds device format limits"};
        }
        const auto     beforeStats = device.GetTransientPool().GetStats();
        const uint64_t beforeAlloc = beforeStats.allocations + beforeStats.heapAllocations;
        auto           allocated   = device.GetTransientPool().Acquire(graphData, analysis, hints, resolvedHandles);
        if (auto *error = std::get_if<FrameError>(&allocated))
            return std::move(*error);
        const auto     afterStats = device.GetTransientPool().GetStats();
        const uint64_t afterAlloc = afterStats.allocations + afterStats.heapAllocations;
        if (afterAlloc > beforeAlloc) {
            nativeObjectsCreated += static_cast<uint32_t>(afterAlloc - beforeAlloc);
        }
        bindings = std::move(std::get<FrameResourceBindings>(allocated));
        buffers.resize(graphData.buffers.size());
        bufferStates.resize(graphData.buffers.size());
        images.resize(graphData.images.size());
        if (imageStates.size() < graphData.images.size()) {
            imageStates.resize(graphData.images.size());
        }
        aliasBufferPreds.assign(graphData.buffers.size(), {});
        aliasImagePreds.assign(graphData.images.size(), {});
        aliasBufferActivated.assign(graphData.buffers.size(), 0);
        aliasImageActivated.assign(graphData.images.size(), 0);
        for (const auto &dep : bindings.heapAliasDependencies) {
            const uint32_t prevPhys = dep.prevIsImage ? bindings.imageBacking[dep.prevResource] : bindings.bufferBacking[dep.prevResource];
            const uint32_t nextPhys = dep.nextIsImage ? bindings.imageBacking[dep.nextResource] : bindings.bufferBacking[dep.nextResource];
            if (dep.nextIsImage)
                aliasImagePreds[nextPhys].push_back({dep.prevIsImage, prevPhys});
            else
                aliasBufferPreds[nextPhys].push_back({dep.prevIsImage, prevPhys});
        }
        for (auto i : analysis.usedBuffers) {
            const auto &input = graphData.buffers[i];
            if (!bindings.buffers[i] || bindings.buffers[i]->GetDevice() != &device || bindings.buffers[i]->GetSize() != input.size)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            auto      *buffer = static_cast<VulkanBuffer *>(bindings.buffers[i].Get());
            const bool host   = input.initial == CopyBufferState::HOST_READ || input.initial == CopyBufferState::HOST_WRITE ||
                              input.final == CopyBufferState::HOST_READ || input.final == CopyBufferState::HOST_WRITE;
            if (host && !buffer->IsHostCoherent())
                return FrameError{FrameErrorCode::UNSUPPORTED};
            buffers[i]      = buffer;
            bufferStates[i] = BufferAccess(input.initial);
        }
        for (auto i : analysis.usedImages) {
            const auto &input = graphData.images[i];
            if (!bindings.images[i] || bindings.images[i]->GetDevice() != &device)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            auto *image = static_cast<VulkanImage *>(bindings.images[i].Get());
            if (!image->IsOwned() && !bindings.images[i].IsBorrowed())
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            const auto &actual = image->GetDescriptor();
            const auto &desc   = i < bindings.effectiveImageDescriptors.size() ? bindings.effectiveImageDescriptors[i] : input.descriptor;
            if (!IsSameImageStorage(desc, actual))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            if (input.descriptor.usage.TestBit(ImageUsageFlagBit::TRANSIENT))
                return FrameError{FrameErrorCode::UNSUPPORTED};
            auto validUsage = [&](ImageLayout state) {
                return state == ImageLayout::SHADER_READ_ONLY          ? desc.usage.TestBit(ImageUsageFlagBit::SAMPLED)
                       : state == ImageLayout::COLOR_ATTACHMENT        ? desc.usage.TestBit(ImageUsageFlagBit::RENDER_TARGET)
                       : state == ImageLayout::DEPTH_STENCIL_ATTACHMENT || state == ImageLayout::DEPTH_STENCIL_READ_ONLY
                           ? desc.usage.TestBit(ImageUsageFlagBit::DEPTH_STENCIL)
                       : state == ImageLayout::TRANSFER_SRC ? desc.usage.TestBit(ImageUsageFlagBit::TRANSFER_SRC)
                       : state == ImageLayout::TRANSFER_DST ? desc.usage.TestBit(ImageUsageFlagBit::TRANSFER_DST)
                                                            : true;
            };
            const auto count = desc.mipLevels * desc.arrayLayers;
            for (uint32_t subresource = 0; subresource < count; ++subresource) {
                if (!ImageBoundary(input.initial.At(subresource)) || !ImageBoundary(input.final.At(subresource)))
                    return FrameError{FrameErrorCode::UNSUPPORTED};
                if (!validUsage(input.initial.At(subresource)) || !validUsage(input.final.At(subresource)))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            }
            images[i] = image;
            if (bindings.imageBacking[i] == i) {
                imageStates[i].clear();
                imageStates[i].reserve(count);
                for (uint32_t subresource = 0; subresource < count; ++subresource)
                    imageStates[i].push_back(FromImageLayout(input.initial.At(subresource)));
            }
        }
        return {};
    }
    VulkanResourceAccess VulkanGraphResources::ActivateAliasedResource(uint32_t                                   physical,
                                                                       std::vector<uint8_t>                      &activated,
                                                                       const std::vector<std::vector<AliasPred>> &preds,
                                                                       VulkanBarriers                            &out)
    {
        if (activated[physical] || preds[physical].empty())
            return {};
        activated[physical]             = 1;
        VkPipelineStageFlags2 srcStage  = VK_PIPELINE_STAGE_2_NONE;
        VkAccessFlags2        srcAccess = VK_ACCESS_2_NONE;
        for (const auto &pred : preds[physical]) {
            if (pred.isImage) {
                for (const auto state : imageStates[pred.physical]) {
                    const auto acc = ImageAccess(state);
                    srcStage |= acc.stage;
                    srcAccess |= acc.access;
                }
            } else {
                srcStage |= bufferStates[pred.physical].stage;
                srcAccess |= bufferStates[pred.physical].access;
            }
        }
        if (srcStage == VK_PIPELINE_STAGE_2_NONE) {
            srcStage  = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            srcAccess = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        }
        VkMemoryBarrier2 mem{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mem.srcStageMask  = srcStage;
        mem.srcAccessMask = srcAccess;
        mem.dstStageMask  = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mem.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        out.memory.push_back(mem);
        return {srcStage, srcAccess};
    }
    VulkanResourceAccess VulkanGraphResources::ActivateAliasedBuffer(uint32_t index, VulkanBarriers &out)
    {
        return ActivateAliasedResource(bindings.bufferBacking[index], aliasBufferActivated, aliasBufferPreds, out);
    }
    VulkanResourceAccess VulkanGraphResources::ActivateAliasedImage(uint32_t index, VulkanBarriers &out)
    {
        return ActivateAliasedResource(bindings.imageBacking[index], aliasImageActivated, aliasImagePreds, out);
    }
    void VulkanGraphResources::BufferBarrier(
        uint32_t index, CopyBufferState target, VulkanBarriers &out, VkPipelineStageFlags2 stages, VkAccessFlags2 access)
    {
        const auto             aliasSrc = ActivateAliasedBuffer(index, out);
        index                           = bindings.bufferBacking[index];
        const auto             from     = bufferStates[index];
        const auto             to       = BufferAccess(target);
        VkBufferMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
        barrier.srcStageMask        = from.stage | aliasSrc.stage;
        barrier.srcAccessMask       = from.access | aliasSrc.access;
        barrier.dstStageMask        = stages ? stages : to.stage;
        barrier.dstAccessMask       = access ? access : to.access;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer                                            = buffers[index]->GetNativeHandle();
        barrier.size                                              = VK_WHOLE_SIZE;
        out.buffers.push_back(barrier);
        bufferStates[index] = {barrier.dstStageMask, barrier.dstAccessMask};
    }
    void VulkanGraphResources::SetImageState(uint32_t index, uint32_t subresource, ImageLayout state)
    {
        imageStates[bindings.imageBacking[index]][subresource] = FromImageLayout(state);
    }
    void VulkanGraphResources::ImageBarrier(uint32_t index, VkImageLayout target, VulkanBarriers &out, const ImageSubRange &range)
    {
        const auto  aliasSrc = ActivateAliasedImage(index, out);
        index                = bindings.imageBacking[index];
        const auto &desc     = images[index]->GetDescriptor();
        auto       &states   = imageStates[index];
        for (uint32_t layer = range.baseLayer; layer < range.baseLayer + range.layers; ++layer) {
            for (uint32_t mip = range.baseLevel; mip < range.baseLevel + range.levels;) {
                const auto old   = states[layer * desc.mipLevels + mip];
                const auto first = mip++;
                while (mip < range.baseLevel + range.levels && states[layer * desc.mipLevels + mip] == old)
                    ++mip;
                if (old == target &&
                    (target == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL || target == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL))
                    continue;
                const auto            from = ImageAccess(old), to = ImageAccess(target);
                VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                barrier.srcStageMask        = from.stage | aliasSrc.stage;
                barrier.srcAccessMask       = from.access | aliasSrc.access;
                barrier.dstStageMask        = to.stage;
                barrier.dstAccessMask       = to.access;
                barrier.oldLayout           = old;
                barrier.newLayout           = target;
                barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barrier.image                                             = images[index]->GetNativeHandle();
                barrier.subresourceRange                                  = {
                    static_cast<VkImageAspectFlags>(desc.format == PixelFormat::D32 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), first,
                    mip - first, layer, 1};
                out.images.push_back(barrier);
                std::fill(states.begin() + layer * desc.mipLevels + first, states.begin() + layer * desc.mipLevels + mip, target);
            }
        }
    }
    void VulkanGraphResources::ImageBarrier(uint32_t index, ImageLayout target, VulkanBarriers &out, const ImageSubRange &range)
    {
        ImageBarrier(index, FromImageLayout(target), out, range);
    }
    void VulkanGraphResources::TransferInputs(const FramePassResourceUses &uses, VulkanBarriers &out)
    {
        std::vector<bool> used(buffers.size());
        for (const auto &use : uses.buffers) {
            const auto physical = bindings.bufferBacking[use.range.buffer.index];
            if (!used[physical])
                BufferBarrier(use.range.buffer.index,
                              use.kind == FrameBufferUseKind::COPY_SOURCE ? CopyBufferState::COPY_SOURCE : CopyBufferState::COPY_DESTINATION, out);
            used[physical] = true;
        }
        for (const auto &use : uses.images)
            ImageBarrier(use.image.index, use.kind == FrameImageUseKind::COPY_SOURCE ? ImageLayout::TRANSFER_SRC : ImageLayout::TRANSFER_DST, out,
                         use.range);
    }
    std::variant<FrameError, VulkanTransferStep> VulkanGraphResources::Copy(const BufferCopyPass &pass, const FramePassResourceUses &uses)
    {
        auto *source      = buffers[pass.source.index];
        auto *destination = buffers[pass.destination.index];
        if (!source->GetDescriptor().usage.TestBit(BufferUsageFlagBit::TRANSFER_SRC) ||
            !destination->GetDescriptor().usage.TestBit(BufferUsageFlagBit::TRANSFER_DST))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT};
        VulkanTransferStep step;
        TransferInputs(uses, step.before);
        step.source       = source->GetNativeHandle();
        step.destination  = destination->GetNativeHandle();
        step.bufferRegion = {pass.sourceOffset, pass.destinationOffset, pass.size};
        return step;
    }
    std::variant<FrameError, VulkanTransferStep> VulkanGraphResources::Copy(const BufferImageCopyPass &pass, const FramePassResourceUses &uses)
    {
        const bool upload = pass.direction == ImageCopyDirection::BUFFER_TO_IMAGE;
        auto      *buffer = buffers[pass.buffer.index];
        auto      *image  = images[pass.image.index];
        if (!buffer->GetDescriptor().usage.TestBit(upload ? BufferUsageFlagBit::TRANSFER_SRC : BufferUsageFlagBit::TRANSFER_DST) ||
            !image->GetDescriptor().usage.TestBit(upload ? ImageUsageFlagBit::TRANSFER_DST : ImageUsageFlagBit::TRANSFER_SRC))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT};
        VulkanTransferStep step;
        TransferInputs(uses, step.before);
        (upload ? step.source : step.destination) = buffer->GetNativeHandle();
        step.image                                = image->GetNativeHandle();
        step.imageRegion.bufferOffset             = pass.region.bufferOffset;
        step.imageRegion.bufferRowLength          = pass.region.bufferRowLength;
        step.imageRegion.bufferImageHeight        = pass.region.bufferImageHeight;
        step.imageRegion.imageOffset              = {pass.region.imageOffset.x, pass.region.imageOffset.y, 0};
        step.imageRegion.imageSubresource         = {VK_IMAGE_ASPECT_COLOR_BIT, pass.region.subRange.level, pass.region.subRange.baseLayer, 1};
        step.imageRegion.imageExtent              = {pass.region.imageExtent.width, pass.region.imageExtent.height, 1};
        return step;
    }
    void VulkanGraphResources::Finish(const FrameGraphAnalysis &analysis, VulkanBarriers &out)
    {
        const auto &graphData = *data;
        for (auto index : analysis.usedBuffers)
            if (bindings.bufferBacking[index] == index && !graphData.buffers[index].transient)
                BufferBarrier(index, graphData.buffers[index].final, out);
        for (auto index : analysis.usedImages)
            if (bindings.imageBacking[index] == index && !graphData.images[index].transient) {
                const auto &desc = graphData.images[index].descriptor;
                for (uint32_t layer = 0; layer < desc.arrayLayers; ++layer)
                    for (uint32_t mip = 0; mip < desc.mipLevels;) {
                        const auto target = graphData.images[index].final.At(layer * desc.mipLevels + mip);
                        const auto first  = mip++;
                        while (mip < desc.mipLevels && graphData.images[index].final.At(layer * desc.mipLevels + mip) == target)
                            ++mip;
                        ImageBarrier(index, target, out, {first, mip - first, layer, 1});
                    }
            }
    }
    std::optional<FrameError> VulkanGraphResources::RasterInputs(const FramePassResourceUses &uses,
                                                                 VulkanBarriers              &out,
                                                                 std::optional<uint32_t>      readOnlyDepthPhysical)
    {
        std::vector<VulkanResourceAccess> reads(buffers.size());
        for (const auto &use : uses.buffers) {
            const auto index = use.range.buffer.index;
            if (!buffers[index]->GetDescriptor().usage.TestBit(FrameBufferUseUsage(use.kind)))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Raster buffer lacks its declared usage"};
            auto &read = reads[bindings.bufferBacking[index]];
            if (use.kind == FrameBufferUseKind::INDIRECT) {
                read.stage |= VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
                read.access |= VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
            } else if (use.kind == FrameBufferUseKind::VERTEX || use.kind == FrameBufferUseKind::INDEX) {
                read.stage |= VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT;
                read.access |= use.kind == FrameBufferUseKind::VERTEX ? VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT : VK_ACCESS_2_INDEX_READ_BIT;
            } else {
                if (!use.stages || use.stages.TestBit(ShaderStageFlagBit::VS))
                    read.stage |= VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
                if (!use.stages || use.stages.TestBit(ShaderStageFlagBit::FS))
                    read.stage |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                read.access |= use.kind == FrameBufferUseKind::UNIFORM ? VK_ACCESS_2_UNIFORM_READ_BIT : VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
            }
        }
        for (uint32_t i = 0; i < reads.size(); ++i)
            if (reads[i].access)
                BufferBarrier(i, CopyBufferState::RASTER_READ, out, reads[i].stage, reads[i].access);
        for (const auto &use : uses.images) {
            if (use.kind == FrameImageUseKind::SAMPLED) {
                if (!images[use.image.index]->GetDescriptor().usage.TestBit(ImageUsageFlagBit::SAMPLED))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid sampled image usage"};
                const bool coSampledDepth = readOnlyDepthPhysical && bindings.imageBacking[use.image.index] == *readOnlyDepthPhysical;
                ImageBarrier(use.image.index, coSampledDepth ? ImageLayout::DEPTH_STENCIL_READ_ONLY : ImageLayout::SHADER_READ_ONLY, out, use.range);
            } else if (use.kind == FrameImageUseKind::INPUT_ATTACHMENT) {
                if (!images[use.image.index]->GetDescriptor().usage.TestBit(ImageUsageFlagBit::INPUT_ATTACHMENT))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Input attachment image lacks INPUT_ATTACHMENT usage"};
            }
        }
        return {};
    }
    std::optional<FrameError> VulkanGraphResources::ShaderInputs(const FramePassResourceUses &uses, VulkanBarriers &out)
    {
        std::vector<VulkanResourceAccess> accesses(buffers.size());
        std::vector<CopyBufferState>      states(buffers.size(), CopyBufferState::SHADER_READ);
        for (const auto &use : uses.buffers) {
            const auto logical = use.range.buffer.index;
            if (!buffers[logical]->GetDescriptor().usage.TestBit(FrameBufferUseUsage(use.kind)))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader buffer lacks its declared usage"};
            const auto physical = bindings.bufferBacking[logical];
            auto      &access   = accesses[physical];
            if (use.kind == FrameBufferUseKind::INDIRECT) {
                access.stage |= VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
                access.access |= VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
                continue;
            }
            if (!use.stages)
                access.stage |= VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            if (use.stages.TestBit(ShaderStageFlagBit::VS))
                access.stage |= VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
            if (use.stages.TestBit(ShaderStageFlagBit::FS))
                access.stage |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            if (use.stages.TestBit(ShaderStageFlagBit::CS))
                access.stage |= VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            if (use.kind == FrameBufferUseKind::UNIFORM)
                access.access |= VK_ACCESS_2_UNIFORM_READ_BIT;
            else {
                if (use.access != FrameAccessMode::WRITE)
                    access.access |= VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
                if (use.access != FrameAccessMode::READ)
                    access.access |= VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
                if (use.resourceAccess != ShaderResourceAccess::READ_ONLY)
                    states[physical] = CopyBufferState::UNORDERED_ACCESS;
            }
        }
        for (uint32_t i = 0; i < accesses.size(); ++i)
            if (accesses[i].access)
                BufferBarrier(i, states[i], out, accesses[i].stage, accesses[i].access);
        for (const auto &use : uses.images) {
            const bool storage = use.kind == FrameImageUseKind::STORAGE;
            if (!images[use.image.index]->GetDescriptor().usage.TestBit(storage ? ImageUsageFlagBit::STORAGE : ImageUsageFlagBit::SAMPLED))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader image lacks its declared usage"};
            ImageBarrier(use.image.index, storage ? ImageLayout::GENERAL : ImageLayout::SHADER_READ_ONLY, out, use.range);
        }
        return {};
    }
    void VulkanGraphResources::DescriptorWriteBatch::Flush(VulkanDevice &device) noexcept
    {
        if (entries.empty())
            return;
        writes.clear();
        writes.reserve(entries.size());
        for (const auto &entry : entries) {
            VkWriteDescriptorSet write = entry.write;
            if (entry.isBuffer)
                write.pBufferInfo = &bufferInfos[entry.infoIndex];
            else
                write.pImageInfo = &imageInfos[entry.infoIndex];
            writes.push_back(write);
        }
        device.GetDeviceFn().vkUpdateDescriptorSets(device.GetNativeHandle(), static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
        entries.clear();
        bufferInfos.clear();
        imageInfos.clear();
    }
    std::variant<FrameError, VulkanFrameBindings> VulkanGraphResources::ResolveBindings(VulkanFrameContext                 &ctx,
                                                                                        BackendFrameSlot                    slot,
                                                                                        VulkanShader                       &shader,
                                                                                        const FrameBindingGroups           &groups,
                                                                                        std::optional<uint32_t>             readOnlyDepthPhysical,
                                                                                        const VulkanInputAttachmentContext *inputCtx,
                                                                                        DescriptorWriteBatch               *writeBatch)
    {
        struct StagedWrite {
            VkWriteDescriptorSet   write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            VkDescriptorBufferInfo bufInfo{};
            VkDescriptorImageInfo  imgInfo{};
            bool                   isBuffer = false;
        };

        const auto          &graphData = *data;
        auto                &vkBackend = ctx.GetVulkanBackend();
        const bool           canCache  = vkBackend.GetInitInfo().persistentBindingGroupDescriptors > 0u;
        const SyncPoint      usePoint{ctx.GetTimelineId(), ctx.ExpectedValue(slot)};
        DescriptorWriteBatch localBatch;
        auto                &batch = writeBatch ? *writeBatch : localBatch;
        VulkanFrameBindings  result;
        for (uint32_t logicalSet = 0; logicalSet < groups.size(); ++logicalSet) {
            const auto &use = groups[logicalSet];
            if (!use.group)
                continue;
            const auto &group      = use.group->GetData();
            const auto  findBuffer = [&](uint32_t binding) {
                return std::ranges::find_if(group.buffers, [&](const auto &value) { return value.binding == binding; });
            };
            const auto dynamicOffset = [&](uint32_t binding) {
                const auto found = std::ranges::find_if(use.bufferUses, [&](const auto &value) { return value.binding == binding; });
                return found == use.bufferUses.end() ? 0u : found->dynamicOffset;
            };
            uint32_t depthOverride  = UINT32_MAX;
            uint64_t inputLayoutKey = 0;
            for (size_t imgIdx = 0; imgIdx < group.images.size(); ++imgIdx) {
                const auto &img      = group.images[imgIdx];
                const auto  physical = bindings.imageBacking[img.image.index];
                if (readOnlyDepthPhysical && physical == *readOnlyDepthPhysical)
                    depthOverride = *readOnlyDepthPhysical;
                if (img.kind == FrameImageBindingKind::INPUT_ATTACHMENT && inputCtx && imgIdx < 32u) {
                    const bool     isDepthImg = images[img.image.index]->GetDescriptor().format == PixelFormat::D32;
                    const uint64_t mode       = inputCtx->dynamicLocalRead
                                                    ? ((isDepthImg && !inputCtx->depthUsesLocalRead) ? 3ull : 1ull)
                                                    : (inputCtx->HasGeneral(physical) ? 2ull : 0ull);
                    inputLayoutKey |= (mode << (imgIdx * 2u));
                }
            }
            const auto [entry, inserted] =
                bindingGroups.try_emplace(BindingGroupKey{use.group.get(), use.group->GetHash(), &shader, depthOverride, inputLayoutKey});
            auto &snapshot               = entry->second;
            for (const auto &[physicalSet, setPlan] : shader.GetBindingPlan().sets) {
                if (setPlan.logicalSet != logicalSet)
                    continue;
                if (inserted) {
                    std::vector<StagedWrite> staged;
                    staged.reserve(setPlan.bindings.size());
                    BindingGroupCacheKey bgKey{};
                    bgKey.layoutFingerprint = shader.GetSetLayoutFingerprint(physicalSet);
                    bgKey.set               = physicalSet;
                    bgKey.descriptorCount   = static_cast<uint32_t>(setPlan.bindings.size());
                    bool persistentEligible = canCache && bgKey.layoutFingerprint != 0u;
                    const auto failSet      = [&](FrameError err) -> std::variant<FrameError, VulkanFrameBindings> {
                        bindingGroups.erase(entry);
                        return err;
                    };
                    for (const auto &planned : setPlan.bindings) {
                        if (planned.count != 1)
                            return failSet(FrameError{FrameErrorCode::UNSUPPORTED, "Graph descriptor arrays are not supported"});
                        StagedWrite item{};
                        item.write.dstBinding      = planned.physicalBinding;
                        item.write.descriptorCount = 1;
                        item.write.descriptorType  = FromShaderResourceType(planned.type);
                        const bool uniform =
                            planned.type == ShaderResourceType::UNIFORM_BUFFER || planned.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC;
                        const bool storage =
                            planned.type == ShaderResourceType::STORAGE_BUFFER || planned.type == ShaderResourceType::STORAGE_BUFFER_DYNAMIC;
                        if (uniform || storage) {
                            const auto binding = findBuffer(planned.logicalBinding);
                            if (binding == group.buffers.end())
                                return failSet(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing logical buffer binding"});
                            const uint32_t bufIdx    = binding->range.buffer.index;
                            const auto    *resource  = buffers[bufIdx];
                            const auto     alignment = std::max<VkDeviceSize>(1, uniform ? device.GetLimits().minUniformBufferOffsetAlignment
                                                                                         : device.GetLimits().minStorageBufferOffsetAlignment);
                            const auto     maximum   = uniform ? device.GetLimits().maxUniformBufferRange : device.GetLimits().maxStorageBufferRange;
                            if (!resource->GetDescriptor().usage.TestBit(uniform ? BufferUsageFlagBit::UNIFORM : BufferUsageFlagBit::STORAGE) ||
                                binding->range.offset % alignment || binding->range.size > maximum)
                                return failSet(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid Vulkan buffer usage/alignment/range"});
                            item.isBuffer = true;
                            item.bufInfo  = {resource->GetNativeHandle(), binding->range.offset, binding->range.size};
                            if (persistentEligible) {
                                const auto &bufDecl = graphData.buffers[bufIdx];
                                if (bufDecl.transient || !bufDecl.buffer.IsValid() || vkBackend.IsInternalUploadPage(bufDecl.buffer)) {
                                    persistentEligible = false;
                                } else {
                                    BindingGroupResourceEntry resEntry{};
                                    resEntry.binding        = planned.physicalBinding;
                                    resEntry.kind           = BindingGroupResourceKind::BUFFER;
                                    resEntry.handleIndex    = bufDecl.buffer.index;
                                    resEntry.handleGen      = bufDecl.buffer.generation;
                                    resEntry.bindingVersion = (resource->GetId() * 1099511628211ull) ^ resource->GetBindingVersion();
                                    resEntry.offset         = binding->range.offset;
                                    resEntry.range          = binding->range.size;
                                    resEntry.extraFlags     = static_cast<uint32_t>(planned.type);
                                    bgKey.resources.push_back(resEntry);
                                }
                            }
                        } else if (planned.type == ShaderResourceType::SAMPLED_IMAGE || planned.type == ShaderResourceType::STORAGE_IMAGE) {
                            const auto binding =
                                std::ranges::find_if(group.images, [&](const auto &value) { return value.binding == planned.logicalBinding; });
                            if (binding == group.images.end())
                                return failSet(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing logical image binding"});
                            const bool storageImage = planned.type == ShaderResourceType::STORAGE_IMAGE;
                            auto       normalized   = ResolveDeclaredView({logicalSet, binding->binding, binding->image, binding->view}, storageImage);
                            if (const auto *error = std::get_if<FrameError>(&normalized))
                                return failSet(*error);
                            const auto &resolvedView = std::get<RasterImageView>(normalized);
                            auto        view         = ImageView(binding->image.index, resolvedView);
                            if (const auto *error = std::get_if<FrameError>(&view))
                                return failSet(*error);
                            const bool          coSampledDepth = depthOverride != UINT32_MAX && bindings.imageBacking[binding->image.index] == depthOverride;
                            const VkImageLayout layout         = storageImage   ? VK_IMAGE_LAYOUT_GENERAL
                                                                 : coSampledDepth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                                                                  : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                            item.isBuffer = false;
                            item.imgInfo  = {VK_NULL_HANDLE, std::get<VkImageView>(view), layout};
                            if (persistentEligible) {
                                const auto &imgDecl = graphData.images[binding->image.index];
                                if (imgDecl.transient || !imgDecl.image.IsValid() || imgDecl.surface.IsValid()) {
                                    persistentEligible = false;
                                } else {
                                    const auto               *vkImg = images[binding->image.index];
                                    BindingGroupResourceEntry resEntry{};
                                    resEntry.binding        = planned.physicalBinding;
                                    resEntry.kind           = BindingGroupResourceKind::IMAGE;
                                    resEntry.handleIndex    = imgDecl.image.index;
                                    resEntry.handleGen      = imgDecl.image.generation;
                                    resEntry.bindingVersion = (vkImg->GetId() * 1099511628211ull) ^ vkImg->GetBindingVersion();
                                    resEntry.imageView      = resolvedView;
                                    resEntry.extraFlags     = (static_cast<uint32_t>(planned.type) << 8u) | (static_cast<uint32_t>(layout) & 0xFFu);
                                    bgKey.resources.push_back(resEntry);
                                }
                            }
                        } else if (planned.type == ShaderResourceType::INPUT_ATTACHMENT) {
                            persistentEligible = false;
                            const auto binding =
                                std::ranges::find_if(group.images, [&](const auto &value) { return value.binding == planned.logicalBinding; });
                            if (binding == group.images.end() || binding->kind != FrameImageBindingKind::INPUT_ATTACHMENT)
                                return failSet(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing logical input attachment binding"});
                            const auto &imgDesc = images[binding->image.index]->GetDescriptor();
                            if (!imgDesc.usage.TestBit(ImageUsageFlagBit::INPUT_ATTACHMENT))
                                return failSet(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Input attachment image lacks INPUT_ATTACHMENT usage"});
                            auto view = AttachmentView(binding->image, {binding->view.baseMip, binding->view.baseLayer});
                            if (const auto *error = std::get_if<FrameError>(&view))
                                return failSet(*error);
                            const uint32_t physical = bindings.imageBacking[binding->image.index];
                            VkImageLayout  layout   = imgDesc.format == PixelFormat::D32 ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                                                                         : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                            if (inputCtx && inputCtx->dynamicLocalRead) {
                                if (imgDesc.format == PixelFormat::D32 && !inputCtx->depthUsesLocalRead) {
                                    layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
                                } else {
#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
                                    layout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR;
#else
                                    layout = VK_IMAGE_LAYOUT_GENERAL;
#endif
                                }
                            } else if (inputCtx && inputCtx->HasGeneral(physical)) {
                                layout = VK_IMAGE_LAYOUT_GENERAL;
                            }
                            item.isBuffer = false;
                            item.imgInfo  = {VK_NULL_HANDLE, std::get<VkImageView>(view), layout};
                        } else if (planned.type == ShaderResourceType::SAMPLER) {
                            const auto binding =
                                std::ranges::find_if(group.samplers, [&](const auto &value) { return value.binding == planned.logicalBinding; });
                            Sampler *rawSmp = binding == group.samplers.end() ? nullptr : FindSampler(binding->sampler);
                            if (!rawSmp || rawSmp->GetDevice() != &device)
                                return failSet(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing or foreign logical sampler"});
                            const auto *vkSmp  = static_cast<const VulkanSampler *>(rawSmp);
                            const auto  handle = vkSmp->GetNativeHandle();
                            if (!handle)
                                return failSet(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid Vulkan sampler"});
                            item.isBuffer = false;
                            item.imgInfo  = {handle, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
                            if (persistentEligible) {
                                const auto *smpDesc = vkSmp->GetDescriptor();
                                if (!smpDesc) {
                                    persistentEligible = false;
                                } else {
                                    bgKey.samplers.push_back({planned.physicalBinding, ToBackendSamplerDesc(*smpDesc)});
                                }
                            }
                        } else {
                            return failSet(FrameError{FrameErrorCode::UNSUPPORTED, "Unsupported Vulkan descriptor kind"});
                        }
                        staged.push_back(item);
                    }

                    VkDescriptorSet descSet = VK_NULL_HANDLE;
                    if (persistentEligible) {
                        bgKey.ComputeHash();
                        const VkDescriptorSetLayout layout = shader.GetDescriptorSetLayout(physicalSet);
                        constexpr uint32_t          weight = 1u;
                        auto cached = vkBackend.AcquirePersistentDescriptorSet(
                            std::move(bgKey), weight, usePoint, layout,
                            [&](VkDescriptorSet targetSet) -> std::optional<FrameError> {
                                if (staged.empty())
                                    return std::nullopt;
                                SmallVector<VkWriteDescriptorSet, 16> writes;
                                writes.reserve(staged.size());
                                for (const auto &item : staged) {
                                    VkWriteDescriptorSet w = item.write;
                                    w.dstSet               = targetSet;
                                    if (item.isBuffer)
                                        w.pBufferInfo = &item.bufInfo;
                                    else
                                        w.pImageInfo = &item.imgInfo;
                                    writes.push_back(w);
                                }
                                device.GetDeviceFn().vkUpdateDescriptorSets(device.GetNativeHandle(), static_cast<uint32_t>(writes.size()),
                                                                            writes.data(), 0, nullptr);
                                return std::nullopt;
                            });
                        if (const auto *ok = std::get_if<std::pair<VkDescriptorSet, bool>>(&cached)) {
                            descSet = ok->first;
                            if (ok->second) {
                                ++bindingGroupCacheHits;
                            } else {
                                ++bindingGroupCacheMisses;
                                ++nativeObjectsCreated;
                            }
                        } else if (const auto *err = std::get_if<FrameError>(&cached); err && err->code != FrameErrorCode::OUT_OF_MEMORY) {
                            return failSet(*err);
                        }
                    }

                    if (descSet == VK_NULL_HANDLE) {
                        auto allocation = ctx.AllocateTransientDescriptorSet(slot, shader, physicalSet, nativeObjectsCreated);
                        if (const auto *error = std::get_if<FrameError>(&allocation))
                            return failSet(*error);
                        descSet = std::get<VkDescriptorSet>(allocation);
                        for (const auto &item : staged) {
                            VkWriteDescriptorSet w = item.write;
                            w.dstSet               = descSet;
                            if (item.isBuffer) {
                                const uint32_t infoIdx = static_cast<uint32_t>(batch.bufferInfos.size());
                                batch.bufferInfos.push_back(item.bufInfo);
                                batch.entries.push_back({w, infoIdx, true});
                            } else {
                                const uint32_t infoIdx = static_cast<uint32_t>(batch.imageInfos.size());
                                batch.imageInfos.push_back(item.imgInfo);
                                batch.entries.push_back({w, infoIdx, false});
                            }
                        }
                    }
                    snapshot.sets.push_back(VulkanDescriptorSet{physicalSet, descSet, {}});
                }
            }
            for (const auto &materialized : snapshot.sets) {
                auto       native = materialized;
                const auto setIt  = shader.GetBindingPlan().sets.find(native.set);
                if (setIt == shader.GetBindingPlan().sets.end())
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing Vulkan descriptor set binding plan"};
                for (const auto &planned : setIt->second.bindings) {
                    const bool uniform = planned.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC;
                    if (!uniform && planned.type != ShaderResourceType::STORAGE_BUFFER_DYNAMIC)
                        continue;
                    const auto offset    = dynamicOffset(planned.logicalBinding);
                    const auto alignment = std::max<VkDeviceSize>(1, uniform ? device.GetLimits().minUniformBufferOffsetAlignment
                                                                             : device.GetLimits().minStorageBufferOffsetAlignment);
                    if (offset % alignment)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Misaligned Vulkan dynamic buffer offset"};
                    native.offsets.push_back(offset);
                }
                result.sets.push_back(std::move(native));
            }
        }
        if (!writeBatch)
            localBatch.Flush(device);
        std::sort(result.sets.begin(), result.sets.end(), [](const auto &a, const auto &b) { return a.set < b.set; });
        return result;
    }
    std::variant<FrameError, RasterImageView> VulkanGraphResources::ResolveDeclaredView(const FrameImageBinding &binding, bool storage) const
    {
        return ResolveFrameImageView(binding, images[binding.image.index]->GetDescriptor(), storage);
    }
    std::variant<FrameError, VkImageView>
    VulkanGraphResources::AttachmentView(GraphImageHandle image, const RasterAttachmentView &view, VulkanImageViewKey *outKey)
    {
        auto resolved = ResolveRasterAttachmentView(view, images[image.index]->GetDescriptor());
        if (auto *error = std::get_if<FrameError>(&resolved))
            return std::move(*error);
        return ImageView(image.index, {ImageViewType::VIEW_2D, view.mip, 1, view.layer, 1}, outKey);
    }
    std::variant<FrameError, VkImageView>
    VulkanGraphResources::ImageView(uint32_t index, const RasterImageView &range, VulkanImageViewKey *outKey)
    {
        auto                    *image = images[index];
        const VulkanImageViewKey key{range.type == ImageViewType::VIEW_2D_ARRAY ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
                                     VkImageAspectFlags(image->GetDescriptor().format == PixelFormat::D32 ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                                                                          : VK_IMAGE_ASPECT_COLOR_BIT),
                                     range.baseMip, range.mipCount, range.baseLayer, range.layerCount};
        if (outKey)
            *outKey = key;
        const size_t beforeViews = image->GetCachedViewCount();
        VkImageView  nativeView  = VK_NULL_HANDLE;
        const auto   status      = image->GetOrCreateView(key, nativeView);
        if (status != VK_SUCCESS)
            return VulkanFrameError(status, FrameErrorCode::COMPILE_FAILED);
        if (image->GetCachedViewCount() > beforeViews)
            ++nativeObjectsCreated;
        return nativeView;
    }
    std::variant<FrameError, std::vector<VulkanDraw>> ResolveVulkanDraws(VulkanDevice                       &device,
                                                                         VulkanFrameContext                 &ctx,
                                                                         BackendFrameSlot                    slot,
                                                                         VulkanGraphResources               &resources,
                                                                         const FrameRasterPass              &pass,
                                                                         const ResolvedRasterColors         &colors,
                                                                         VkExtent2D                          extent,
                                                                         const SubpassInfo                  *subpass,
                                                                         const VulkanDynamicDrawScope       *dynamicScope,
                                                                         const VulkanInputAttachmentContext *inputCtx)
    {
        std::vector<VulkanDraw> result;
        result.reserve(pass.draws.size());
        auto less = [](const RasterDraw *a, const RasterDraw *b) { return RasterPipelineLess(*a, *b); };
        std::map<const RasterDraw *, CounterPtr<VulkanGraphicsPipeline>, decltype(less)> pipelines(less);
        const RasterDraw                  *prevPipelineDraw = nullptr;
        CounterPtr<VulkanGraphicsPipeline> prevPipeline;
        VulkanGraphResources::DescriptorWriteBatch writeBatch;
        const auto readOnlyDepthPhysical =
            (pass.depth && pass.depth->readOnly) ? std::optional<uint32_t>{resources.bindings.imageBacking[pass.depth->image.index]}
                                                 : std::optional<uint32_t>{};
        const auto blendEq = [](const BlendState &a, const BlendState &b) {
            return std::tie(a.blendEn, a.writeMask, a.srcColor, a.dstColor, a.srcAlpha, a.dstAlpha, a.colorBlendOp, a.alphaBlendOp) ==
                   std::tie(b.blendEn, b.writeMask, b.srcColor, b.dstColor, b.srcAlpha, b.dstAlpha, b.colorBlendOp, b.alphaBlendOp);
        };
        const auto samePipelineKey = [&](const RasterDraw &a, const RasterDraw &b) {
            if (a.shader != b.shader || !blendEq(a.blend, b.blend) || a.depth != b.depth || a.cullMode.value != b.cullMode.value ||
                a.blendStates.size() != b.blendStates.size() || a.vertices.size() != b.vertices.size() ||
                a.attributes.size() != b.attributes.size())
                return false;
            for (size_t i = 0; i < a.blendStates.size(); ++i)
                if (!blendEq(a.blendStates[i], b.blendStates[i]))
                    return false;
            for (size_t i = 0; i < a.vertices.size(); ++i)
                if (a.vertices[i].stride != b.vertices[i].stride || a.vertices[i].rate != b.vertices[i].rate)
                    return false;
            return a.attributes == b.attributes;
        };
        for (const auto &draw : pass.draws) {
            Shader *rawShader = resources.FindShader(draw.shader);
            if (!rawShader || rawShader->GetDevice() != &device)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            auto *shader = static_cast<VulkanShader *>(rawShader);
            if (!shader->GetVertexFunction() || !shader->GetFragmentFunction() || shader->GetComputeFunction())
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            if (shader->GetVertexFunction()->GetStage() != ShaderStageFlagBit::VS ||
                shader->GetFragmentFunction()->GetStage() != ShaderStageFlagBit::FS)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            CounterPtr<VulkanGraphicsPipeline> pipeline;
            if (prevPipelineDraw && prevPipeline && samePipelineKey(*prevPipelineDraw, draw)) {
                pipeline = prevPipeline;
            } else {
                for (uint32_t i = 0; i < colors.count; ++i) {
                    const auto &blend = ResolveDrawBlendState(draw, i);
                    if (blend.srcColor >= BlendFactor::SRC1_COLOR || blend.dstColor >= BlendFactor::SRC1_COLOR ||
                        blend.srcAlpha >= BlendFactor::SRC1_COLOR || blend.dstAlpha >= BlendFactor::SRC1_COLOR)
                        return FrameError{FrameErrorCode::UNSUPPORTED, "Dual-source blending is not implemented"};
                    if (i > 0 && !device.HasIndependentBlend() && !blendEq(blend, ResolveDrawBlendState(draw, 0)))
                        return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan device does not support independentBlend"};
                }
                auto &cachedSlot = pipelines[&draw];
                if (!cachedSlot) {
                    uint32_t maxColorLoc = 0;
                    for (uint32_t i = 0; i < colors.count; ++i)
                        maxColorLoc = std::max(maxColorLoc, colors.attachments[i].slot + 1);
                    const bool                   useUnion  = dynamicScope != nullptr;
                    const uint32_t               psoColors = useUnion ? dynamicScope->unionFormat.numColors : maxColorLoc;
                    auto                         state     = RasterPipelineState(draw, psoColors);
                    GraphicsPipeline::Descriptor descriptor;
                    descriptor.state  = &state;
                    descriptor.shader = shader;
                    const auto sourceIndexForSlot = [&](uint32_t slot) noexcept -> uint32_t {
                        for (uint32_t i = 0; i < colors.count; ++i)
                            if (colors.attachments[i].slot == slot)
                                return i;
                        return UINT32_MAX;
                    };
                    if (useUnion) {
                        descriptor.format = dynamicScope->unionFormat;
                        if (dynamicScope->localRead.enabled) {
                            const BlendState fallbackBlend = colors.count ? ResolveDrawBlendState(draw, 0) : BlendState{};
                            for (uint32_t u = 0; u < psoColors; ++u) {
                                const uint32_t loc = dynamicScope->localRead.colorLocations[u];
                                if (loc != VK_ATTACHMENT_UNUSED) {
                                    const uint32_t srcIdx = sourceIndexForSlot(loc);
                                    state.blendStates[u]  = ResolveDrawBlendState(draw, srcIdx != UINT32_MAX ? srcIdx : 0u);
                                } else if (device.HasIndependentBlend()) {
                                    state.blendStates[u]           = BlendState{};
                                    state.blendStates[u].blendEn   = false;
                                    state.blendStates[u].writeMask = 0;
                                } else {
                                    state.blendStates[u] = fallbackBlend;
                                }
                            }
                        }
                    } else {
                        const auto sampleImage = colors.count ? colors.attachments[0].image.index : pass.depth->image.index;
                        descriptor.format.sampleCount = resources.images[sampleImage]->GetDescriptor().samples;
                        descriptor.format.numColors   = maxColorLoc;
                        for (uint32_t loc = 0; loc < maxColorLoc; ++loc)
                            descriptor.format.colors[loc] = PixelFormat::UNDEFINED;
                        const BlendState fallbackBlend = colors.count ? ResolveDrawBlendState(draw, 0) : BlendState{};
                        for (uint32_t loc = 0; loc < maxColorLoc; ++loc) {
                            const uint32_t srcIdx = sourceIndexForSlot(loc);
                            if (srcIdx != UINT32_MAX) {
                                descriptor.format.colors[loc] = resources.images[colors.attachments[srcIdx].image.index]->GetDescriptor().format;
                                state.blendStates[loc]        = ResolveDrawBlendState(draw, srcIdx);
                            } else if (device.HasIndependentBlend()) {
                                state.blendStates[loc]           = BlendState{};
                                state.blendStates[loc].blendEn   = false;
                                state.blendStates[loc].writeMask = 0;
                            } else {
                                state.blendStates[loc] = fallbackBlend;
                            }
                        }
                        descriptor.format.depthStencil = pass.depth ? PixelFormat::D32 : PixelFormat::UNDEFINED;
                    }
                    state.multiSample.sampleCount = descriptor.format.sampleCount;
                    const uint64_t scopeKey =
                        subpass ? subpass->cacheIdentity : (dynamicScope && dynamicScope->localRead.enabled ? dynamicScope->scopeIdentity : 0);
                    const uint32_t subpassKey = subpass ? subpass->subpass : 0;
                    auto           cached     = device.GetFramePipelineCache().Acquire(
                        FramePipelineKey{draw, descriptor.format, scopeKey, subpassKey, state.blendStates, descriptor.shader->GetUniqueId()},
                        [&]() -> std::variant<FrameError, CounterPtr<GraphicsPipeline>> {
                            CounterPtr<VulkanGraphicsPipeline> created(new VulkanGraphicsPipeline(device));
                            const bool                         ok =
                                subpass ? created->Init(descriptor, *subpass)
                                        : created->Init(descriptor, dynamicScope ? &dynamicScope->localRead : nullptr);
                            if (!ok) {
                                if (created->GetCreateResult() != VK_SUCCESS)
                                    return VulkanFrameError(created->GetCreateResult(), FrameErrorCode::COMPILE_FAILED);
                                return FrameError{FrameErrorCode::COMPILE_FAILED, "Graphics pipeline creation failed"};
                            }
                            ++resources.nativeObjectsCreated;
                            return CounterPtr<GraphicsPipeline>(created.Get());
                        });
                    if (auto *error = std::get_if<FrameError>(&cached))
                        return std::move(*error);
                    cachedSlot.Reset(static_cast<VulkanGraphicsPipeline *>(std::get<CounterPtr<GraphicsPipeline>>(cached).Get()));
                }
                pipeline         = cachedSlot;
                prevPipelineDraw = &draw;
                prevPipeline     = pipeline;
            }
            VkRect2D scissor{{draw.scissor.offset.x, draw.scissor.offset.y}, {draw.scissor.extent.width, draw.scissor.extent.height}};
            if (!scissor.extent.width || !scissor.extent.height)
                scissor = {{0, 0}, extent};
            result.push_back({pipeline, draw.command, scissor});
            auto &native           = result.back();
            native.layout          = shader->GetPipelineLayout();
            native.bindBindlessSet = shader->HasBindlessIndexingSet();
            for (const auto &stream : draw.vertices) {
                native.vertices.push_back(resources.buffers[stream.range.buffer.index]->GetNativeHandle());
                native.vertexOffsets.push_back(stream.range.offset);
            }
            if (draw.indexed) {
                native.index       = resources.buffers[draw.indexed->range.buffer.index]->GetNativeHandle();
                native.indexOffset = draw.indexed->range.offset;
                native.indexType   = draw.indexed->type == IndexType::U16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
                native.indexed     = draw.indexed->command;
            }
            if (draw.indirect) {
                if (draw.indirect->drawCount > 1 && !device.GetFeature().multiDrawIndirect)
                    return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan device does not support multi-draw indirect"};
                if (!device.GetFeature().firstInstanceIndirect)
                    return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan device does not support indirect first instance"};
                if (draw.indirect->drawCount > device.GetLimits().maxDrawIndirectCount)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Indirect draw count exceeds Vulkan device limits"};
                const auto layout = ResolveIndirectArgumentLayout(draw.indexed ? IndirectCommandKind::DRAW_INDEXED : IndirectCommandKind::DRAW,
                                                                  draw.indirect->drawCount, draw.indirect->stride);
                if (const auto *error = std::get_if<FrameError>(&layout))
                    return *error;
                native.indirect          = resources.buffers[draw.indirect->arguments.buffer.index]->GetNativeHandle();
                native.indirectOffset    = draw.indirect->arguments.offset;
                native.indirectDrawCount = draw.indirect->drawCount;
                native.indirectStride    = std::get<IndirectArgumentLayout>(layout).stride;
            }
            auto bindings = resources.ResolveBindings(ctx, slot, *shader, draw.groups, readOnlyDepthPhysical, inputCtx, &writeBatch);
            if (const auto *error = std::get_if<FrameError>(&bindings))
                return *error;
            auto resolved             = std::get<VulkanFrameBindings>(std::move(bindings));
            native.sets               = std::move(resolved.sets);
            native.pushConstants      = draw.pushConstants;
            native.pushConstantStages = shader->GetPushConstantStages();
            native.pushConstantSize   = shader->GetPushConstantSize();
        }
        writeBatch.Flush(device);
        return result;
    }
    std::variant<FrameError, VulkanComputeStep> ResolveVulkanCompute(VulkanDevice                &device,
                                                                     VulkanFrameContext          &ctx,
                                                                     BackendFrameSlot             slot,
                                                                     VulkanGraphResources        &resources,
                                                                     const FrameComputePass      &pass,
                                                                     const FramePassResourceUses &uses)
    {
        Shader *rawShader = resources.FindShader(pass.shader);
        if (!rawShader || rawShader->GetDevice() != &device)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Compute shader belongs to another device"};
        auto *shader = static_cast<VulkanShader *>(rawShader);
        if (!shader->GetComputeFunction() || shader->GetVertexFunction() || shader->GetFragmentFunction())
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Compute pass requires a compute-only shader"};
        const auto &limits = device.GetLimits();
        const auto *direct = std::get_if<CmdDispatch>(&pass.dispatch);
        if (direct && (direct->x > limits.maxComputeWorkGroupCount[0] || direct->y > limits.maxComputeWorkGroupCount[1] ||
                       direct->z > limits.maxComputeWorkGroupCount[2]))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Compute dispatch exceeds device limits"};
        VulkanComputeStep step;
        if (direct) {
            step.groupsX = direct->x;
            step.groupsY = direct->y;
            step.groupsZ = direct->z;
        } else {
            const auto &arguments = std::get<ComputeIndirectDispatch>(pass.dispatch).arguments;
            step.indirect         = resources.buffers[arguments.buffer.index]->GetNativeHandle();
            step.indirectOffset   = arguments.offset;
        }
        step.layout          = shader->GetPipelineLayout();
        step.bindBindlessSet = shader->HasBindlessIndexingSet();
        auto pipeline        = device.GetFrameComputePipelineCache().Acquire(
            FrameComputePipelineKey{pass.shader, shader->GetUniqueId()}, [&]() -> std::variant<FrameError, CounterPtr<ComputePipeline>> {
                CounterPtr<VulkanComputePipeline> created(new VulkanComputePipeline(device));
                if (!created->Init(ComputePipeline::Descriptor{shader})) {
                    if (created->GetCreateResult() != VK_SUCCESS)
                        return VulkanFrameError(created->GetCreateResult(), FrameErrorCode::COMPILE_FAILED);
                    return FrameError{FrameErrorCode::COMPILE_FAILED, "Compute pipeline creation failed"};
                }
                ++resources.nativeObjectsCreated;
                return CounterPtr<ComputePipeline>(created.Get());
            });
        if (const auto *error = std::get_if<FrameError>(&pipeline))
            return *error;
        step.pipeline.Reset(static_cast<VulkanComputePipeline *>(std::get<CounterPtr<ComputePipeline>>(pipeline).Get()));

        auto bindings = resources.ResolveBindings(ctx, slot, *shader, pass.groups);
        if (const auto *error = std::get_if<FrameError>(&bindings))
            return *error;
        auto resolved           = std::get<VulkanFrameBindings>(std::move(bindings));
        step.sets               = std::move(resolved.sets);
        step.pushConstants      = pass.pushConstants;
        step.pushConstantStages = shader->GetPushConstantStages();
        step.pushConstantSize   = shader->GetPushConstantSize();
        if (const auto error = resources.ShaderInputs(uses, step.before))
            return *error;
        return step;
    }
    void VulkanComputeStep::Encode(
        const VulkanDevice &device, VkCommandBuffer command, bool bindlessEnabled, VkQueryPool pool, uint32_t querySlot) const noexcept
    {
        before.Encode(device, command);
        const auto &fn       = device.GetDeviceFn();
        const bool  profiled = pool && querySlot != UINT32_MAX;
        if (profiled)
            fn.vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, querySlot);
        fn.vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->GetNativeHandle());
        for (const auto &set : sets) {
            fn.vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, set.set, 1, &set.descriptor,
                                       static_cast<uint32_t>(set.offsets.size()), set.offsets.data());
        }
        if (bindlessEnabled && bindBindlessSet) {
            const auto *bindless = device.GetBindlessTable();
            if (bindless && bindless->GetIndexingDescriptorSet() != VK_NULL_HANDLE) {
                const VkDescriptorSet set4 = bindless->GetIndexingDescriptorSet();
                fn.vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, MAX_SHADER_SETS, 1, &set4, 0, nullptr);
            }
        }
        if (pushConstantSize > 0 && pushConstantStages != 0) {
            fn.vkCmdPushConstants(command, layout, pushConstantStages, 0u, pushConstantSize, pushConstants.data.data());
        }
        if (indirect != VK_NULL_HANDLE)
            fn.vkCmdDispatchIndirect(command, indirect, indirectOffset);
        else
            fn.vkCmdDispatch(command, groupsX, groupsY, groupsZ);
        if (profiled)
            fn.vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, querySlot + 1);
    }
    void EncodeVulkanDraws(const VulkanDevice        &device,
                           VkCommandBuffer            command,
                           bool                       bindlessEnabled,
                           VkExtent2D                 extent,
                           std::span<const VulkanDraw> draws) noexcept
    {
        const auto &fn = device.GetDeviceFn();
        // Negative viewport height unifies clip space to +Y up while preserving CCW winding.
        VkViewport viewport{0.f, static_cast<float>(extent.height), static_cast<float>(extent.width), -static_cast<float>(extent.height), 0.f, 1.f};
        fn.vkCmdSetViewport(command, 0, 1, &viewport);
        VkPipeline              boundPipeline = VK_NULL_HANDLE;
        bool                    hasScissor    = false;
        VkRect2D                boundScissor{};
        VulkanGraphicsBindState bindState{};
        const VkBuffer         *boundVertices      = nullptr;
        const VkDeviceSize     *boundVertexOffsets = nullptr;
        size_t                  boundVertexCount   = 0;
        VkBuffer                boundIndex         = VK_NULL_HANDLE;
        VkDeviceSize            boundIndexOffset   = 0;
        VkIndexType             boundIndexType     = VK_INDEX_TYPE_UINT32;

        for (const auto &draw : draws) {
            const auto pipeline = draw.pipeline->GetNativeHandle();
            if (pipeline != boundPipeline) {
                fn.vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
                boundPipeline = pipeline;
            }
            if (!hasScissor || draw.scissor.offset.x != boundScissor.offset.x || draw.scissor.offset.y != boundScissor.offset.y ||
                draw.scissor.extent.width != boundScissor.extent.width || draw.scissor.extent.height != boundScissor.extent.height) {
                fn.vkCmdSetScissor(command, 0, 1, &draw.scissor);
                boundScissor = draw.scissor;
                hasScissor   = true;
            }
            if (draw.layout != bindState.layout) {
                bindState.sets             = {};
                bindState.boundBindlessSet = false;
                bindState.layout           = draw.layout;
            }
            for (const auto &set : draw.sets) {
                const uint32_t offsetCnt = static_cast<uint32_t>(set.offsets.size());
                bool           sameSet   = set.set < MAX_SHADER_SETS && bindState.sets[set.set].descriptor == set.descriptor &&
                                           bindState.sets[set.set].offsetCnt == offsetCnt;
                if (sameSet && offsetCnt > 0) {
                    for (uint32_t oi = 0; oi < offsetCnt; ++oi) {
                        if (bindState.sets[set.set].offsets[oi] != set.offsets[oi]) {
                            sameSet = false;
                            break;
                        }
                    }
                }
                if (!sameSet) {
                    fn.vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, draw.layout, set.set, 1, &set.descriptor, offsetCnt,
                                               set.offsets.data());
                    if (set.set < MAX_SHADER_SETS) {
                        bindState.sets[set.set] = {set.descriptor, set.offsets.data(), offsetCnt};
                    }
                }
            }
            if (bindlessEnabled && draw.bindBindlessSet && !bindState.boundBindlessSet) {
                const auto *bindless = device.GetBindlessTable();
                if (bindless && bindless->GetIndexingDescriptorSet() != VK_NULL_HANDLE) {
                    const VkDescriptorSet set4 = bindless->GetIndexingDescriptorSet();
                    fn.vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, draw.layout, MAX_SHADER_SETS, 1, &set4, 0, nullptr);
                    bindState.boundBindlessSet = true;
                }
            }
            if (draw.pushConstantSize > 0 && draw.pushConstantStages != 0) {
                fn.vkCmdPushConstants(command, draw.layout, draw.pushConstantStages, 0u, draw.pushConstantSize, draw.pushConstants.data.data());
            }
            if (!draw.vertices.empty()) {
                bool sameVertices = draw.vertices.size() == boundVertexCount && boundVertices != nullptr;
                for (size_t vi = 0; sameVertices && vi < boundVertexCount; ++vi) {
                    if (boundVertices[vi] != draw.vertices[vi] || boundVertexOffsets[vi] != draw.vertexOffsets[vi])
                        sameVertices = false;
                }
                if (!sameVertices) {
                    fn.vkCmdBindVertexBuffers(command, 0, static_cast<uint32_t>(draw.vertices.size()), draw.vertices.data(),
                                              draw.vertexOffsets.data());
                    boundVertices      = draw.vertices.data();
                    boundVertexOffsets = draw.vertexOffsets.data();
                    boundVertexCount   = draw.vertices.size();
                }
            }
            if (draw.index) {
                if (draw.index != boundIndex || draw.indexOffset != boundIndexOffset || draw.indexType != boundIndexType) {
                    fn.vkCmdBindIndexBuffer(command, draw.index, draw.indexOffset, draw.indexType);
                    boundIndex       = draw.index;
                    boundIndexOffset = draw.indexOffset;
                    boundIndexType   = draw.indexType;
                }
                if (draw.indirect != VK_NULL_HANDLE)
                    fn.vkCmdDrawIndexedIndirect(command, draw.indirect, draw.indirectOffset, draw.indirectDrawCount, draw.indirectStride);
                else
                    fn.vkCmdDrawIndexed(command, draw.indexed.indexCount, draw.indexed.instanceCount, draw.indexed.firstIndex,
                                        draw.indexed.vertexOffset, draw.indexed.firstInstance);
            } else if (draw.indirect != VK_NULL_HANDLE) {
                fn.vkCmdDrawIndirect(command, draw.indirect, draw.indirectOffset, draw.indirectDrawCount, draw.indirectStride);
            } else {
                fn.vkCmdDraw(command, draw.command.vertexCount, draw.command.instanceCount, draw.command.firstVertex, draw.command.firstInstance);
            }
        }
    }
    std::variant<FrameError, FrameNoWork, VulkanPreparedCompile> PrepareVulkanCompile(VulkanDevice                    &device,
                                                                                      VulkanFrameContext              &ctx,
                                                                                      const FrozenFrameGraph          &graph,
                                                                                      const ResolvedFrameGraphHandles &resolved,
                                                                                      bool                             dynamicRendering,
                                                                                      VulkanGraphResources            *reusableResources) noexcept
    {
        auto analysis = AnalyzeFrameGraph(graph);
        if (auto *error = std::get_if<FrameError>(&analysis))
            return std::move(*error);
        auto semantic = std::move(std::get<FrameGraphAnalysis>(analysis));
        if (semantic.livePasses.empty() && semantic.usedBuffers.empty() && semantic.usedImages.empty())
            return FrameNoWork{};
        const auto &data = graph.GetData();

        const auto           &caps                = device.GetCapability();
        const bool            hasDynamicLocalRead = caps.supportsDynamicRenderingLocalRead;
        RenderPassMergePolicy policy{};
        policy.allowPassClustering             = dynamicRendering ? hasDynamicLocalRead : true;
        policy.allowSubpassMerge               = dynamicRendering ? hasDynamicLocalRead : true;
        policy.allowInputAttachments           = caps.supportsTileLocalRead;
        policy.allowDepthInputAttachment       = caps.supportsDepthTileLocalRead;
        policy.allowIndependentOutputRemapping = dynamicRendering ? hasDynamicLocalRead : !caps.tileLocalReadRequiresAlignedSlots;
        policy.allowSparseColorSlots           = dynamicRendering ? hasDynamicLocalRead : true;
        policy.allowTailResolveMerge           = !dynamicRendering;
        policy.supportsMemoryless              = caps.supportsMemoryless;
        policy.elideDeadTransientStores        = true;
        policy.maxColorAttachments             = MAX_COLOR_ATTACHMENTS;
        policy.maxTotalAttachments             = MAX_VULKAN_RENDER_PASS_ATTACHMENTS;
        policy.maxTileColorBytesPerPixel       = caps.maxTileColorBytesPerPixel;
        auto planned = PlanRenderPasses(data, semantic, policy);
        if (auto *error = std::get_if<FrameError>(&planned))
            return std::move(*error);
        auto rpPlan = std::move(std::get<RenderPassPlan>(planned));

        FrameTransientAcquireHints hints{rpPlan.scheduledBufferLifetimes, rpPlan.scheduledImageLifetimes, rpPlan.memorylessImages,
                                         rpPlan.transientInputAttachmentImages};
        std::unique_ptr<VulkanGraphResources> ownedResources;
        VulkanGraphResources                 *resources = reusableResources;
        if (resources) {
            resources->Reset(data, resolved);
        } else {
            ownedResources = std::make_unique<VulkanGraphResources>(device, data, resolved);
            resources      = ownedResources.get();
        }
        const bool allowDepthResolve = device.IsDepthStencilResolveEnabled() && ctx.GetVulkanBackend().GetCapabilities().supportsDepthStencilResolve;
        if (auto error = resources->Resolve(semantic, allowDepthResolve, &hints)) {
            resources->ClearFrameState();
            return std::move(*error);
        }

        auto plan                  = std::make_unique<VulkanCompiledFrame>();
        plan->livePasses           = rpPlan.scheduledPasses;
        plan->finalImageContents   = semantic.finalImageContents;
        plan->mergedRenderPasses   = rpPlan.mergedRenderPasses;
        plan->mergedSubpasses      = rpPlan.mergedSubpasses;
        plan->memorylessImages     = rpPlan.memorylessImageCount;
        plan->memorylessSavedBytes = rpPlan.memorylessSavedBytes;
        plan->elidedStoreOps       = rpPlan.elidedStoreOps;
        return VulkanPreparedCompile{std::move(semantic), std::move(rpPlan), std::move(ownedResources), resources, std::move(plan)};
    }
} // namespace sky::aurora
