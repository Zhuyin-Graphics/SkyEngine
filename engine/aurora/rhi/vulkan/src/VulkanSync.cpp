#include "VulkanSync.h"

#include <VulkanBuffer.h>
#include <VulkanDevice.h>
#include <VulkanImage.h>
#include <core/template/SmallVector.h>
#include <rdg/VulkanRenderBackend.h>

namespace sky::aurora {
    namespace {
        bool HasNoMemoryAccessStage(VkPipelineStageFlags2 stage2) noexcept
        {
            return stage2 == VK_PIPELINE_STAGE_2_NONE || stage2 == VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT ||
                   stage2 == VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
        }
    } // namespace

    VkPipelineStageFlags VulkanSync::TranslateStageMask2To1(VkPipelineStageFlags2 stage2,
                                                            bool                  isSrc,
                                                            bool                  hasGeometryShader,
                                                            bool                  hasTessellationShader) noexcept
    {
        if (stage2 == VK_PIPELINE_STAGE_2_NONE) {
            return isSrc ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        }

        VkPipelineStageFlags stage1 = 0;
        if (stage2 & VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT) {
            stage1 |= VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        }
        if (stage2 & VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT) {
            stage1 |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
        }
        if (stage2 & (VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT |
                      VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT)) {
            stage1 |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
        }
        if (stage2 & VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT) {
            stage1 |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
        }
        if (hasTessellationShader && (stage2 & VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT)) {
            stage1 |= VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT;
        }
        if (hasTessellationShader && (stage2 & VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT)) {
            stage1 |= VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;
        }
        if (hasGeometryShader && (stage2 & VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT)) {
            stage1 |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
        }
        if (stage2 & VK_PIPELINE_STAGE_2_PRE_RASTERIZATION_SHADERS_BIT) {
            stage1 |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
            if (hasTessellationShader) {
                stage1 |= VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;
            }
            if (hasGeometryShader) {
                stage1 |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
            }
        }
        if (stage2 & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT) {
            stage1 |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        }
        if (stage2 & VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT) {
            stage1 |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
        }
        if (stage2 & VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT) {
            stage1 |= VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        }
        if (stage2 & VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT) {
            stage1 |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        }
        if (stage2 & VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT) {
            stage1 |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        }
        if (stage2 & (VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT |
                      VK_PIPELINE_STAGE_2_RESOLVE_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT)) {
            stage1 |= VK_PIPELINE_STAGE_TRANSFER_BIT;
        }
        if (stage2 & VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT) {
            stage1 |= VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        }
        if (stage2 & VK_PIPELINE_STAGE_2_HOST_BIT) {
            stage1 |= VK_PIPELINE_STAGE_HOST_BIT;
        }
        if (stage2 & VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT) {
            stage1 |= VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
        }
        if (stage2 & VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT) {
            stage1 |= VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        }
        if (stage1 == 0) {
            stage1 = isSrc ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        }
        return stage1;
    }

    VkAccessFlags VulkanSync::TranslateAccessMask2To1(VkAccessFlags2 access2) noexcept
    {
        if (access2 == VK_ACCESS_2_NONE) {
            return 0;
        }

        VkAccessFlags access1 = 0;
        if (access2 & VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT) {
            access1 |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
        }
        if (access2 & VK_ACCESS_2_INDEX_READ_BIT) {
            access1 |= VK_ACCESS_INDEX_READ_BIT;
        }
        if (access2 & VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT) {
            access1 |= VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
        }
        if (access2 & VK_ACCESS_2_UNIFORM_READ_BIT) {
            access1 |= VK_ACCESS_UNIFORM_READ_BIT;
        }
        if (access2 & VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT) {
            access1 |= VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
        }
        if (access2 & (VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT)) {
            access1 |= VK_ACCESS_SHADER_READ_BIT;
        }
        if (access2 & (VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT)) {
            access1 |= VK_ACCESS_SHADER_WRITE_BIT;
        }
        if (access2 & VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT) {
            access1 |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
        }
        if (access2 & VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT) {
            access1 |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        }
        if (access2 & VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT) {
            access1 |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        }
        if (access2 & VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT) {
            access1 |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        }
        if (access2 & VK_ACCESS_2_TRANSFER_READ_BIT) {
            access1 |= VK_ACCESS_TRANSFER_READ_BIT;
        }
        if (access2 & VK_ACCESS_2_TRANSFER_WRITE_BIT) {
            access1 |= VK_ACCESS_TRANSFER_WRITE_BIT;
        }
        if (access2 & VK_ACCESS_2_HOST_READ_BIT) {
            access1 |= VK_ACCESS_HOST_READ_BIT;
        }
        if (access2 & VK_ACCESS_2_HOST_WRITE_BIT) {
            access1 |= VK_ACCESS_HOST_WRITE_BIT;
        }
        if (access2 & VK_ACCESS_2_MEMORY_READ_BIT) {
            access1 |= VK_ACCESS_MEMORY_READ_BIT;
        }
        if (access2 & VK_ACCESS_2_MEMORY_WRITE_BIT) {
            access1 |= VK_ACCESS_MEMORY_WRITE_BIT;
        }
        return access1;
    }

