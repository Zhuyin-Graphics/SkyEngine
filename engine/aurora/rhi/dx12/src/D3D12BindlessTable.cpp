#include "D3D12BindlessTable.h"

#include <D3D12Buffer.h>
#include <D3D12Device.h>
#include <D3D12Image.h>
#include <D3D12Sampler.h>
#include <core/logger/Logger.h>

static const char *TAG = "AuroraDX12Bindless";

namespace sky::aurora {

    D3D12BindlessTable::D3D12BindlessTable(D3D12Device &device) : device(device)
    {
    }

    D3D12BindlessTable::~D3D12BindlessTable()
    {
        Shutdown();
    }

    void D3D12BindlessTable::Shutdown() noexcept
    {
        std::lock_guard lock(writeMutex);
        ShutdownLocked();
    }

    void D3D12BindlessTable::ShutdownLocked() noexcept
    {
        resourceHeap.Reset();
        samplerHeap.Reset();
        slots.Clear();
        resourceIncrement = 0;
        samplerIncrement  = 0;
        initialized       = false;
    }

    bool D3D12BindlessTable::Init(uint32_t maxResources, uint32_t maxSamplers)
    {
        std::lock_guard lock(writeMutex);
        ShutdownLocked();
        auto *native = device.GetNativeHandle();
        if (!native || maxResources == 0u || maxSamplers == 0u ||
            maxSamplers > D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE ||
            maxResources > D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1) {
            return false;
        }

        D3D12_DESCRIPTOR_HEAP_DESC resDesc{};
        resDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        resDesc.NumDescriptors = maxResources;
        resDesc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(native->CreateDescriptorHeap(&resDesc, IID_PPV_ARGS(resourceHeap.GetAddressOf())))) {
            LOG_E(TAG, "Failed to create DX12 bindless resource heap");
            ShutdownLocked();
            return false;
        }

