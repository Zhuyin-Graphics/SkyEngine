//
// Aurora Vulkan Queue.
//

#pragma once

#include <VulkanFunctions.h>
#include <aurora/rhi/Queue.h>

namespace sky::aurora {

    class VulkanDevice;

    class VulkanQueue : public Queue {
    public:
        VulkanQueue(VulkanDevice &dev, QueueType type, VkQueue native, uint32_t familyIndex);
        ~VulkanQueue() override;

        void              Submit(const SubmitInfo &info) override;
        QueueSubmitResult TrySubmit(const SubmitInfo &info) noexcept override;
        void              WaitIdle() override;
        QueueType         GetType() const override
        {
            return type;
        }

        VkQueue GetNativeHandle() const
        {
            return queue;
        }
        uint32_t GetFamilyIndex() const
        {
            return familyIndex;
        }

    private:
        VulkanDevice &device;
        QueueType     type;
        VkQueue       queue       = VK_NULL_HANDLE;
        uint32_t      familyIndex = 0;
    };

} // namespace sky::aurora