    void VulkanSync::TranslateDependencyInfo(const VkDependencyInfo &dep2,
                                             VulkanSync1Barriers    &out,
                                             bool                    hasGeometryShader,
                                             bool                    hasTessellationShader)
    {
        out.Clear();
        if (dep2.memoryBarrierCount == 0 && dep2.bufferMemoryBarrierCount == 0 && dep2.imageMemoryBarrierCount == 0) {
            return;
        }

        VkPipelineStageFlags srcUnion = 0;
        VkPipelineStageFlags dstUnion = 0;

        out.memory.reserve(dep2.memoryBarrierCount);
        for (uint32_t i = 0; i < dep2.memoryBarrierCount; ++i) {
            const auto &m = dep2.pMemoryBarriers[i];
            srcUnion |= TranslateStageMask2To1(m.srcStageMask, true, hasGeometryShader, hasTessellationShader);
            dstUnion |= TranslateStageMask2To1(m.dstStageMask, false, hasGeometryShader, hasTessellationShader);
            VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            b.srcAccessMask = HasNoMemoryAccessStage(m.srcStageMask) ? 0 : TranslateAccessMask2To1(m.srcAccessMask);
            b.dstAccessMask = HasNoMemoryAccessStage(m.dstStageMask) ? 0 : TranslateAccessMask2To1(m.dstAccessMask);
            out.memory.push_back(b);
        }

        out.buffers.reserve(dep2.bufferMemoryBarrierCount);
        for (uint32_t i = 0; i < dep2.bufferMemoryBarrierCount; ++i) {
            const auto &bb = dep2.pBufferMemoryBarriers[i];
            srcUnion |= TranslateStageMask2To1(bb.srcStageMask, true, hasGeometryShader, hasTessellationShader);
            dstUnion |= TranslateStageMask2To1(bb.dstStageMask, false, hasGeometryShader, hasTessellationShader);
            VkBufferMemoryBarrier b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
            b.srcAccessMask       = HasNoMemoryAccessStage(bb.srcStageMask) ? 0 : TranslateAccessMask2To1(bb.srcAccessMask);
            b.dstAccessMask       = HasNoMemoryAccessStage(bb.dstStageMask) ? 0 : TranslateAccessMask2To1(bb.dstAccessMask);
            b.srcQueueFamilyIndex = bb.srcQueueFamilyIndex;
            b.dstQueueFamilyIndex = bb.dstQueueFamilyIndex;
            b.buffer              = bb.buffer;
            b.offset              = bb.offset;
            b.size                = bb.size;
            out.buffers.push_back(b);
        }

        out.images.reserve(dep2.imageMemoryBarrierCount);
        for (uint32_t i = 0; i < dep2.imageMemoryBarrierCount; ++i) {
            const auto &ib = dep2.pImageMemoryBarriers[i];
            srcUnion |= TranslateStageMask2To1(ib.srcStageMask, true, hasGeometryShader, hasTessellationShader);
            dstUnion |= TranslateStageMask2To1(ib.dstStageMask, false, hasGeometryShader, hasTessellationShader);
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask       = HasNoMemoryAccessStage(ib.srcStageMask) ? 0 : TranslateAccessMask2To1(ib.srcAccessMask);
            b.dstAccessMask       = HasNoMemoryAccessStage(ib.dstStageMask) ? 0 : TranslateAccessMask2To1(ib.dstAccessMask);
            b.oldLayout           = ib.oldLayout;
            b.newLayout           = ib.newLayout;
            b.srcQueueFamilyIndex = ib.srcQueueFamilyIndex;
            b.dstQueueFamilyIndex = ib.dstQueueFamilyIndex;
            b.image               = ib.image;
            b.subresourceRange    = ib.subresourceRange;
            out.images.push_back(b);
        }

        out.srcStageMask    = srcUnion ? srcUnion : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        out.dstStageMask    = dstUnion ? dstUnion : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        out.dependencyFlags = dep2.dependencyFlags;
        out.valid           = true;
    }

