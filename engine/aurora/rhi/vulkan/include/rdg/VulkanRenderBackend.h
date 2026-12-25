#pragma once

#include <common/RhiRenderBackendBase.h>
#include <core/platform/Platform.h>
#include <vulkan/vulkan.h>

#include <memory>
#include <optional>
#include <span>
#include <variant>

#ifdef Aurora_Vulkan_EXPORTS
    #define AURORA_VULKAN_FRAME_API SKY_EXPORT
#else
    #define AURORA_VULKAN_FRAME_API SKY_IMPORT
#endif

namespace sky::aurora {
    class VulkanDevice;
    class Shader;
    class VulkanFrameCompiler;

    struct VulkanDescriptorHeapSlice {
        uint32_t resourceBase   = 0;
        uint32_t samplerBase    = 0;
        uint8_t *resourceMapped = nullptr;
        uint8_t *samplerMapped  = nullptr;
    };

    class VulkanRenderBackend final : public RhiRenderBackendBase {
    public:
        explicit VulkanRenderBackend(VulkanDevice &device);
        ~VulkanRenderBackend() override;

        AURORA_VULKAN_FRAME_API std::variant<FrameError, VkDescriptorSet>
                                AllocateDescriptorSet(BackendFrameSlot slot, const Shader &shader, uint32_t set);
        std::variant<FrameError, VulkanDescriptorHeapSlice>
                                AllocateDescriptorHeapSlice(BackendFrameSlot slot, uint32_t resourceCount, uint32_t samplerCount);
        std::variant<FrameError, uint32_t>
                                AcquireDescriptorHeapSamplerTable(BackendFrameSlot slot, std::span<const VkSamplerCreateInfo> infos);
        uint32_t                GetPlannedParallelWorkers() const noexcept;
        uint32_t                GetMaxRecordings() const noexcept;

    private:
        bool                 InitBackend(const RenderBackendInit &init) override;
        FrameOperationResult ResetSlotResources(uint32_t slotIndex) noexcept override;
        void                 BeginCompileTransaction(BackendFrameSlot slot) noexcept override;
        std::optional<FrameError> RollbackCompileTransaction(BackendFrameSlot slot) noexcept override;
        BackendCompileResult CompileGraph(BackendFrameSlot                        slot,
                                          std::shared_ptr<const FrozenFrameGraph> graph,
                                          const ResolvedFrameGraphHandles        &resolved) override;
        FrameDispatchResult  DispatchBackendEncode(std::unique_ptr<BackendCompiledFrame> &compiled, ThreadPool *framePool) noexcept override;
        FrameCollectResult   PollBackendEncode(const EncodingTicket &ticket) noexcept override;
        FrameOperationResult CancelBackendEncode(const EncodingTicket &ticket) noexcept override;
        FrameOperationResult SubmitNativeUploadBatch(const ResolvedUploadBatch &batch, uint64_t uploadSerial) noexcept override;
        void                 OnBeforeQueueSubmit(SubmitInfo                         &submission,
                                                 std::span<const SurfacePresentItem> presents,
                                                 std::span<SwapChain *const>         presentSwapChains,
                                                 std::span<const uint64_t>           presentSerials,
                                                 std::vector<CounterPtr<RefObject>> &extraPins,
                                                 std::vector<uint8_t>               &handledPresents) noexcept override;
        void                 OnQueueSubmitOutcome(bool submitted) noexcept override;
        void                 OnWaitIdle() noexcept override;
        bool                 SetBackendGpuProfilingEnabled(bool enabled) noexcept override;
        bool                 IsBackendGpuProfilingEnabled() const noexcept override;

        VulkanDevice                        &device;
        std::unique_ptr<VulkanFrameCompiler> compiler;
        struct State;
        struct EncodingSession;
        std::unique_ptr<State> state;
        FrameRecordResult      RecordPrimary(EncodingSession &session, uint32_t encodeWorkers);
    };

} // namespace sky::aurora
