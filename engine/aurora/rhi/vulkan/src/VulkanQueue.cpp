//
// Aurora Vulkan Queue.
//

#include <VulkanQueue.h>

#include "VulkanSync.h"
#include <VulkanCommandPool.h>
#include <VulkanConversion.h>
#include <VulkanDevice.h>
#include <VulkanFence.h>
#include <VulkanSemaphore.h>
#include <algorithm>
#include <aurora/rhi/SubmitInfo.h>
#include <core/logger/Logger.h>
#include <vector>

static const char *TAG = "AuroraVulkan";

namespace sky::aurora {

    VulkanQueue::VulkanQueue(VulkanDevice &dev, QueueType t, VkQueue native, uint32_t family)
        : Queue(dev), device(dev), type(t), queue(native), familyIndex(family)
    {
    }

    VulkanQueue::~VulkanQueue() = default;

    void VulkanQueue::Submit(const SubmitInfo &info)
    {
        const auto result = TrySubmit(info);
        if (result.status != QueueSubmitStatus::ACCEPTED)
            LOG_E(TAG, "Queue submission failed: %lld", static_cast<long long>(result.error.nativeCode));
    }

    QueueSubmitResult VulkanQueue::TrySubmit(const SubmitInfo &info) noexcept
    {

        if (info.commandBuffers.size() > UINT32_MAX || info.waitSemaphores.size() > UINT32_MAX || info.signalSemaphores.size() > UINT32_MAX)
            return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};
        for (auto *buffer : info.commandBuffers) {
            if (!buffer || buffer->GetDevice() != &device)
                return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};
        }
        for (const auto *semaphores : {&info.waitSemaphores, &info.signalSemaphores}) {
            for (const auto &entry : *semaphores) {
                if (!entry.semaphore || entry.semaphore->GetDevice() != &device)
                    return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};
            }
        }
        if (info.fence && info.fence->GetDevice() != &device)
            return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};

        std::vector<VkCommandBufferSubmitInfo> cmdInfos;
        cmdInfos.reserve(info.commandBuffers.size());
        for (auto *cb : info.commandBuffers) {
            VkCommandBufferSubmitInfo ci = {};
            ci.sType                     = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
            ci.commandBuffer             = static_cast<VulkanCommandBuffer *>(cb)->GetNativeHandle();
            cmdInfos.push_back(ci);
        }

        bool hasTimelineWait   = false;
        bool hasTimelineSignal = false;
        auto buildSemaInfos    = [](const std::vector<SemaphoreSubmitInfo> &src, bool &hasTimeline) {
            std::vector<VkSemaphoreSubmitInfo> out;
            out.reserve(src.size());
            for (const auto &s : src) {
                auto                 *sema = static_cast<VulkanSemaphore *>(s.semaphore);
                VkSemaphoreSubmitInfo si   = {};
                si.sType                   = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
                si.semaphore               = sema != nullptr ? sema->GetNativeHandle() : VK_NULL_HANDLE;
                const bool isTimeline      = sema != nullptr && sema->GetType() == SemaphoreType::TIMELINE;
                if (isTimeline)
                    hasTimeline = true;
                si.value       = isTimeline ? s.value : 0u;
                si.stageMask   = FromPipelineStageFlags2(s.stageMask);
                si.deviceIndex = 0;
                out.push_back(si);
            }
            return out;
        };

        auto waitInfos   = buildSemaInfos(info.waitSemaphores, hasTimelineWait);
        auto signalInfos = buildSemaInfos(info.signalSemaphores, hasTimelineSignal);

        VkSubmitInfo2 submit            = {};
        submit.sType                    = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        submit.waitSemaphoreInfoCount   = static_cast<uint32_t>(waitInfos.size());
        submit.pWaitSemaphoreInfos      = waitInfos.data();
        submit.commandBufferInfoCount   = static_cast<uint32_t>(cmdInfos.size());
        submit.pCommandBufferInfos      = cmdInfos.data();
        submit.signalSemaphoreInfoCount = static_cast<uint32_t>(signalInfos.size());
        submit.pSignalSemaphoreInfos    = signalInfos.data();

        VkFence fence = VK_NULL_HANDLE;
        if (info.fence != nullptr) {
            fence = static_cast<VulkanFence *>(info.fence)->GetNativeHandle();
        }

        const VkResult result = VulkanSync::QueueSubmit(device, queue, submit, fence, hasTimelineWait, hasTimelineSignal);
        if (result == VK_SUCCESS)
            return {QueueSubmitStatus::ACCEPTED};
        if (result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY)
            return {QueueSubmitStatus::REJECTED, {GpuErrorCode::OUT_OF_MEMORY, result}};
        return {QueueSubmitStatus::REJECTED, {result == VK_ERROR_DEVICE_LOST ? GpuErrorCode::DEVICE_LOST : GpuErrorCode::NATIVE_ERROR, result}};
    }

    void VulkanQueue::WaitIdle()
    {
        device.GetDeviceFn().vkQueueWaitIdle(queue);
    }

} // namespace sky::aurora
