//
// Created by blues on 2026/3/29.
//

#include <VulkanCommandPool.h>

#include "VulkanAllocationCallbacks.h"
#include <VulkanDevice.h>
#include <core/logger/Logger.h>

static const char *TAG = "AuroraVulkan";

namespace sky::aurora {

    const Device *VulkanCommandBuffer::GetDevice() const noexcept
    {
        return &device;
    }

    // ---- VulkanCommandBuffer ----

    VulkanCommandBuffer::VulkanCommandBuffer(VulkanDevice &device, VkCommandPool pool, VkCommandBuffer cmdBuffer)
        : device(device), pool(pool), cmdBuffer(cmdBuffer)
    {
    }

    VulkanCommandBuffer::~VulkanCommandBuffer()
    {
        if (cmdBuffer != VK_NULL_HANDLE) {
            const auto &fn = device.GetDeviceFn();
            fn.vkFreeCommandBuffers(device.GetNativeHandle(), pool, 1, &cmdBuffer);
        }
    }

    void VulkanCommandBuffer::Begin()
    {
        VkCommandBufferBeginInfo beginInfo = {};
        beginInfo.sType                    = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags                    = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

        device.GetDeviceFn().vkBeginCommandBuffer(cmdBuffer, &beginInfo);
    }

    void VulkanCommandBuffer::End()
    {
        device.GetDeviceFn().vkEndCommandBuffer(cmdBuffer);
    }

    // ---- VulkanCommandPool ----

    VulkanCommandPool::VulkanCommandPool(VulkanDevice            &device,
                                         uint32_t                 queueFamilyIndex,
                                         VkCommandBufferLevel     level,
                                         VkCommandPoolCreateFlags flags)
        : device(device), queueFamilyIndex(queueFamilyIndex), level(level), flags(flags)
    {
    }

    VulkanCommandPool::~VulkanCommandPool()
    {
        for (auto *buffer : allocatedBuffers) {
            delete buffer;
        }
        allocatedBuffers.clear();

        if (pool != VK_NULL_HANDLE) {
            device.GetDeviceFn().vkDestroyCommandPool(device.GetNativeHandle(), pool, GetVulkanAllocationCallbacks());
        }
    }

    bool VulkanCommandPool::Init()
    {
        VkCommandPoolCreateInfo poolInfo = {};
        poolInfo.sType                   = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.queueFamilyIndex        = queueFamilyIndex;
        poolInfo.flags                   = flags;

        VkResult result = device.GetDeviceFn().vkCreateCommandPool(device.GetNativeHandle(), &poolInfo, GetVulkanAllocationCallbacks(), &pool);
        if (result != VK_SUCCESS) {
            LOG_E(TAG, "failed to create VkCommandPool, error: %d", result);
            return false;
        }
        return true;
    }

    GpuOperationResult VulkanCommandPool::TryReset() noexcept
    {
        if (pool == VK_NULL_HANDLE)
            return {{GpuErrorCode::INVALID_ARGUMENT}};
        const auto result = device.GetDeviceFn().vkResetCommandPool(device.GetNativeHandle(), pool, 0);
        if (result == VK_SUCCESS)
            return {};
        const auto code = result == VK_ERROR_DEVICE_LOST                                                     ? GpuErrorCode::DEVICE_LOST
                          : result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY ? GpuErrorCode::OUT_OF_MEMORY
                                                                                                             : GpuErrorCode::NATIVE_ERROR;
        return {{code, static_cast<int64_t>(result)}};
    }

    CommandBuffer *VulkanCommandPool::Allocate()
    {
        VkCommandBufferAllocateInfo allocInfo = {};
        allocInfo.sType                       = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocInfo.commandPool                 = pool;
        allocInfo.level                       = level;
        allocInfo.commandBufferCount          = 1;

        VkCommandBuffer vkCmdBuffer = VK_NULL_HANDLE;
        VkResult        result      = device.GetDeviceFn().vkAllocateCommandBuffers(device.GetNativeHandle(), &allocInfo, &vkCmdBuffer);
        if (result != VK_SUCCESS) {
            LOG_E(TAG, "failed to allocate VkCommandBuffer, error: %d", result);
            return nullptr;
        }

        auto *cmdBuffer = new VulkanCommandBuffer(device, pool, vkCmdBuffer);
        allocatedBuffers.push_back(cmdBuffer);
        return cmdBuffer;
    }

} // namespace sky::aurora
