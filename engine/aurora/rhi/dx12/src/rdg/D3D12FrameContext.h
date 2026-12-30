#pragma once

#include <common/RhiFrameContextBase.h>
#include <d3d12.h>
#include <rdg/D3D12RenderBackend.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace sky::aurora {
    class D3D12Buffer;
    class D3D12Device;
    class D3D12FrameEncoder;
    class D3D12Image;

    // Per-slot reusable compiler scratch buffers preserving capacities across frames.
    struct D3D12CompileScratch {
        struct AliasPred {
            bool     isImage  = false;
            uint32_t physical = 0;
        };

        std::vector<D3D12Buffer *>                      buffers;
        std::vector<D3D12Image *>                       images;
        std::vector<D3D12_HEAP_TYPE>                    heaps;
        std::vector<D3D12_RESOURCE_STATES>              bufferStates;
        std::vector<std::vector<D3D12_RESOURCE_STATES>> imageStates;
        std::vector<std::vector<bool>>                  imageReady;
        std::vector<uint32_t>                           bufferOwners;
        std::vector<std::vector<uint32_t>>              imageOwners;
        std::vector<std::vector<AliasPred>>             aliasBufferPreds;
        std::vector<std::vector<AliasPred>>             aliasImagePreds;
        std::vector<uint8_t>                            aliasBufferActivated;
        std::vector<uint8_t>                            aliasImageActivated;
        std::vector<uint8_t>                            transferBufferUsed;
        std::vector<D3D12_RESOURCE_BARRIER>             finalBarriers;
        std::vector<D3D12_SAMPLER_DESC>                 samplerDescs;

        void Reset() noexcept
        {
            buffers.clear();
            images.clear();
            heaps.clear();
            bufferStates.clear();
            for (auto &v : imageStates) {
                v.clear();
            }
            for (auto &v : imageReady) {
                v.clear();
            }
            bufferOwners.clear();
            for (auto &v : imageOwners) {
                v.clear();
            }
            for (auto &v : aliasBufferPreds) {
                v.clear();
            }
            for (auto &v : aliasImagePreds) {
                v.clear();
            }
            aliasBufferActivated.clear();
            aliasImageActivated.clear();
            transferBufferUsed.clear();
            finalBarriers.clear();
            samplerDescs.clear();
        }
    };

    // Single-owner, lock-free DX12 IFrameContext with dedicated 64-bit timeline fence and ParallelLanes.
    class D3D12FrameContext final : public RhiFrameContextBase {
    public:
        struct ScratchSlice {
            BufferPtr buffer;
            uint64_t  offset = 0;
            uint64_t  size   = 0;
        };

        D3D12FrameContext(D3D12Device &device, D3D12RenderBackend &backend, TimelineId timelineId) noexcept;
        ~D3D12FrameContext() override;

        D3D12Device        &GetD3D12Device() noexcept;
        D3D12RenderBackend &GetD3D12Backend() noexcept;
        bool                UsesUnifiedHeaps() const noexcept;

        D3D12DescriptorAllocation AllocateDescriptors(BackendFrameSlot slot, D3D12_DESCRIPTOR_HEAP_TYPE type, uint32_t count);
        std::variant<FrameError, D3D12SamplerTableAllocation>
        AcquireSamplerTable(BackendFrameSlot slot, std::span<const D3D12_SAMPLER_DESC> descs);
        std::variant<FrameError, ScratchSlice> AllocateScratchBuffer(BackendFrameSlot slot, uint64_t size, uint64_t alignment = 256) noexcept;
        uint64_t                               GetScratchCursor(BackendFrameSlot slot) const noexcept;
        void                                   RestoreScratchCursor(BackendFrameSlot slot, uint64_t cursor) noexcept;
        uint64_t                               GetScratchBudgetBytes() const noexcept;
        std::variant<FrameError, ScratchSlice> AllocateCopyScratch(BackendFrameSlot slot, uint64_t size);

        uint32_t                           GetPlannedParallelWorkers() const noexcept;
        uint32_t                           GetMaxRecordings() const noexcept;
        D3D12CompileScratch               &GetCompileScratch(uint32_t slotIndex) noexcept;
        std::unique_ptr<D3D12FrameEncoder> AcquireEncoder();
        void                               RecordNativeObjectCreated(uint32_t slotIndex, uint32_t count = 1u) noexcept;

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
        void                      OnPostQueueSubmit(uint32_t slotIndex, uint64_t timelineValue, Fence *slotFence) noexcept override;
        void                      OnSlotCompleted(uint32_t slotIndex, uint64_t timelineValue) noexcept override;
        void                      OnWaitIdleContext() noexcept override;
        bool                      OnSetGpuProfilingEnabled(bool enabled) noexcept override;
        bool                      OnIsGpuProfilingEnabled() const noexcept override;

    private:
        struct State;
        struct EncodingSession;
        FrameRecordResult Finish(EncodingSession &session, uint32_t encodeWorkers);

        D3D12Device           &device;
        D3D12RenderBackend    &backend;
        std::unique_ptr<State> state;
    };

} // namespace sky::aurora
