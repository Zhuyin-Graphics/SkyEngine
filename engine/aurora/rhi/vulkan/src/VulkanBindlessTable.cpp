#include "VulkanBindlessTable.h"

#include <VulkanBuffer.h>
#include <VulkanDevice.h>
#include <VulkanImage.h>
#include <VulkanSampler.h>

#include <algorithm>
#include <vector>

namespace sky::aurora {

    VulkanBindlessTable::VulkanBindlessTable(VulkanDevice &device) : device(device)
    {
    }

    VulkanBindlessTable::~VulkanBindlessTable()
    {
        Shutdown();
    }

    void VulkanBindlessTable::Shutdown() noexcept
    {
        std::unique_lock lock(tableMutex);
        ShutdownLocked();
    }

    void VulkanBindlessTable::ShutdownLocked() noexcept
    {
        const auto &fn     = device.GetDeviceFn();
        VkDevice    native = device.GetNativeHandle();
        if (native != VK_NULL_HANDLE) {
            if (indexingPool != VK_NULL_HANDLE) {
                fn.vkDestroyDescriptorPool(native, indexingPool, nullptr);
                indexingPool = VK_NULL_HANDLE;
                indexingSet  = VK_NULL_HANDLE;
            }
            if (indexingLayout != VK_NULL_HANDLE) {
                fn.vkDestroyDescriptorSetLayout(native, indexingLayout, nullptr);
                indexingLayout = VK_NULL_HANDLE;
            }
        }
        slots.Clear();
        capability             = BindlessCapability::NONE;
        indexingUniformBuffers = false;
    }

