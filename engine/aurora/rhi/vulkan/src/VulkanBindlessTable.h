#pragma once

#include <aurora/backend/BindlessTypes.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <common/BindlessSlotTable.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <variant>

namespace sky::aurora {

    class VulkanDevice;
    class Image;
    class Buffer;
    class Sampler;

    // Vulkan 1.2 UPDATE_AFTER_BIND + PARTIALLY_BOUND (DESCRIPTOR_INDEXING) bindless Set 4 table.
    class VulkanBindlessTable final {
    public:
        explicit VulkanBindlessTable(VulkanDevice &device);
        ~VulkanBindlessTable();

        VulkanBindlessTable(const VulkanBindlessTable &)            = delete;
        VulkanBindlessTable &operator=(const VulkanBindlessTable &) = delete;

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
        FrameOperationResult                     BeginRetire(BindlessHandle handle) noexcept;
        void                                     FinishRetire(BindlessResourceKind kind, uint32_t index) noexcept;

    private:
        void ShutdownLocked() noexcept;

        VulkanDevice             &device;
        BindlessCapability        capability             = BindlessCapability::NONE;
        BindlessSlotTable         slots;
        VkDescriptorSetLayout     indexingLayout         = VK_NULL_HANDLE;
        VkDescriptorPool          indexingPool           = VK_NULL_HANDLE;
        VkDescriptorSet           indexingSet            = VK_NULL_HANDLE;
        bool                      indexingUniformBuffers = false;
        mutable std::shared_mutex tableMutex;
        mutable std::mutex        indexingWriteMutex;
    };

} // namespace sky::aurora