    void VulkanSync::CmdPipelineBarrier(const VulkanDevice &device, VkCommandBuffer command, const VkDependencyInfo &dep2) noexcept
    {
        if (dep2.memoryBarrierCount == 0 && dep2.bufferMemoryBarrierCount == 0 && dep2.imageMemoryBarrierCount == 0) {
            return;
        }
        const auto &fn = device.GetDeviceFn();
        if (device.IsSynchronization2Enabled() && fn.vkCmdPipelineBarrier2) {
            fn.vkCmdPipelineBarrier2(command, &dep2);
            return;
        }
        if (!fn.vkCmdPipelineBarrier) {
            return;
        }

        const bool hasGeom = device.HasGeometryShader();
        const bool hasTess = device.HasTessellationShader();
        VkPipelineStageFlags                 srcUnion = 0;
        VkPipelineStageFlags                 dstUnion = 0;
        SmallVector<VkMemoryBarrier, 4>      mems;
        SmallVector<VkBufferMemoryBarrier, 8> bufs;
        SmallVector<VkImageMemoryBarrier, 8> imgs;

        mems.reserve(dep2.memoryBarrierCount);
        for (uint32_t i = 0; i < dep2.memoryBarrierCount; ++i) {
            const auto &m = dep2.pMemoryBarriers[i];
            srcUnion |= TranslateStageMask2To1(m.srcStageMask, true, hasGeom, hasTess);
            dstUnion |= TranslateStageMask2To1(m.dstStageMask, false, hasGeom, hasTess);
            VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            b.srcAccessMask = HasNoMemoryAccessStage(m.srcStageMask) ? 0 : TranslateAccessMask2To1(m.srcAccessMask);
            b.dstAccessMask = HasNoMemoryAccessStage(m.dstStageMask) ? 0 : TranslateAccessMask2To1(m.dstAccessMask);
            mems.push_back(b);
        }

        bufs.reserve(dep2.bufferMemoryBarrierCount);
        for (uint32_t i = 0; i < dep2.bufferMemoryBarrierCount; ++i) {
            const auto &bb = dep2.pBufferMemoryBarriers[i];
            srcUnion |= TranslateStageMask2To1(bb.srcStageMask, true, hasGeom, hasTess);
            dstUnion |= TranslateStageMask2To1(bb.dstStageMask, false, hasGeom, hasTess);
            VkBufferMemoryBarrier b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
            b.srcAccessMask       = HasNoMemoryAccessStage(bb.srcStageMask) ? 0 : TranslateAccessMask2To1(bb.srcAccessMask);
            b.dstAccessMask       = HasNoMemoryAccessStage(bb.dstStageMask) ? 0 : TranslateAccessMask2To1(bb.dstAccessMask);
            b.srcQueueFamilyIndex = bb.srcQueueFamilyIndex;
            b.dstQueueFamilyIndex = bb.dstQueueFamilyIndex;
            b.buffer              = bb.buffer;
            b.offset              = bb.offset;
            b.size                = bb.size;
            bufs.push_back(b);
        }

        imgs.reserve(dep2.imageMemoryBarrierCount);
        for (uint32_t i = 0; i < dep2.imageMemoryBarrierCount; ++i) {
            const auto &ib = dep2.pImageMemoryBarriers[i];
            srcUnion |= TranslateStageMask2To1(ib.srcStageMask, true, hasGeom, hasTess);
            dstUnion |= TranslateStageMask2To1(ib.dstStageMask, false, hasGeom, hasTess);
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask       = HasNoMemoryAccessStage(ib.srcStageMask) ? 0 : TranslateAccessMask2To1(ib.srcAccessMask);
            b.dstAccessMask       = HasNoMemoryAccessStage(ib.dstStageMask) ? 0 : TranslateAccessMask2To1(ib.dstAccessMask);
            b.oldLayout           = ib.oldLayout;
            b.newLayout           = ib.newLayout;
            b.srcQueueFamilyIndex = ib.srcQueueFamilyIndex;
            b.dstQueueFamilyIndex = ib.dstQueueFamilyIndex;
            b.image               = ib.image;
            b.subresourceRange    = ib.subresourceRange;
            imgs.push_back(b);
        }

        fn.vkCmdPipelineBarrier(command, srcUnion ? srcUnion : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                dstUnion ? dstUnion : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, dep2.dependencyFlags,
                                static_cast<uint32_t>(mems.size()), mems.empty() ? nullptr : mems.data(), static_cast<uint32_t>(bufs.size()),
                                bufs.empty() ? nullptr : bufs.data(), static_cast<uint32_t>(imgs.size()), imgs.empty() ? nullptr : imgs.data());
    }

