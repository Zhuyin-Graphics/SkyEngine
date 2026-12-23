#pragma once

#include "VulkanDeviceCapabilities.h"
#include "rdg/VulkanDescriptorHeapLayout.h"
#include <VulkanBuffer.h>
#include <aurora/backend/BindlessTypes.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rhi/DescriptorHeap.h>
#include <common/BindlessSlotTable.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <variant>

namespace sky::aurora {

    class VulkanDevice;
    class Image;
    class Buffer;
    class Sampler;

    // Unified Vulkan bindless table supporting VK_EXT_descriptor_heap (INDEX_HEAP)
    // and Vulkan 1.2 UPDATE_AFTER_BIND + PARTIALLY_BOUND (DESCRIPTOR_INDEXING) fallback.
    class VulkanBindlessTable final {
    public:
        explicit VulkanBindlessTable(VulkanDevice &device);
        ~VulkanBindlessTable();

        VulkanBindlessTable(const VulkanBindlessTable &)            = delete;
        VulkanBindlessTable &operator=(const VulkanBindlessTable &) = delete;

        bool InitDescriptorHeap(const VulkanDescriptorHeapMetrics &metrics, uint32_t maxResources, uint32_t maxSamplers);
        bool InitDescriptorIndexing(uint32_t maxResources, uint32_t maxSamplers, bool supportUniformBuffers);
        void Shutdown() noexcept;

        BindlessCapability GetCapability() const noexcept
        {
            return capability;
        }
        uint32_t MaxResources() const noexcept
        {
            return slots.ResourceCapacity();
        }
        uint32_t MaxSamplers() const noexcept
        {
            return slots.SamplerCapacity();
        }
        VkDescriptorSetLayout GetIndexingSetLayout() const noexcept
        {
            return indexingLayout;
        }
        VkDescriptorSet GetIndexingDescriptorSet() const noexcept
        {
            return indexingSet;
        }

        std::variant<FrameError, BindlessHandle> RegisterImage(Image *image, BindlessResourceKind kind);
        std::variant<FrameError, BindlessHandle> RegisterBuffer(Buffer *buffer, BindlessResourceKind kind, uint64_t offset, uint64_t range);
        std::variant<FrameError, BindlessHandle> RegisterSampler(Sampler *sampler);
        FrameOperationResult                     Unregister(BindlessHandle handle) noexcept;

    private:
        void ShutdownLocked() noexcept;

        VulkanDevice               &device;
        BindlessCapability          capability = BindlessCapability::NONE;
        BindlessSlotTable           slots;
        VulkanDescriptorHeapMetrics heapMetrics{};
        VulkanHeapBufferLayout      resourceHeapLayout{};
        VulkanHeapBufferLayout      samplerHeapLayout{};
        CounterPtr<VulkanBuffer>    resourceHeapBuffer;
        CounterPtr<VulkanBuffer>    samplerHeapBuffer;
        uint8_t                    *resourceHeapMapped = nullptr;
        uint8_t                    *samplerHeapMapped  = nullptr;

        // Vulkan 1.2 DESCRIPTOR_INDEXING fallback objects.
        VkDescriptorSetLayout indexingLayout         = VK_NULL_HANDLE;
        VkDescriptorPool      indexingPool           = VK_NULL_HANDLE;
        VkDescriptorSet       indexingSet            = VK_NULL_HANDLE;
        bool                  indexingUniformBuffers = false;
        mutable std::mutex    writeMutex;
    };

    // Tier-2 DescriptorHeap backed by VK_EXT_descriptor_heap when enabled on VulkanDevice.
    DescriptorHeap *CreateVulkanDescriptorHeapObject(VulkanDevice &device, const DescriptorHeap::Descriptor &desc);

} // namespace sky::aurora