    bool VulkanBindlessTable::InitDescriptorIndexing(uint32_t maxResources, uint32_t maxSamplers, bool supportUniformBuffers)
    {
        std::unique_lock lock(tableMutex);
        ShutdownLocked();
        if (maxResources == 0u || maxSamplers == 0u) {
            return false;
        }
        const auto &fn     = device.GetDeviceFn();
        VkDevice    native = device.GetNativeHandle();
        if (!native || !fn.vkCreateDescriptorSetLayout || !fn.vkCreateDescriptorPool || !fn.vkAllocateDescriptorSets) {
            return false;
        }

        const VkShaderStageFlags allStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        std::vector<VkDescriptorBindingFlags>     bindingFlags;
        std::vector<VkDescriptorPoolSize>         poolSizes;

        auto addBinding = [&](uint32_t binding, VkDescriptorType type, uint32_t count) {
            VkDescriptorSetLayoutBinding b{};
            b.binding         = binding;
            b.descriptorType  = type;
            b.descriptorCount = count;
            b.stageFlags      = allStages;
            bindings.push_back(b);
            bindingFlags.push_back(VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
                                   VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT);
            poolSizes.push_back({type, count});
        };

        addBinding(0u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, maxResources);
        addBinding(1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, maxResources);
        addBinding(2u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, maxResources);
        addBinding(3u, VK_DESCRIPTOR_TYPE_SAMPLER, maxSamplers);
        if (supportUniformBuffers) {
            addBinding(4u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, maxResources);
        }

        VkDescriptorSetLayoutBindingFlagsCreateInfo flagsInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
        flagsInfo.bindingCount  = static_cast<uint32_t>(bindingFlags.size());
        flagsInfo.pBindingFlags = bindingFlags.data();

        VkDescriptorSetLayoutCreateInfo layoutCI{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        layoutCI.pNext        = &flagsInfo;
        layoutCI.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        layoutCI.bindingCount = static_cast<uint32_t>(bindings.size());
        layoutCI.pBindings    = bindings.data();

        if (fn.vkCreateDescriptorSetLayout(native, &layoutCI, nullptr, &indexingLayout) != VK_SUCCESS) {
            ShutdownLocked();
            return false;
        }

        VkDescriptorPoolCreateInfo poolCI{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolCI.flags         = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        poolCI.maxSets       = 1u;
        poolCI.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
        poolCI.pPoolSizes    = poolSizes.data();
        if (fn.vkCreateDescriptorPool(native, &poolCI, nullptr, &indexingPool) != VK_SUCCESS) {
            ShutdownLocked();
            return false;
        }

        VkDescriptorSetAllocateInfo allocCI{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocCI.descriptorPool     = indexingPool;
        allocCI.descriptorSetCount = 1u;
        allocCI.pSetLayouts        = &indexingLayout;
        if (fn.vkAllocateDescriptorSets(native, &allocCI, &indexingSet) != VK_SUCCESS) {
            ShutdownLocked();
            return false;
        }

        indexingUniformBuffers = supportUniformBuffers;
        slots.Reset(maxResources, maxSamplers);
        capability = BindlessCapability::DESCRIPTOR_INDEXING;
        return true;
    }

    std::variant<FrameError, BindlessHandle> VulkanBindlessTable::RegisterImage(Image *image, BindlessResourceKind kind)
    {
        if (kind != BindlessResourceKind::SAMPLED_IMAGE && kind != BindlessResourceKind::STORAGE_IMAGE) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless image requires SAMPLED_IMAGE or STORAGE_IMAGE kind"};
        }
        if (!image || image->GetDevice() != &device) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless image belongs to another device or is null"};
        }
        auto       *vkImage = static_cast<VulkanImage *>(image);
        const auto &desc    = vkImage->GetDescriptor();
        const bool  storage = kind == BindlessResourceKind::STORAGE_IMAGE;
        if (!desc.usage.TestBit(storage ? ImageUsageFlagBit::STORAGE : ImageUsageFlagBit::SAMPLED)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless image lacks required SAMPLED or STORAGE usage"};
        }

        std::shared_lock lock(tableMutex);
        if (capability == BindlessCapability::NONE) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan bindless table is not initialized"};
        }
        auto allocated = slots.Allocate(kind, vkImage->GetId());
        if (const auto *err = std::get_if<FrameError>(&allocated)) {
            return *err;
        }
        const auto handle = std::get<BindlessHandle>(allocated);

        const VkImageViewCreateInfo viewCI = vkImage->BuildDefaultViewCreateInfo(!storage);
        const VulkanImageViewKey    viewKey{viewCI.viewType, viewCI.subresourceRange.aspectMask, viewCI.subresourceRange.baseMipLevel,
                                            viewCI.subresourceRange.levelCount, viewCI.subresourceRange.baseArrayLayer,
                                            viewCI.subresourceRange.layerCount};
        VkImageView                 view = VK_NULL_HANDLE;
        if (vkImage->GetOrCreateView(viewKey, view) != VK_SUCCESS || view == VK_NULL_HANDLE) {
            (void)slots.Free(handle);
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless image failed to resolve VkImageView"};
        }
        VkDescriptorImageInfo imgInfo{};
        imgInfo.imageView   = view;
        imgInfo.imageLayout = storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet          = indexingSet;
        write.dstBinding      = storage ? 1u : 0u;
        write.dstArrayElement = handle.index;
        write.descriptorCount = 1u;
        write.descriptorType  = storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        write.pImageInfo      = &imgInfo;
        {
            std::lock_guard wlock(indexingWriteMutex);
            device.GetDeviceFn().vkUpdateDescriptorSets(device.GetNativeHandle(), 1u, &write, 0u, nullptr);
        }
        return handle;
    }

