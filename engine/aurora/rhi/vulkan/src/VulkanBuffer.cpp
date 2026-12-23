//
// Created on 2026/04/02.
//

#include <VulkanBuffer.h>

#include <VulkanConversion.h>
#include <VulkanDevice.h>
#include <VulkanInstance.h>
#include <core/logger/Logger.h>

static const char *TAG = "AuroraVulkan";

namespace sky::aurora {

    const Device *VulkanBuffer::GetDevice() const noexcept
    {
        return &device;
    }

    VulkanBuffer::VulkanBuffer(VulkanDevice &dev) : device(dev), mId(dev.AllocResourceId())
    {
    }

    VulkanBuffer::~VulkanBuffer()
    {
        if (mappedPtr != nullptr && allocation != VK_NULL_HANDLE) {
            vmaUnmapMemory(device.GetAllocator(), allocation);
            mappedPtr = nullptr;
        }
        if (buffer != VK_NULL_HANDLE && allocation != VK_NULL_HANDLE) {
            vmaDestroyBuffer(device.GetAllocator(), buffer, allocation);
        } else if (buffer != VK_NULL_HANDLE && owningHeap) {
            device.GetDeviceFn().vkDestroyBuffer(device.GetNativeHandle(), buffer, nullptr);
        }
        owningHeap = {};
    }

