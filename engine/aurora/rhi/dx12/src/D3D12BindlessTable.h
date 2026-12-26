#pragma once

#include <aurora/backend/BindlessTypes.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <common/BindlessSlotTable.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <shared_mutex>
#include <span>
#include <variant>
#include <vector>

namespace sky::aurora {

    using Microsoft::WRL::ComPtr;

    class D3D12Device;
    class Image;
    class Buffer;
    class Sampler;

    struct D3D12SamplerTableKey {
        std::vector<D3D12_SAMPLER_DESC> descs;

        static D3D12SamplerTableKey FromDescs(std::span<const D3D12_SAMPLER_DESC> input);
        bool                        operator==(const D3D12SamplerTableKey &other) const noexcept;
    };

    struct D3D12SamplerTableKeyHash {
        size_t operator()(const D3D12SamplerTableKey &k) const noexcept;
    };

    // Unified shader-visible SM6.6 heaps partitioned across Region 1 bindless and Regions 2/3 backend ranges.
    class D3D12BindlessTable final {
    public:
        explicit D3D12BindlessTable(D3D12Device &device);
        ~D3D12BindlessTable();

        D3D12BindlessTable(const D3D12BindlessTable &)            = delete;
        D3D12BindlessTable &operator=(const D3D12BindlessTable &) = delete;

        bool Init(uint32_t maxResources, uint32_t maxSamplers, uint32_t transientResources = 0, uint32_t transientSamplers = 0);
        void Shutdown() noexcept;

        BindlessCapability GetCapability() const noexcept
        {
            return initialized ? BindlessCapability::INDEX_HEAP : BindlessCapability::NONE;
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
        ID3D12DescriptorHeap *GetResourceHeap() const noexcept
        {
            return resourceHeap.Get();
        }
        ID3D12DescriptorHeap *GetSamplerHeap() const noexcept
        {
            return samplerHeap.Get();
        }
        uint32_t GetResourceIncrement() const noexcept
        {
            return resourceIncrement;
        }
        uint32_t GetSamplerIncrement() const noexcept
        {
            return samplerIncrement;
        }

        D3D12_CPU_DESCRIPTOR_HANDLE ResourceCpuHandle(uint32_t index) const noexcept;
        D3D12_GPU_DESCRIPTOR_HANDLE ResourceGpuHandle(uint32_t index) const noexcept;
        D3D12_CPU_DESCRIPTOR_HANDLE SamplerCpuHandle(uint32_t index) const noexcept;
        D3D12_GPU_DESCRIPTOR_HANDLE SamplerGpuHandle(uint32_t index) const noexcept;

        std::variant<FrameError, BindlessHandle> RegisterImage(Image *image, BindlessResourceKind kind);
        std::variant<FrameError, BindlessHandle> RegisterBuffer(Buffer *buffer, BindlessResourceKind kind, uint64_t offset, uint64_t range);
        std::variant<FrameError, BindlessHandle> RegisterSampler(Sampler *sampler);
        FrameOperationResult                     Unregister(BindlessHandle handle) noexcept;
        FrameOperationResult                     BeginRetire(BindlessHandle handle) noexcept;
        void                                     FinishRetire(BindlessResourceKind kind, uint32_t index) noexcept;

    private:
        void ShutdownLocked() noexcept;

        D3D12Device                 &device;
        BindlessSlotTable            slots;
        ComPtr<ID3D12DescriptorHeap> resourceHeap;
        ComPtr<ID3D12DescriptorHeap> samplerHeap;
        uint32_t                     resourceIncrement         = 0;
        uint32_t                     samplerIncrement          = 0;
        uint32_t                     transientResourceBase     = 0;
        uint32_t                     transientResourceCapacity = 0;
        uint32_t                     transientSamplerBase      = 0;
        uint32_t                     transientSamplerCapacity  = 0;
        bool                         initialized               = false;
        mutable std::shared_mutex    lifecycleMutex;
    };

} // namespace sky::aurora
