#include "VulkanBindlessTable.h"

#include <VulkanBuffer.h>
#include <VulkanDevice.h>
#include <VulkanImage.h>
#include <VulkanSampler.h>
#include <core/logger/Logger.h>

#include <algorithm>
#include <vector>

static const char *TAG = "AuroraVulkanBindless";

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
        std::lock_guard lock(writeMutex);
        ShutdownLocked();
    }

    void VulkanBindlessTable::ShutdownLocked() noexcept
    {
        const auto     &fn     = device.GetDeviceFn();
        VkDevice        native = device.GetNativeHandle();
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
        resourceHeapMapped = nullptr;
        samplerHeapMapped  = nullptr;
        resourceHeapBuffer = {};
        samplerHeapBuffer  = {};
        slots.Clear();
        capability             = BindlessCapability::NONE;
        indexingUniformBuffers = false;
    }

    bool VulkanBindlessTable::InitDescriptorHeap(const VulkanDescriptorHeapMetrics &metrics, uint32_t maxResources, uint32_t maxSamplers)
    {
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        std::lock_guard lock(writeMutex);
        ShutdownLocked();
        if (!device.IsDescriptorHeapEnabled() || !metrics.IsValid() || maxResources == 0u || maxSamplers == 0u) {
            return false;
        }
        if (!ComputeVulkanHeapBufferLayout(metrics, maxResources, false, resourceHeapLayout) ||
            !ComputeVulkanHeapBufferLayout(metrics, maxSamplers, true, samplerHeapLayout)) {
            LOG_E(TAG, "Failed to compute VK_EXT_descriptor_heap bindless layout");
            return false;
        }
        CounterPtr<VulkanBuffer> resBuf(new VulkanBuffer(device));
        if (!resBuf->InitDescriptorHeapBuffer(resourceHeapLayout.totalBytes, "Vulkan.BindlessResourceHeap", metrics.resourceHeapAlign)) {
            return false;
        }
        CounterPtr<VulkanBuffer> smpBuf(new VulkanBuffer(device));
        if (!smpBuf->InitDescriptorHeapBuffer(samplerHeapLayout.totalBytes, "Vulkan.BindlessSamplerHeap", metrics.samplerHeapAlign)) {
            return false;
        }
        heapMetrics        = metrics;
        resourceHeapBuffer = std::move(resBuf);
        samplerHeapBuffer  = std::move(smpBuf);
        resourceHeapMapped = resourceHeapBuffer->Map();
        samplerHeapMapped  = samplerHeapBuffer->Map();
        if (!resourceHeapMapped || !samplerHeapMapped) {
            ShutdownLocked();
            return false;
        }
        slots.Reset(maxResources, maxSamplers);
        capability = BindlessCapability::INDEX_HEAP;
        return true;
#else
        (void)metrics;
        (void)maxResources;
        (void)maxSamplers;
        return false;
#endif
    }

    bool VulkanBindlessTable::InitDescriptorIndexing(uint32_t maxResources, uint32_t maxSamplers, bool supportUniformBuffers)
    {
        std::lock_guard lock(writeMutex);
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

        std::lock_guard lock(writeMutex);
        if (capability == BindlessCapability::NONE) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan bindless table is not initialized"};
        }
        auto allocated = slots.Allocate(kind, vkImage->GetId());
        if (const auto *err = std::get_if<FrameError>(&allocated)) {
            return *err;
        }
        const auto handle = std::get<BindlessHandle>(allocated);

        const auto &fn = device.GetDeviceFn();
        if (capability == BindlessCapability::INDEX_HEAP) {
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
            // Sampled depth-stencil descriptors require depth-only aspect per Vulkan spec.
            const VkImageViewCreateInfo viewCI = vkImage->BuildDefaultViewCreateInfo(!storage);
            VkImageDescriptorInfoEXT    imgInfo{VK_STRUCTURE_TYPE_IMAGE_DESCRIPTOR_INFO_EXT};
            imgInfo.pView  = &viewCI;
            imgInfo.layout = storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

            VkResourceDescriptorInfoEXT resInfo{VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT};
            resInfo.type        = storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            resInfo.data.pImage = &imgInfo;

            VkHostAddressRangeEXT dst{};
            dst.address = resourceHeapMapped + uint64_t(handle.index) * heapMetrics.resourceStride;
            dst.size    = static_cast<size_t>(heapMetrics.imageDescriptorSize);

            const VkResult status = fn.vkWriteResourceDescriptorsEXT(device.GetNativeHandle(), 1u, &resInfo, &dst);
            if (status != VK_SUCCESS) {
                (void)slots.Free(handle);
                return FrameError{FrameErrorCode::COMPILE_FAILED, "vkWriteResourceDescriptorsEXT failed for bindless image"};
            }
            return handle;
#else
            (void)slots.Free(handle);
            return FrameError{FrameErrorCode::UNSUPPORTED, "VK_EXT_descriptor_heap unavailable at compile time"};
#endif
        }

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
        fn.vkUpdateDescriptorSets(device.GetNativeHandle(), 1u, &write, 0u, nullptr);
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
        auto       *vkBuf   = static_cast<VulkanBuffer *>(buffer);
        const bool  uniform = kind == BindlessResourceKind::UNIFORM_BUFFER;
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
        const uint64_t align = std::max<uint64_t>(1u, uniform ? device.GetLimits().minUniformBufferOffsetAlignment
                                                              : device.GetLimits().minStorageBufferOffsetAlignment);
        const uint64_t maxRange = uniform ? device.GetLimits().maxUniformBufferRange : device.GetLimits().maxStorageBufferRange;
        if ((offset % align) != 0u || resolvedRange > maxRange) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer offset alignment or range exceeds device limits"};
        }

        std::lock_guard lock(writeMutex);
        if (capability == BindlessCapability::NONE) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan bindless table is not initialized"};
        }
        if (capability == BindlessCapability::DESCRIPTOR_INDEXING && uniform && !indexingUniformBuffers) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan descriptor indexing device does not support uniform buffer update-after-bind"};
        }

        auto allocated = slots.Allocate(kind, vkBuf->GetId());
        if (const auto *err = std::get_if<FrameError>(&allocated)) {
            return *err;
        }
        const auto handle = std::get<BindlessHandle>(allocated);

        const auto &fn = device.GetDeviceFn();
        if (capability == BindlessCapability::INDEX_HEAP) {
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
            const VkDeviceAddress baseAddr = vkBuf->GetDeviceAddress();
            if (baseAddr == 0) {
                (void)slots.Free(handle);
                return FrameError{FrameErrorCode::INVALID_STATE, "Bindless buffer has no valid VkDeviceAddress"};
            }
            VkDeviceAddressRangeEXT     addrRange{baseAddr + offset, resolvedRange};
            VkResourceDescriptorInfoEXT resInfo{VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT};
            resInfo.type               = uniform ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            resInfo.data.pAddressRange = &addrRange;

            VkHostAddressRangeEXT dst{};
            dst.address = resourceHeapMapped + uint64_t(handle.index) * heapMetrics.resourceStride;
            dst.size    = static_cast<size_t>(heapMetrics.bufferDescriptorSize);

            const VkResult status = fn.vkWriteResourceDescriptorsEXT(device.GetNativeHandle(), 1u, &resInfo, &dst);
            if (status != VK_SUCCESS) {
                (void)slots.Free(handle);
                return FrameError{FrameErrorCode::COMPILE_FAILED, "vkWriteResourceDescriptorsEXT failed for bindless buffer"};
            }
            return handle;
#else
            (void)slots.Free(handle);
            return FrameError{FrameErrorCode::UNSUPPORTED, "VK_EXT_descriptor_heap unavailable at compile time"};
#endif
        }

        VkDescriptorBufferInfo bufInfo{vkBuf->GetNativeHandle(), offset, resolvedRange};
        VkWriteDescriptorSet   write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet          = indexingSet;
        write.dstBinding      = uniform ? 4u : 2u;
        write.dstArrayElement = handle.index;
        write.descriptorCount = 1u;
        write.descriptorType  = uniform ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        write.pBufferInfo     = &bufInfo;
        fn.vkUpdateDescriptorSets(device.GetNativeHandle(), 1u, &write, 0u, nullptr);
        return handle;
    }

    std::variant<FrameError, BindlessHandle> VulkanBindlessTable::RegisterSampler(Sampler *sampler)
    {
        if (!sampler || sampler->GetDevice() != &device) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless sampler belongs to another device or is null"};
        }
        auto *vkSmp = static_cast<VulkanSampler *>(sampler);

        std::lock_guard lock(writeMutex);
        if (capability == BindlessCapability::NONE) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan bindless table is not initialized"};
        }
        auto allocated = slots.Allocate(BindlessResourceKind::SAMPLER, vkSmp->GetId());
        if (const auto *err = std::get_if<FrameError>(&allocated)) {
            return *err;
        }
        const auto handle = std::get<BindlessHandle>(allocated);

        const auto &fn = device.GetDeviceFn();
        if (capability == BindlessCapability::INDEX_HEAP) {
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
            VkHostAddressRangeEXT dst{};
            dst.address = samplerHeapMapped + uint64_t(handle.index) * heapMetrics.samplerStride;
            dst.size    = static_cast<size_t>(heapMetrics.samplerDescriptorSize);

            const VkResult status = fn.vkWriteSamplerDescriptorsEXT(device.GetNativeHandle(), 1u, &vkSmp->GetNativeCreateInfo(), &dst);
            if (status != VK_SUCCESS) {
                (void)slots.Free(handle);
                return FrameError{FrameErrorCode::COMPILE_FAILED, "vkWriteSamplerDescriptorsEXT failed for bindless sampler"};
            }
            return handle;
#else
            (void)slots.Free(handle);
            return FrameError{FrameErrorCode::UNSUPPORTED, "VK_EXT_descriptor_heap unavailable at compile time"};
#endif
        }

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
        fn.vkUpdateDescriptorSets(device.GetNativeHandle(), 1u, &write, 0u, nullptr);
        return handle;
    }

    FrameOperationResult VulkanBindlessTable::Unregister(BindlessHandle handle) noexcept
    {
        std::lock_guard lock(writeMutex);
        if (capability == BindlessCapability::NONE) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan bindless table is not initialized"};
        }
        return slots.Free(handle);
    }

    DescriptorHeap *CreateVulkanDescriptorHeapObject(VulkanDevice &device, const DescriptorHeap::Descriptor &desc)
    {
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        if (!device.IsDescriptorHeapEnabled()) {
            return nullptr;
        }
        // Lightweight DescriptorHeap wrapper backed by VK_EXT_descriptor_heap buffers.
        class VulkanDescriptorHeapObject final : public DescriptorHeap {
        public:
            VulkanDescriptorHeapObject(VulkanDevice &dev, const VulkanDescriptorHeapMetrics &metrics) : device(dev), metrics(metrics)
            {
            }
            bool Init(const Descriptor &d)
            {
                if (d.maxBuffers > UINT32_MAX - d.maxTextures) {
                    return false;
                }
                const uint32_t resCap = d.maxTextures + d.maxBuffers;
                if (resCap > 0u) {
                    if (!ComputeVulkanHeapBufferLayout(metrics, resCap, false, resLayout)) {
                        return false;
                    }
                    resBuf = new VulkanBuffer(device);
                    if (!resBuf->InitDescriptorHeapBuffer(resLayout.totalBytes, "Vulkan.DescriptorHeap.Resources", metrics.resourceHeapAlign)) {
                        return false;
                    }
                }
                if (d.maxSamplers > 0u) {
                    if (!ComputeVulkanHeapBufferLayout(metrics, d.maxSamplers, true, smpLayout)) {
                        return false;
                    }
                    smpBuf = new VulkanBuffer(device);
                    if (!smpBuf->InitDescriptorHeapBuffer(smpLayout.totalBytes, "Vulkan.DescriptorHeap.Samplers", metrics.samplerHeapAlign)) {
                        return false;
                    }
                }
                maxTextures = d.maxTextures;
                maxBuffers  = d.maxBuffers;
                maxSamplers = d.maxSamplers;
                return true;
            }
            const Device *GetDevice() const noexcept override
            {
                return &device;
            }
            Allocation Allocate(const Descriptor &d) override
            {
                if (d.maxTextures > maxTextures - texCursor || d.maxBuffers > maxBuffers - bufCursor || d.maxSamplers > maxSamplers - smpCursor) {
                    return {};
                }
                Allocation out;
                out.texFirst = texCursor;
                out.texCount = d.maxTextures;
                out.bufFirst = maxTextures + bufCursor;
                out.bufCount = d.maxBuffers;
                out.smpFirst = smpCursor;
                out.smpCount = d.maxSamplers;
                texCursor += d.maxTextures;
                bufCursor += d.maxBuffers;
                smpCursor += d.maxSamplers;
                return out;
            }
            void Free(const Allocation &) override
            {
            }
            void Update(const Allocation &, DescriptorEncoder &) override
            {
            }

        private:
            VulkanDevice               &device;
            VulkanDescriptorHeapMetrics metrics;
            VulkanHeapBufferLayout      resLayout{};
            VulkanHeapBufferLayout      smpLayout{};
            CounterPtr<VulkanBuffer>    resBuf;
            CounterPtr<VulkanBuffer>    smpBuf;
            uint32_t                    maxTextures = 0, maxBuffers = 0, maxSamplers = 0;
            uint32_t                    texCursor = 0, bufCursor = 0, smpCursor = 0;
        };

        auto *obj = new VulkanDescriptorHeapObject(device, device.GetDescriptorHeapMetrics());
        if (!obj->Init(desc)) {
            delete obj;
            return nullptr;
        }
        return obj;
#else
        (void)device;
        (void)desc;
        return nullptr;
#endif
    }

} // namespace sky::aurora
