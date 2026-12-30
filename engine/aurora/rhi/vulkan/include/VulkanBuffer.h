//
// Created on 2026/04/02.
//

#pragma once

#include <aurora/rhi/Buffer.h>
#include <aurora/rhi/Device.h>
#include <atomic>
#include <vk_mem_alloc.h>

namespace sky::aurora {

    class VulkanDevice;

    class VulkanBuffer : public Buffer {
    public:
        explicit VulkanBuffer(VulkanDevice &dev);
        ~VulkanBuffer() override;

        bool     Init(const Descriptor &desc);
        bool     InitAliased(TransientMemoryHeap &heap, VmaAllocation heapAllocation, uint64_t offset, const Descriptor &desc);
        VkResult GetCreateResult() const noexcept
        {
            return createResult;
        }

        VkBuffer GetNativeHandle() const
        {
            return buffer;
        }

        uint64_t GetId() const
        {
            return mId;
        }
        uint64_t GetBindingVersion() const noexcept
        {
            return bindingVersion.load(std::memory_order_acquire);
        }
        void BumpBindingVersion() noexcept
        {
            bindingVersion.fetch_add(1u, std::memory_order_acq_rel);
        }
        uint64_t GetSize() const override
        {
            return descriptor.size;
        }
        const Descriptor &GetDescriptor() const noexcept override
        {
            return descriptor;
        }
        const Device *GetDevice() const noexcept override;
        bool          IsHostCoherent() const noexcept;

        VkResult GetMapResult() const noexcept
        {
            return mapResult;
        }
        uint8_t *Map() override;
        void     UnMap() override;
        void     InvalidateHostRange(uint64_t offset, uint64_t size) noexcept override;

    private:
        VkResult      createResult = VK_SUCCESS;
        VkResult      mapResult    = VK_SUCCESS;
        VulkanDevice &device;
        Descriptor    descriptor;
        VkBuffer               buffer        = VK_NULL_HANDLE;
        VmaAllocation          allocation    = VK_NULL_HANDLE;
        TransientMemoryHeapPtr owningHeap;
        uint8_t               *mappedPtr  = nullptr;
        uint64_t               mId        = 0;
        std::atomic_uint64_t   bindingVersion{1u};
    };

} // namespace sky::aurora