    void VulkanSync::CmdPipelineBarrierCached(const VulkanDevice        &device,
                                              VkCommandBuffer            command,
                                              const VkDependencyInfo    &dep2,
                                              const VulkanSync1Barriers &cached) noexcept
    {
        if (dep2.memoryBarrierCount == 0 && dep2.bufferMemoryBarrierCount == 0 && dep2.imageMemoryBarrierCount == 0) {
            return;
        }
        const auto &fn = device.GetDeviceFn();
        if (device.IsSynchronization2Enabled() && fn.vkCmdPipelineBarrier2) {
            fn.vkCmdPipelineBarrier2(command, &dep2);
            return;
        }
        if (cached.valid && fn.vkCmdPipelineBarrier) {
            fn.vkCmdPipelineBarrier(command, cached.srcStageMask, cached.dstStageMask, cached.dependencyFlags,
                                    static_cast<uint32_t>(cached.memory.size()), cached.memory.empty() ? nullptr : cached.memory.data(),
                                    static_cast<uint32_t>(cached.buffers.size()), cached.buffers.empty() ? nullptr : cached.buffers.data(),
                                    static_cast<uint32_t>(cached.images.size()), cached.images.empty() ? nullptr : cached.images.data());
            return;
        }
        CmdPipelineBarrier(device, command, dep2);
    }