    std::variant<FrameError, BindlessHandle>
    VulkanBindlessTable::RegisterBuffer(Buffer *buffer, BindlessResourceKind kind, uint64_t offset, uint64_t range)
    {
        if (kind != BindlessResourceKind::STORAGE_BUFFER && kind != BindlessResourceKind::UNIFORM_BUFFER) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer requires STORAGE_BUFFER or UNIFORM_BUFFER kind"};
        }
        if (!buffer || buffer->GetDevice() != &device) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer belongs to another device or is null"};
        }
        auto      *vkBuf   = static_cast<VulkanBuffer *>(buffer);
        const bool uniform = kind == BindlessResourceKind::UNIFORM_BUFFER;
        if (!vkBuf->GetDescriptor().usage.TestBit(uniform ? BufferUsageFlagBit::UNIFORM : BufferUsageFlagBit::STORAGE)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer lacks required UNIFORM or STORAGE usage"};
        }
        if (offset >= vkBuf->GetSize()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer offset exceeds buffer size"};
        }
        const uint64_t resolvedRange = range == 0u ? (vkBuf->GetSize() - offset) : range;
        if (resolvedRange == 0u || resolvedRange > vkBuf->GetSize() - offset) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer range exceeds buffer size"};
        }
        const uint64_t align    = std::max<uint64_t>(1u, uniform ? device.GetLimits().minUniformBufferOffsetAlignment
                                                                 : device.GetLimits().minStorageBufferOffsetAlignment);
        const uint64_t maxRange = uniform ? device.GetLimits().maxUniformBufferRange : device.GetLimits().maxStorageBufferRange;
        if ((offset % align) != 0u || resolvedRange > maxRange) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer offset alignment or range exceeds device limits"};
        }

        std::shared_lock lock(tableMutex);
        if (capability == BindlessCapability::NONE) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan bindless table is not initialized"};
        }
        if (uniform && !indexingUniformBuffers) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan descriptor indexing device does not support uniform buffer update-after-bind"};
        }

        auto allocated = slots.Allocate(kind, vkBuf->GetId());
        if (const auto *err = std::get_if<FrameError>(&allocated)) {
            return *err;
        }
        const auto handle = std::get<BindlessHandle>(allocated);

        VkDescriptorBufferInfo bufInfo{vkBuf->GetNativeHandle(), offset, resolvedRange};
        VkWriteDescriptorSet   write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet          = indexingSet;
        write.dstBinding      = uniform ? 4u : 2u;
        write.dstArrayElement = handle.index;
        write.descriptorCount = 1u;
        write.descriptorType  = uniform ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        write.pBufferInfo     = &bufInfo;
        {
            std::lock_guard wlock(indexingWriteMutex);
            device.GetDeviceFn().vkUpdateDescriptorSets(device.GetNativeHandle(), 1u, &write, 0u, nullptr);
        }
        return handle;
    }

    std::variant<FrameError, BindlessHandle> VulkanBindlessTable::RegisterSampler(Sampler *sampler)
    {
        if (!sampler || sampler->GetDevice() != &device) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless sampler belongs to another device or is null"};
        }
        auto *vkSmp = static_cast<VulkanSampler *>(sampler);

        std::shared_lock lock(tableMutex);
        if (capability == BindlessCapability::NONE) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan bindless table is not initialized"};
        }
        auto allocated = slots.Allocate(BindlessResourceKind::SAMPLER, vkSmp->GetId());
        if (const auto *err = std::get_if<FrameError>(&allocated)) {
            return *err;
        }
        const auto handle = std::get<BindlessHandle>(allocated);

        VkDescriptorImageInfo smpInfo{};
        smpInfo.sampler = vkSmp->GetNativeHandle();
        if (smpInfo.sampler == VK_NULL_HANDLE) {
            (void)slots.Free(handle);
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless sampler has no native VkSampler"};
        }
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet          = indexingSet;
        write.dstBinding      = 3u;
        write.dstArrayElement = handle.index;
        write.descriptorCount = 1u;
        write.descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLER;
        write.pImageInfo      = &smpInfo;
        {
            std::lock_guard wlock(indexingWriteMutex);
            device.GetDeviceFn().vkUpdateDescriptorSets(device.GetNativeHandle(), 1u, &write, 0u, nullptr);
        }
        return handle;
    }

    FrameOperationResult VulkanBindlessTable::Unregister(BindlessHandle handle) noexcept
    {
        std::shared_lock lock(tableMutex);
        if (capability == BindlessCapability::NONE) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan bindless table is not initialized"};
        }
        return slots.Free(handle);
    }

    FrameOperationResult VulkanBindlessTable::BeginRetire(BindlessHandle handle) noexcept
    {
        std::shared_lock lock(tableMutex);
        if (capability == BindlessCapability::NONE) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan bindless table is not initialized"};
        }
        return slots.BeginRetire(handle);
    }

    void VulkanBindlessTable::FinishRetire(BindlessResourceKind kind, uint32_t index) noexcept
    {
        std::shared_lock lock(tableMutex);
        if (capability == BindlessCapability::NONE) {
            return;
        }
        slots.FinishRetire(kind, index);
    }

} // namespace sky::aurora