    bool VulkanBuffer::Init(const Descriptor &desc)
    {
        descriptor = desc;
#if SKY_ENABLE_RESOURCE_NAME
        descriptor.name = nullptr;
#endif
        if (desc.size == 0) {
            LOG_E(TAG, "buffer size must be non-zero");
            return false;
        }

        VkBufferCreateInfo bufferCI = {};
        bufferCI.sType              = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferCI.size               = desc.size;
        bufferCI.usage              = FromBufferUsageFlags(desc.usage);
        if (device.IsBufferDeviceAddressEnabled()) {
            bufferCI.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        }
        bufferCI.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        VmaAllocationCreateInfo allocCI = {};
        allocCI.usage                   = FromMemoryType(desc.memory);

        const VkResult res = createResult = vmaCreateBuffer(device.GetAllocator(), &bufferCI, &allocCI, &buffer, &allocation, nullptr);
        if (res != VK_SUCCESS) {
            LOG_E(TAG, "vmaCreateBuffer failed: %d", res);
            return false;
        }
        if (device.IsBufferDeviceAddressEnabled() && device.GetDeviceFn().vkGetBufferDeviceAddress) {
            VkBufferDeviceAddressInfo addrInfo{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
            addrInfo.buffer = buffer;
            deviceAddress   = device.GetDeviceFn().vkGetBufferDeviceAddress(device.GetNativeHandle(), &addrInfo);
        }

#if SKY_ENABLE_RESOURCE_NAME
        if (desc.name != nullptr) {
            const auto &instanceFn = device.GetVulkanInstance().GetInstanceFn();
            if (instanceFn.vkSetDebugUtilsObjectNameEXT != nullptr) {
                VkDebugUtilsObjectNameInfoEXT nameInfo = {};
                nameInfo.sType                         = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
                nameInfo.objectType                    = VK_OBJECT_TYPE_BUFFER;
                nameInfo.objectHandle                  = reinterpret_cast<uint64_t>(buffer);
                nameInfo.pObjectName                   = desc.name;
                instanceFn.vkSetDebugUtilsObjectNameEXT(device.GetNativeHandle(), &nameInfo);
            }
        }
#endif

        return true;
    }

    bool VulkanBuffer::InitAliased(TransientMemoryHeap &heap, VmaAllocation heapAllocation, uint64_t offset, const Descriptor &desc)
    {
        descriptor = desc;
#if SKY_ENABLE_RESOURCE_NAME
        descriptor.name = nullptr;
#endif
        if (desc.size == 0 || heapAllocation == VK_NULL_HANDLE) {
            LOG_E(TAG, "invalid aliased buffer size or heap allocation");
            return false;
        }

        VkBufferCreateInfo bufferCI = {};
        bufferCI.sType              = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferCI.size               = desc.size;
        bufferCI.usage              = FromBufferUsageFlags(desc.usage);
        if (device.IsBufferDeviceAddressEnabled()) {
            bufferCI.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        }
        bufferCI.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        const VkResult res = createResult = vmaCreateAliasingBuffer2(device.GetAllocator(), heapAllocation, offset, &bufferCI, &buffer);
        if (res != VK_SUCCESS) {
            LOG_E(TAG, "vmaCreateAliasingBuffer2 failed: %d", res);
            return false;
        }
        if (device.IsBufferDeviceAddressEnabled() && device.GetDeviceFn().vkGetBufferDeviceAddress) {
            VkBufferDeviceAddressInfo addrInfo{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
            addrInfo.buffer = buffer;
            deviceAddress   = device.GetDeviceFn().vkGetBufferDeviceAddress(device.GetNativeHandle(), &addrInfo);
        }

        owningHeap = &heap;
        allocation = VK_NULL_HANDLE;
        return true;
    }

    bool VulkanBuffer::InitDescriptorHeapBuffer(uint64_t size, const char *debugName, uint64_t minAlignment)
    {
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        if (size == 0 || !device.IsDescriptorHeapEnabled() || !device.GetDeviceFn().vkGetBufferDeviceAddress) {
            createResult = VK_ERROR_INITIALIZATION_FAILED;
            return false;
        }
        descriptor        = {};
        descriptor.size   = size;
        descriptor.memory = MemoryType::CPU_TO_GPU;

        VkBufferCreateInfo bufferCI{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufferCI.size        = size;
        bufferCI.usage       = VK_BUFFER_USAGE_DESCRIPTOR_HEAP_BIT_EXT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        bufferCI.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        VmaAllocationCreateInfo allocCI{};
        allocCI.usage         = VMA_MEMORY_USAGE_CPU_TO_GPU;
        allocCI.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

        const VkResult res = createResult =
            minAlignment > 1u
                ? vmaCreateBufferWithAlignment(device.GetAllocator(), &bufferCI, &allocCI, static_cast<VkDeviceSize>(minAlignment), &buffer,
                                               &allocation, nullptr)
                : vmaCreateBuffer(device.GetAllocator(), &bufferCI, &allocCI, &buffer, &allocation, nullptr);
        if (res != VK_SUCCESS) {
            LOG_E(TAG, "vmaCreateBuffer for descriptor heap failed: %d", res);
            return false;
        }
        VkBufferDeviceAddressInfo addrInfo{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        addrInfo.buffer = buffer;
        deviceAddress   = device.GetDeviceFn().vkGetBufferDeviceAddress(device.GetNativeHandle(), &addrInfo);
        if (deviceAddress == 0) {
            LOG_E(TAG, "vkGetBufferDeviceAddress returned 0 for descriptor heap buffer");
            createResult = VK_ERROR_INITIALIZATION_FAILED;
            return false;
        }
    #if SKY_ENABLE_RESOURCE_NAME
        if (debugName != nullptr) {
            const auto &instanceFn = device.GetVulkanInstance().GetInstanceFn();
            if (instanceFn.vkSetDebugUtilsObjectNameEXT != nullptr) {
                VkDebugUtilsObjectNameInfoEXT nameInfo{VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT};
                nameInfo.objectType   = VK_OBJECT_TYPE_BUFFER;
                nameInfo.objectHandle = reinterpret_cast<uint64_t>(buffer);
                nameInfo.pObjectName  = debugName;
                instanceFn.vkSetDebugUtilsObjectNameEXT(device.GetNativeHandle(), &nameInfo);
            }
        }
    #else
        (void)debugName;
    #endif
        if (Map() == nullptr) {
            createResult = mapResult != VK_SUCCESS ? mapResult : VK_ERROR_MEMORY_MAP_FAILED;
            return false;
        }
        return true;
#else
        (void)size;
        (void)debugName;
        (void)minAlignment;
        createResult = VK_ERROR_FEATURE_NOT_PRESENT;
        return false;
#endif
    }

    bool VulkanBuffer::IsHostCoherent() const noexcept
    {
        if (allocation == VK_NULL_HANDLE)
            return false;
        VkMemoryPropertyFlags properties = 0;
        vmaGetAllocationMemoryProperties(device.GetAllocator(), allocation, &properties);
        const auto required = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        return (properties & required) == required;
    }

    uint8_t *VulkanBuffer::Map()
    {
        if (mappedPtr != nullptr) {
            return mappedPtr;
        }
        const VkResult res = mapResult = vmaMapMemory(device.GetAllocator(), allocation, reinterpret_cast<void **>(&mappedPtr));
        if (res != VK_SUCCESS) {
            LOG_E(TAG, "vmaMapMemory failed: %d", res);
            return nullptr;
        }
        return mappedPtr;
    }

    void VulkanBuffer::UnMap()
    {
        if (mappedPtr != nullptr) {
            vmaUnmapMemory(device.GetAllocator(), allocation);
            mappedPtr = nullptr;
        }
    }

} // namespace sky::aurora
