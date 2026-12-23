#pragma once

#include <aurora/backend/BindlessTypes.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <common/BindlessSlotTable.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <mutex>
#include <variant>

namespace sky::aurora {

    using Microsoft::WRL::ComPtr;

    class D3D12Device;
    class Image;
    class Buffer;
    class Sampler;

    // Persistent shader-visible SM6.6 bindless resource and sampler heaps for D3D12Device.
    class D3D12BindlessTable final {
    public:
        explicit D3D12BindlessTable(D3D12Device &device);
        ~D3D12BindlessTable();

        D3D12BindlessTable(const D3D12BindlessTable &)            = delete;
        D3D12BindlessTable &operator=(const D3D12BindlessTable &) = delete;

        bool Init(uint32_t maxResources, uint32_t maxSamplers);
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
        ID3D12DescriptorHeap *GetResourceHeap() const noexcept
        {
            return resourceHeap.Get();
        }
        ID3D12DescriptorHeap *GetSamplerHeap() const noexcept
        {
            return samplerHeap.Get();
        }

        std::variant<FrameError, BindlessHandle> RegisterImage(Image *image, BindlessResourceKind kind);
        std::variant<FrameError, BindlessHandle> RegisterBuffer(Buffer *buffer, BindlessResourceKind kind, uint64_t offset, uint64_t range);
        std::variant<FrameError, BindlessHandle> RegisterSampler(Sampler *sampler);
        FrameOperationResult                     Unregister(BindlessHandle handle) noexcept;

    private:
        void                        ShutdownLocked() noexcept;
        D3D12_CPU_DESCRIPTOR_HANDLE ResourceCpuHandle(uint32_t index) const noexcept;
        D3D12_CPU_DESCRIPTOR_HANDLE SamplerCpuHandle(uint32_t index) const noexcept;

        D3D12Device                 &device;
        BindlessSlotTable            slots;
        ComPtr<ID3D12DescriptorHeap> resourceHeap;
        ComPtr<ID3D12DescriptorHeap> samplerHeap;
        uint32_t                     resourceIncrement = 0;
        uint32_t                     samplerIncrement  = 0;
        bool                         initialized       = false;
        mutable std::mutex           writeMutex;
    };

} // namespace sky::aurora
