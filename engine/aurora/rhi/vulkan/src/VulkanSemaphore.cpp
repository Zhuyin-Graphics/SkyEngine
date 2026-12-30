//
// Created on 2026/03/29.
//

#include <VulkanSemaphore.h>

#include "VulkanAllocationCallbacks.h"
#include <VulkanDevice.h>
#include <core/logger/Logger.h>
#include <core/platform/Platform.h>

static const char *TAG = "AuroraVulkan";

namespace sky::aurora {

    const Device *VulkanSemaphore::GetDevice() const noexcept
    {
        return &device;
    }

    VulkanSemaphore::VulkanSemaphore(VulkanDevice &dev) : device(dev)
    {
    }

    VulkanSemaphore::~VulkanSemaphore()
    {
        if (semaphore != VK_NULL_HANDLE) {
            device.GetDeviceFn().vkDestroySemaphore(device.GetNativeHandle(), semaphore, GetVulkanAllocationCallbacks());
        }
    }

    bool VulkanSemaphore::Init(const Descriptor &desc)
    {
        type = desc.type;

        VkSemaphoreTypeCreateInfo typeInfo   = {};
        VkSemaphoreCreateInfo     createInfo = {};
        createInfo.sType                     = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        if (type == SemaphoreType::TIMELINE) {
            typeInfo.sType         = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
            typeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            typeInfo.initialValue  = desc.initialValue;
            createInfo.pNext       = &typeInfo;
        }

        VkResult result = device.GetDeviceFn().vkCreateSemaphore(device.GetNativeHandle(), &createInfo, GetVulkanAllocationCallbacks(), &semaphore);
        if (result != VK_SUCCESS) {
            LOG_E(TAG, "failed to create VkSemaphore (type=%u), error: %d", static_cast<uint32_t>(type), result);
            return false;
        }
        return true;
    }

    void VulkanSemaphore::Signal(uint64_t value)
    {
        SKY_ASSERT(type == SemaphoreType::TIMELINE);
        if (!device.GetDeviceFn().vkSignalSemaphore) {
            return;
        }
        VkSemaphoreSignalInfo signalInfo = {};
        signalInfo.sType                 = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
        signalInfo.semaphore             = semaphore;
        signalInfo.value                 = value;

        device.GetDeviceFn().vkSignalSemaphore(device.GetNativeHandle(), &signalInfo);
    }

} // namespace sky::aurora
