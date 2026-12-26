#pragma once

#include <common/RhiRenderBackendBase.h>
#include <core/platform/Platform.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <variant>

#ifdef Aurora_DX12_EXPORTS
    #define AURORA_DX12_FRAME_API SKY_EXPORT
#else
    #define AURORA_DX12_FRAME_API SKY_IMPORT
#endif

namespace sky::aurora {
    class D3D12Device;
    class D3D12FrameContext;
    class D3D12Queue;
    struct BindingGroupCacheKey;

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

    struct D3D12Region2BindingResult {
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
        D3D12_GPU_DESCRIPTOR_HANDLE                  gpu{};
        bool                                         hit = false;
    };

    struct D3D12Region2SamplerResult {
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
        D3D12_GPU_DESCRIPTOR_HANDLE                  gpu{};
        bool                                         hit = false;
    };

    using D3D12DescriptorWriteFn = std::function<void(D3D12_CPU_DESCRIPTOR_HANDLE)>;

    class D3D12RenderBackend final : public RhiRenderBackendBase {
    public:
        explicit D3D12RenderBackend(D3D12Device &device);
        ~D3D12RenderBackend() override;

        // Dispatches to the owning D3D12FrameContext encoded in slot.generation.
        AURORA_DX12_FRAME_API D3D12DescriptorAllocation AllocateDescriptors(BackendFrameSlot slot, D3D12_DESCRIPTOR_HEAP_TYPE type, uint32_t count);

        FrameOperationResult UnregisterBindless(BindlessHandle handle) noexcept override;

        // Internal device services consumed by D3D12FrameContext and compiler modules.
        bool                                            UsesUnifiedHeaps() const noexcept;
        uint32_t                                        GetRegion2Capacity() const noexcept;
        uint32_t                                        GetRegion3Capacity() const noexcept;
        std::variant<FrameError, D3D12Region2BindingResult>
        AcquireRegion2BindingGroup(BindingGroupCacheKey key, uint32_t descriptorCount, SyncPoint usePoint, const D3D12DescriptorWriteFn &writeFn);
        std::variant<FrameError, D3D12Region2SamplerResult>
        AcquireRegion2SamplerTable(std::span<const D3D12_SAMPLER_DESC> descs, SyncPoint usePoint);
        bool                        AllocateRegion3Slice(uint32_t count, uint32_t &outBase) noexcept;
        void                        ReleaseRegion3Slice(uint32_t base, uint32_t count) noexcept;
        bool                        AllocateUnifiedTransientSamplers(uint32_t count, uint32_t &outBase) noexcept;
        void                        FreeUnifiedTransientSamplers(uint32_t base, uint32_t count) noexcept;
        void                        InsertGraphicsWaitForCopyUploads(D3D12Queue *graphicsQueue) noexcept;
        std::shared_ptr<std::mutex> GetTrackedStateMutex() const noexcept;
        void                        RegisterFrameContext(uint16_t contextTag, D3D12FrameContext *context);
        void                        UnregisterFrameContext(uint16_t contextTag) noexcept;
        void                        RegisterInternalUploadPageHandle(BufferHandle handle) noexcept;
        bool                        IsInternalUploadPage(BufferHandle handle) const noexcept;

    private:
        bool InitBackend(const RenderBackendInit &init) override;
        std::variant<FrameError, std::unique_ptr<IFrameContext>>
        CreateNativeFrameContext(const FrameContextInit &init, TimelineId timelineId) noexcept override;
        FrameOperationResult SubmitNativeUploads(std::span<const ResolvedUploadCommand> commands,
                                                 const UploadRoutingDecision           &routing,
                                                 uint64_t                               uploadValue) noexcept override;
        void                 OnWaitIdle() noexcept override;

        struct State;
        std::unique_ptr<State> state;
        D3D12Device           &device;
    };

} // namespace sky::aurora
