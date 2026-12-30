#pragma once

#include <common/RhiFrameContextBase.h>
#include <rdg/VulkanRenderBackend.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <variant>

namespace sky::aurora {

    class VulkanDevice;
    class VulkanShader;
    class VulkanGraphCompiler;
    class VulkanGraphResources;

    // Single-owner, lock-free Vulkan frame execution stream owning its timeline, ParallelLanes, and Region 3 pools.
    class VulkanFrameContext final : public RhiFrameContextBase {
    public:
        VulkanFrameContext(VulkanRenderBackend &backend, TimelineId timelineId) noexcept;
        ~VulkanFrameContext() override;

        VulkanRenderBackend &GetVulkanBackend() noexcept
        {
            return vkBackend;
        }
        const VulkanRenderBackend &GetVulkanBackend() const noexcept
        {
            return vkBackend;
        }
        VulkanDevice       &GetVulkanDevice() noexcept;
        const VulkanDevice &GetVulkanDevice() const noexcept;

        uint32_t GetPlannedParallelWorkers() const noexcept;
        uint32_t GetMaxRecordings() const noexcept
        {
            return GetMaxRecordingsPerSlot();
        }

        // Region 3 per-slot transient descriptor set allocation (pool without FREE_DESCRIPTOR_SET_BIT).
        std::variant<FrameError, VkDescriptorSet>
        AllocateTransientDescriptorSet(BackendFrameSlot slot, const VulkanShader &shader, uint32_t physicalSet, uint32_t &outNativeCreated);

    protected:
        bool                      InitContext(const FrameContextInit &init) noexcept override;
        void                      OnShutdownContext() noexcept override;
        FrameOperationResult      OnResetSlotResources(uint32_t slotIndex) noexcept override;
        void                      OnBeginCompileTransaction(BackendFrameSlot slot) noexcept override;
        std::optional<FrameError> OnRollbackCompileTransaction(BackendFrameSlot slot) noexcept override;
        BackendCompileResult      OnCompileGraph(BackendFrameSlot                        slot,
                                                 std::shared_ptr<const FrozenFrameGraph> graph,
                                                 const ResolvedFrameGraphHandles        &resolved,
                                                 const FrameGraphAnalysis               &analysis) override;
        FrameOperationResult      OnRecordReadbacks(uint32_t                              slotIndex,
                                                    std::span<const PreparedReadbackCopy> copies,
                                                    CommandBufferPtr                     &outCommandBuffer,
                                                    std::vector<RefObject *>             &extraPins) noexcept override;
        FrameDispatchResult       OnDispatchEncode(std::unique_ptr<BackendCompiledFrame> &compiled,
                                                   const RenderWorkerPool                *workerPool) noexcept override;
        FrameCollectResult        OnPollEncode(const EncodingTicket &ticket) noexcept override;
        FrameOperationResult      OnCancelEncode(const EncodingTicket &ticket) noexcept override;
        void                      OnBeforeQueueSubmit(uint32_t                             slotIndex,
                                                      uint64_t                             timelineValue,
                                                      SubmitInfo                          &submission,
                                                      std::span<const SurfacePresentItem>  presents,
                                                      std::span<SwapChain *const>          presentSwapChains,
                                                      std::span<const uint64_t>            presentSerials,
                                                      std::vector<CounterPtr<RefObject>>  &extraPins,
                                                      std::vector<uint8_t>                &handledPresents) noexcept override;
        void                      OnQueueSubmitOutcome(uint32_t slotIndex, bool submitted) noexcept override;
        void                      OnWaitIdleContext() noexcept override;
        bool                      OnSetGpuProfilingEnabled(bool enabled) noexcept override;
        bool                      OnIsGpuProfilingEnabled() const noexcept override;

    private:
        struct EncodingSession;
        struct State;

        FrameRecordResult RecordPrimary(EncodingSession &session, uint32_t encodeWorkers);

        VulkanRenderBackend   &vkBackend;
        std::unique_ptr<State> ctxState;
    };

} // namespace sky::aurora