    VkResult VulkanSync::QueueSubmit(const VulkanDevice  &device,
                                     VkQueue              queue,
                                     const VkSubmitInfo2 &submit2,
                                     VkFence              fence,
                                     bool                 hasTimelineWait,
                                     bool                 hasTimelineSignal) noexcept
    {
        const auto &fn = device.GetDeviceFn();
        if (device.IsSynchronization2Enabled() && fn.vkQueueSubmit2) {
            return fn.vkQueueSubmit2(queue, 1u, &submit2, fence);
        }
        if (!fn.vkQueueSubmit) {
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }

        const bool hasGeom = device.HasGeometryShader();
        const bool hasTess = device.HasTessellationShader();

        SmallVector<VkSemaphore, 8>          waitSemas;
        SmallVector<VkPipelineStageFlags, 8> waitStages;
        SmallVector<uint64_t, 8>             waitValues;
        SmallVector<VkCommandBuffer, 8>      cmdBufs;
        SmallVector<VkSemaphore, 8>          signalSemas;
        SmallVector<uint64_t, 8>             signalValues;

        bool anyTimelineWait   = hasTimelineWait;
        bool anyTimelineSignal = hasTimelineSignal;

        waitSemas.reserve(submit2.waitSemaphoreInfoCount);
        waitStages.reserve(submit2.waitSemaphoreInfoCount);
        waitValues.reserve(submit2.waitSemaphoreInfoCount);
        for (uint32_t i = 0; i < submit2.waitSemaphoreInfoCount; ++i) {
            const auto &w = submit2.pWaitSemaphoreInfos[i];
            waitSemas.push_back(w.semaphore);
            // Unspecified wait stage defaults conservatively to TOP_OF_PIPE so submission work waits.
            waitStages.push_back(TranslateStageMask2To1(w.stageMask, true, hasGeom, hasTess));
            waitValues.push_back(w.value);
            if (w.value != 0u) {
                anyTimelineWait = true;
            }
        }

        cmdBufs.reserve(submit2.commandBufferInfoCount);
        for (uint32_t i = 0; i < submit2.commandBufferInfoCount; ++i) {
            cmdBufs.push_back(submit2.pCommandBufferInfos[i].commandBuffer);
        }

        signalSemas.reserve(submit2.signalSemaphoreInfoCount);
        signalValues.reserve(submit2.signalSemaphoreInfoCount);
        for (uint32_t i = 0; i < submit2.signalSemaphoreInfoCount; ++i) {
            const auto &s = submit2.pSignalSemaphoreInfos[i];
            signalSemas.push_back(s.semaphore);
            signalValues.push_back(s.value);
            if (s.value != 0u) {
                anyTimelineSignal = true;
            }
        }

        VkSubmitInfo submit1{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit1.waitSemaphoreCount   = static_cast<uint32_t>(waitSemas.size());
        submit1.pWaitSemaphores      = waitSemas.empty() ? nullptr : waitSemas.data();
        submit1.pWaitDstStageMask    = waitStages.empty() ? nullptr : waitStages.data();
        submit1.commandBufferCount   = static_cast<uint32_t>(cmdBufs.size());
        submit1.pCommandBuffers      = cmdBufs.empty() ? nullptr : cmdBufs.data();
        submit1.signalSemaphoreCount = static_cast<uint32_t>(signalSemas.size());
        submit1.pSignalSemaphores    = signalSemas.empty() ? nullptr : signalSemas.data();

        VkTimelineSemaphoreSubmitInfo timelineInfo{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        if (anyTimelineWait || anyTimelineSignal) {
            timelineInfo.waitSemaphoreValueCount   = static_cast<uint32_t>(waitValues.size());
            timelineInfo.pWaitSemaphoreValues      = waitValues.empty() ? nullptr : waitValues.data();
            timelineInfo.signalSemaphoreValueCount = static_cast<uint32_t>(signalValues.size());
            timelineInfo.pSignalSemaphoreValues    = signalValues.empty() ? nullptr : signalValues.data();
            submit1.pNext                          = &timelineInfo;
        }

        return fn.vkQueueSubmit(queue, 1u, &submit1, fence);
    }

    void RecordVulkanQfotAcquires(const VulkanDevice                         &device,
                                  VkCommandBuffer                             cmd,
                                  uint32_t                                    transferFamily,
                                  uint32_t                                    gfxFamily,
                                  std::span<const VulkanPendingBufferAcquire> bufAcquires,
                                  std::span<const VulkanPendingImageAcquire>  imgAcquires) noexcept
    {
        SmallVector<VkBufferMemoryBarrier2, 8> bbs;
        SmallVector<VkImageMemoryBarrier2, 8>  ibs;
        bbs.reserve(bufAcquires.size());
        ibs.reserve(imgAcquires.size());
        for (const auto &ba : bufAcquires) {
            VkBufferMemoryBarrier2 bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
            bb.srcStageMask        = VK_PIPELINE_STAGE_2_NONE;
            bb.srcAccessMask       = VK_ACCESS_2_NONE;
            bb.dstStageMask        = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            bb.dstAccessMask       = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            bb.srcQueueFamilyIndex = transferFamily;
            bb.dstQueueFamilyIndex = gfxFamily;
            bb.buffer              = static_cast<VulkanBuffer *>(ba.buffer.Get())->GetNativeHandle();
            bb.offset              = ba.offset;
            bb.size                = ba.size;
            bbs.push_back(bb);
        }
        for (const auto &ia : imgAcquires) {
            VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            ib.srcStageMask        = VK_PIPELINE_STAGE_2_NONE;
            ib.srcAccessMask       = VK_ACCESS_2_NONE;
            ib.dstStageMask        = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            ib.dstAccessMask       = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            ib.oldLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            ib.newLayout           = ia.newLayout;
            ib.srcQueueFamilyIndex = transferFamily;
            ib.dstQueueFamilyIndex = gfxFamily;
            ib.image               = static_cast<VulkanImage *>(ia.image.Get())->GetNativeHandle();
            ib.subresourceRange    = {ia.aspect, ia.mipLevel, 1u, ia.arrayLayer, 1u};
            ibs.push_back(ib);
        }
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.bufferMemoryBarrierCount = static_cast<uint32_t>(bbs.size());
        dep.pBufferMemoryBarriers    = bbs.empty() ? nullptr : bbs.data();
        dep.imageMemoryBarrierCount  = static_cast<uint32_t>(ibs.size());
        dep.pImageMemoryBarriers     = ibs.empty() ? nullptr : ibs.data();
        VulkanSync::CmdPipelineBarrier(device, cmd, dep);
    }

} // namespace sky::aurora
