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
#include <span>
#include <unordered_map>
#include <variant>
#include <vector>

namespace sky::aurora {

    class VulkanDevice;
    class Image;
    class Buffer;
    class Sampler;

    struct VulkanSamplerTableKey {
        struct Entry {
            VkSamplerCreateFlags flags = 0;
            VkFilter             magFilter = VK_FILTER_NEAREST;
            VkFilter             minFilter = VK_FILTER_NEAREST;
            VkSamplerMipmapMode  mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            VkSamplerAddressMode addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
            VkSamplerAddressMode addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
            VkSamplerAddressMode addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
            uint32_t             mipLodBiasBits = 0;
            VkBool32             anisotropyEnable = VK_FALSE;
            uint32_t             maxAnisotropyBits = 0;
            VkBool32             compareEnable = VK_FALSE;
            VkCompareOp          compareOp = VK_COMPARE_OP_NEVER;
            uint32_t             minLodBits = 0;
            uint32_t             maxLodBits = 0;
            VkBorderColor        borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
            VkBool32             unnormalizedCoordinates = VK_FALSE;

            bool operator==(const Entry &) const noexcept = default;
        };

        std::vector<Entry> entries;

        static VulkanSamplerTableKey FromCreateInfos(std::span<const VkSamplerCreateInfo> infos);
        bool                         operator==(const VulkanSamplerTableKey &other) const noexcept = default;
    };

    struct VulkanSamplerTableKeyHash {
        size_t operator()(const VulkanSamplerTableKey &key) const noexcept;
    };

    struct VulkanSamplerTableSpan {
        uint32_t samplerBase = 0;
        uint32_t slotCount   = 0;
        bool     cacheHit    = false;
    };

    // Unified Vulkan bindless table supporting VK_EXT_descriptor_heap (INDEX_HEAP)
    // and Vulkan 1.2 UPDATE_AFTER_BIND + PARTIALLY_BOUND (DESCRIPTOR_INDEXING) fallback.
    class VulkanBindlessTable final {
    public:
        explicit VulkanBindlessTable(VulkanDevice &device);
        ~VulkanBindlessTable();

        VulkanBindlessTable(const VulkanBindlessTable &)            = delete;
        VulkanBindlessTable &operator=(const VulkanBindlessTable &) = delete;

        bool InitDescriptorHeap(const VulkanDescriptorHeapMetrics &metrics,
                                uint32_t                           maxResources,
                                uint32_t                           maxSamplers,
                                uint32_t                           transientResources = 0,
                                uint32_t                           transientSamplers  = 0);
        bool EnsureTransientCapacity(uint32_t neededResources, uint32_t neededSamplers);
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
        uint32_t TransientResourceBase() const noexcept
        {
            return transientResourceBase;
        }
        uint32_t TransientResourceCapacity() const noexcept
        {
            return transientResourceCapacity;
        }
        uint32_t TransientSamplerBase() const noexcept
        {
            return transientSamplerBase;
        }
        uint32_t TransientSamplerCapacity() const noexcept
        {
            return transientSamplerCapacity;
        }
        uint8_t *GetResourceHeapMapped() const noexcept
        {
            return resourceHeapMapped;
        }
        uint8_t *GetSamplerHeapMapped() const noexcept
        {
            return samplerHeapMapped;
        }
        const VulkanHeapBufferLayout &GetResourceHeapLayout() const noexcept
        {
            return resourceHeapLayout;
        }
        const VulkanHeapBufferLayout &GetSamplerHeapLayout() const noexcept
        {
            return samplerHeapLayout;
        }
        VkDeviceAddress GetResourceHeapAddress() const noexcept
        {
            return resourceHeapBuffer ? resourceHeapBuffer->GetDeviceAddress() : 0;
        }
        VkDeviceAddress GetSamplerHeapAddress() const noexcept
        {
            return samplerHeapBuffer ? samplerHeapBuffer->GetDeviceAddress() : 0;
        }
        VkDescriptorSetLayout GetIndexingSetLayout() const noexcept
        {
            return indexingLayout;
        }
        VkDescriptorSet GetIndexingDescriptorSet() const noexcept
        {
            return indexingSet;
        }

        std::variant<FrameError, VulkanSamplerTableSpan> AcquireSamplerTable(std::span<const VkSamplerCreateInfo> infos);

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
        uint8_t                    *resourceHeapMapped        = nullptr;
        uint8_t                    *samplerHeapMapped         = nullptr;
        uint32_t                    transientResourceBase     = 0;
        uint32_t                    transientResourceCapacity = 0;
        uint32_t                    transientSamplerBase      = 0;
        uint32_t                    transientSamplerCapacity  = 0;
        uint32_t                    transientSamplerCursor    = 0;
        std::unordered_map<VulkanSamplerTableKey, uint32_t, VulkanSamplerTableKeyHash> samplerTableCache;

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
