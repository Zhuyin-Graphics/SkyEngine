#pragma once

#include <common/RhiRenderBackendBase.h>
#include <core/platform/Platform.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <memory>
#include <optional>
#include <span>
#include <variant>

#ifdef Aurora_DX12_EXPORTS
    #define AURORA_DX12_FRAME_API SKY_EXPORT
#else
    #define AURORA_DX12_FRAME_API SKY_IMPORT
#endif

namespace sky::aurora {
    class D3D12Device;

    struct D3D12FrameDescriptors {
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
        D3D12_CPU_DESCRIPTOR_HANDLE                  cpu{};
        D3D12_GPU_DESCRIPTOR_HANDLE                  gpu{};
    };
    using D3D12DescriptorAllocation = std::variant<FrameError, D3D12FrameDescriptors>;

    struct D3D12SamplerTableAllocation {
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
        D3D12_GPU_DESCRIPTOR_HANDLE                  gpu{};
    };

    class D3D12RenderBackend final : public RhiRenderBackendBase {
    public:
        explicit D3D12RenderBackend(D3D12Device &device);
        ~D3D12RenderBackend() override;

        AURORA_DX12_FRAME_API D3D12DescriptorAllocation AllocateDescriptors(BackendFrameSlot slot, D3D12_DESCRIPTOR_HEAP_TYPE type, uint32_t count);
        std::variant<FrameError, D3D12SamplerTableAllocation>
        AcquireSamplerTable(BackendFrameSlot slot, std::span<const D3D12_SAMPLER_DESC> descs);
        std::variant<FrameError, ScratchSlice> AllocateCopyScratch(BackendFrameSlot slot, uint64_t size);
        uint32_t                               GetPlannedParallelWorkers() const noexcept;
        uint32_t                               GetMaxRecordings() const noexcept;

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
        void                 OnPostQueueSubmit(uint32_t slotIndex, uint64_t serial, Fence *slotFence) noexcept override;
        void                 OnWaitIdle() noexcept override;
        bool                 SetBackendGpuProfilingEnabled(bool enabled) noexcept override;
        bool                 IsBackendGpuProfilingEnabled() const noexcept override;

        struct State;
        struct EncodingSession;
        std::unique_ptr<State> state;
        D3D12Device           &device;
        FrameRecordResult      Finish(EncodingSession &session, uint32_t encodeWorkers);
    };

} // namespace sky::aurora
