#pragma once

#include <common/BindingGroupCache.h>
#include <common/RhiRenderBackendBase.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace sky::aurora {
    class VulkanDevice;

    struct VulkanPendingBufferAcquire {
        BufferPtr buffer;
        uint64_t  offset = 0;
        uint64_t  size   = 0;
    };

    struct VulkanPendingImageAcquire {
        ImagePtr           image;
        VkImageLayout      newLayout  = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        uint32_t           mipLevel   = 0;
        uint32_t           arrayLayer = 0;
        VkImageAspectFlags aspect     = VK_IMAGE_ASPECT_COLOR_BIT;
    };

    struct VulkanPendingGraphicsUploadSync {
        std::vector<VulkanPendingBufferAcquire> bufAcquires;
        std::vector<VulkanPendingImageAcquire>  imgAcquires;
        SemaphorePtr                            uploadTimelineSema;
        uint64_t                                waitUploadTimelineValue = 0;
    };

    class VulkanRenderBackend final : public RhiRenderBackendBase {
    public:
        explicit VulkanRenderBackend(VulkanDevice &device);
        ~VulkanRenderBackend() override;

        std::variant<FrameError, ImageHandle> CreateImage(const BackendImageDesc &desc) noexcept override;
        FrameOperationResult                  UnregisterBindless(BindlessHandle handle) noexcept override;

        VulkanDevice &GetVulkanDevice() noexcept
        {
            return device;
        }
        const VulkanDevice &GetVulkanDevice() const noexcept
        {
            return device;
        }
        uint64_t GetTimestampMask() const noexcept;
        double   GetTimestampPeriod() const noexcept;
        bool     IsBindlessEnabled() const noexcept;
        uint32_t GetPlannedParallelWorkers() const noexcept;

        // Region 2 persistent cross-frame BindingGroupCache.
        std::variant<FrameError, std::pair<VkDescriptorSet, bool>> AcquirePersistentDescriptorSet(
            BindingGroupCacheKey                                             key,
            uint32_t                                                         descriptorWeight,
            SyncPoint                                                        usePoint,
            VkDescriptorSetLayout                                            layout,
            const std::function<std::optional<FrameError>(VkDescriptorSet)> &writeFn);

        // Acyclic lock DAG helpers (caller holds graphicsQueueMutex; acquires leaf qfotListMutex).
        void DrainPendingUploadSyncForGraphics(VulkanPendingGraphicsUploadSync &out) noexcept;
        void RestorePendingUploadSyncFromGraphics(VulkanPendingGraphicsUploadSync &staged) noexcept;

        // Internal registry for per-context upload ring pages excluded from Region 2 caching.
        void RegisterInternalUploadPageHandle(BufferHandle handle) noexcept;
        bool IsInternalUploadPage(BufferHandle handle) const noexcept;

    private:
        bool InitBackend(const RenderBackendInit &init) override;
        std::variant<FrameError, std::unique_ptr<IFrameContext>>
                             CreateNativeFrameContext(const FrameContextInit &init, TimelineId timelineId) noexcept override;
        FrameOperationResult SubmitNativeUploads(std::span<const ResolvedUploadCommand> commands,
                                                 const UploadRoutingDecision           &routing,
                                                 uint64_t                               uploadValue) noexcept override;
        void                 OnWaitIdle() noexcept override;

        VulkanDevice          &device;
        struct State;
        std::unique_ptr<State> state;
    };

} // namespace sky::aurora