        D3D12_DESCRIPTOR_HEAP_DESC smpDesc{};
        smpDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        smpDesc.NumDescriptors = maxSamplers;
        smpDesc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(native->CreateDescriptorHeap(&smpDesc, IID_PPV_ARGS(samplerHeap.GetAddressOf())))) {
            LOG_E(TAG, "Failed to create DX12 bindless sampler heap");
            ShutdownLocked();
            return false;
        }

        resourceIncrement = native->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        samplerIncrement  = native->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        slots.Reset(maxResources, maxSamplers);
        initialized = true;
        return true;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE D3D12BindlessTable::ResourceCpuHandle(uint32_t index) const noexcept
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = resourceHeap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<size_t>(index) * resourceIncrement;
        return handle;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE D3D12BindlessTable::SamplerCpuHandle(uint32_t index) const noexcept
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = samplerHeap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<size_t>(index) * samplerIncrement;
        return handle;
    }

    std::variant<FrameError, BindlessHandle> D3D12BindlessTable::RegisterImage(Image *image, BindlessResourceKind kind)
    {
        if (kind != BindlessResourceKind::SAMPLED_IMAGE && kind != BindlessResourceKind::STORAGE_IMAGE) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless image requires SAMPLED_IMAGE or STORAGE_IMAGE kind"};
        }
        if (!image || image->GetDevice() != &device) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless image belongs to another device or is null"};
        }
        auto       *d3dImg  = static_cast<D3D12Image *>(image);
        const auto &desc    = d3dImg->GetDescriptor();
        const bool  storage = kind == BindlessResourceKind::STORAGE_IMAGE;
        if (storage) {
            if (!desc.usage.TestBit(ImageUsageFlagBit::STORAGE) || desc.arrayLayers != 1u || desc.samples != SampleCount::X1) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "DX12 bindless storage image requires single-layer X1 STORAGE image"};
            }
        } else {
            if (!desc.usage.TestBit(ImageUsageFlagBit::SAMPLED)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "DX12 bindless sampled image lacks SAMPLED usage"};
            }
            if (desc.format == PixelFormat::D24_S8 || desc.format == PixelFormat::D32_S8) {
                return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 bindless SRV does not support combined depth-stencil formats"};
            }
        }

        std::lock_guard lock(writeMutex);
        if (!initialized || !resourceHeap) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 bindless table requires SM6.6+"};
        }
        auto allocated = slots.Allocate(kind, reinterpret_cast<uint64_t>(d3dImg->GetNativeHandle()));
        if (const auto *err = std::get_if<FrameError>(&allocated)) {
            return *err;
        }
        const auto handle = std::get<BindlessHandle>(allocated);

        if (storage) {
            d3dImg->CreateUAV(ResourceCpuHandle(handle.index));
        } else {
            d3dImg->CreateSRV(ResourceCpuHandle(handle.index));
        }
        return handle;
    }

    std::variant<FrameError, BindlessHandle>
    D3D12BindlessTable::RegisterBuffer(Buffer *buffer, BindlessResourceKind kind, uint64_t offset, uint64_t range)
    {
        if (kind != BindlessResourceKind::STORAGE_BUFFER && kind != BindlessResourceKind::UNIFORM_BUFFER) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer requires STORAGE_BUFFER or UNIFORM_BUFFER kind"};
        }
        if (!buffer || buffer->GetDevice() != &device) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer belongs to another device or is null"};
        }
        auto      *d3dBuf  = static_cast<D3D12Buffer *>(buffer);
        const bool uniform = kind == BindlessResourceKind::UNIFORM_BUFFER;
        if (offset >= d3dBuf->GetSize()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer offset exceeds buffer size"};
        }
        const uint64_t resolvedRange = range == 0u ? (d3dBuf->GetSize() - offset) : range;
        if (resolvedRange == 0u || resolvedRange > d3dBuf->GetSize() - offset) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer range exceeds buffer size"};
        }
        if (uniform) {
            if (!d3dBuf->GetDescriptor().usage.TestBit(BufferUsageFlagBit::UNIFORM) ||
                d3dBuf->GetDescriptor().memory == MemoryType::GPU_TO_CPU || resolvedRange > 65536u || (offset % 256u) != 0u ||
                ((resolvedRange + 255u) & ~uint64_t{255u}) > d3dBuf->GetSize() - offset) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "DX12 bindless CBV has invalid usage, alignment, or range"};
            }
        } else {
            if (!d3dBuf->GetDescriptor().usage.TestBit(BufferUsageFlagBit::STORAGE)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "DX12 bindless storage buffer lacks STORAGE usage"};
            }
            ShaderResource checkBinding;
            checkBinding.type       = ShaderResourceType::STORAGE_BUFFER;
            checkBinding.access     = ShaderResourceAccess::READ_ONLY;
            checkBinding.bufferKind = ShaderBufferKind::RAW;
            if (const auto err = d3dBuf->CheckStorageRange(checkBinding, offset, resolvedRange)) {
                return *err;
            }
        }

        std::lock_guard lock(writeMutex);
        if (!initialized || !resourceHeap) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 bindless table requires SM6.6+"};
        }
        auto allocated = slots.Allocate(kind, reinterpret_cast<uint64_t>(d3dBuf->GetNativeHandle()));
        if (const auto *err = std::get_if<FrameError>(&allocated)) {
            return *err;
        }
        const auto handle = std::get<BindlessHandle>(allocated);

        if (uniform) {
            d3dBuf->CreateCBV(ResourceCpuHandle(handle.index), offset, resolvedRange);
        } else {
            ShaderResource binding;
            binding.type       = ShaderResourceType::STORAGE_BUFFER;
            binding.access     = ShaderResourceAccess::READ_ONLY;
            binding.bufferKind = ShaderBufferKind::RAW;
            if (const auto err = d3dBuf->CreateStorageView(ResourceCpuHandle(handle.index), binding, offset, resolvedRange)) {
                (void)slots.Free(handle);
                return *err;
            }
        }
        return handle;
    }

    std::variant<FrameError, BindlessHandle> D3D12BindlessTable::RegisterSampler(Sampler *sampler)
    {
        if (!sampler || sampler->GetDevice() != &device) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless sampler belongs to another device or is null"};
        }
        auto *d3dSmp = static_cast<D3D12Sampler *>(sampler);

        std::lock_guard lock(writeMutex);
        if (!initialized || !samplerHeap) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 bindless table requires SM6.6+"};
        }
        auto allocated = slots.Allocate(BindlessResourceKind::SAMPLER, reinterpret_cast<uint64_t>(d3dSmp));
        if (const auto *err = std::get_if<FrameError>(&allocated)) {
            return *err;
        }
        const auto handle = std::get<BindlessHandle>(allocated);

        device.GetNativeHandle()->CreateSampler(&d3dSmp->GetNativeDesc(), SamplerCpuHandle(handle.index));
        return handle;
    }

    FrameOperationResult D3D12BindlessTable::Unregister(BindlessHandle handle) noexcept
    {
        std::lock_guard lock(writeMutex);
        if (!initialized) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 bindless table is not initialized"};
        }
        return slots.Free(handle);
    }

} // namespace sky::aurora
