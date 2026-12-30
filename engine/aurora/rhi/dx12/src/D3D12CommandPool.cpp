//
// Created by blues on 2026/3/29.
//

#include <D3D12CommandPool.h>

#include <D3D12Device.h>
#include <core/logger/Logger.h>
#include <vector>

static const char *TAG = "AuroraDX12";

namespace sky::aurora {
    const Device *D3D12CommandBuffer::GetDevice() const noexcept
    {
        return &device;
    }

    // ---- D3D12CommandBuffer ----

    D3D12CommandBuffer::D3D12CommandBuffer(D3D12Device                       &device,
                                           ComPtr<ID3D12GraphicsCommandList>  cmdList,
                                           ComPtr<ID3D12CommandAllocator>     allocator,
                                           ComPtr<ID3D12GraphicsCommandList1> extended)
        : listType(cmdList->GetType())
        , device(device)
        , cmdList(std::move(cmdList))
        , extended(std::move(extended))
        , requiresExtended(this->extended != nullptr)
        , allocator(std::move(allocator))
    {
    }

    D3D12CommandBuffer::~D3D12CommandBuffer()
    {
        cmdList.Reset();
    }

    void D3D12CommandBuffer::Begin()
    {
        if (TryResetAllocator().Succeeded())
            (void)BeginAfterPoolReset();
    }

    void D3D12CommandBuffer::End()
    {
        (void)EndChecked();
    }

    HRESULT D3D12CommandBuffer::BeginAfterPoolReset(bool requireExtended) noexcept
    {
        const auto &fn = device.GetFunctions();
        if (requireExtended && !requiresExtended) {
            cmdList.Reset();
            requiresExtended = true;
        }
        if (!cmdList) {
            extended.Reset();
            auto result = requiresExtended ? fn.createList1(device.GetNativeHandle(), listType, allocator.Get(), extended.GetAddressOf())
                                           : fn.createList(device.GetNativeHandle(), listType, allocator.Get(), cmdList.GetAddressOf());
            if (SUCCEEDED(result) && requiresExtended)
                cmdList = extended;
            if (SUCCEEDED(result))
                result = fn.closeList(cmdList.Get());
            if (FAILED(result)) {
                cmdList.Reset();
                extended.Reset();
                return result;
            }
        }
        const auto result = fn.resetList(cmdList.Get(), allocator.Get());
        if (FAILED(result)) {
            cmdList.Reset();
            extended.Reset();
        } else {
            recordingError = S_OK;
            indirectSignatures.clear();
        }
        return result;
    }

    void D3D12CommandBuffer::RecordError(HRESULT error) noexcept
    {
        if (SUCCEEDED(recordingError) || D3D12Error(error).code == GpuErrorCode::DEVICE_LOST)
            recordingError = error;
    }

    void D3D12CommandBuffer::RetainIndirectSignature(ComPtr<ID3D12CommandSignature> signature)
    {
        for (const auto &retained : indirectSignatures)
            if (retained.Get() == signature.Get())
                return;
        indirectSignatures.push_back(std::move(signature));
    }
    HRESULT D3D12CommandBuffer::EndChecked() noexcept
    {
        if (!cmdList)
            return E_FAIL;
        const auto result = device.GetFunctions().closeList(cmdList.Get());
        // A list whose Close failed can never be reset; recreate it after this lease drains.
        if (FAILED(result)) {
            cmdList.Reset();
            extended.Reset();
        }
        if (D3D12Error(recordingError).code == GpuErrorCode::DEVICE_LOST)
            return recordingError;
        return FAILED(result) ? result : recordingError;
    }

    GpuOperationResult D3D12CommandBuffer::TryResetAllocator() noexcept
    {
        if (!allocator)
            return {{GpuErrorCode::INVALID_ARGUMENT}};
        const auto result = device.GetFunctions().resetAllocator(allocator.Get());
        if (SUCCEEDED(result))
            return {};
        return {D3D12Error(result)};
    }

    // ---- D3D12CommandPool ----

    D3D12CommandPool::D3D12CommandPool(D3D12Device &device, D3D12_COMMAND_LIST_TYPE type, bool sharedAllocator)
        : device(device), listType(type), sharedAllocator(sharedAllocator)
    {
    }

    D3D12CommandPool::~D3D12CommandPool()
    {
        for (auto *buffer : allocatedBuffers) {
            delete buffer;
        }
        allocatedBuffers.clear();
        sharedAllocatorHandle.Reset();
    }

    bool D3D12CommandPool::Init()
    {
        return true;
    }

    GpuOperationResult D3D12CommandPool::TryReset() noexcept
    {
        if (sharedAllocator) {
            if (!sharedAllocatorHandle)
                return {};
            const auto result = device.GetFunctions().resetAllocator(sharedAllocatorHandle.Get());
            return SUCCEEDED(result) ? GpuOperationResult{} : GpuOperationResult{D3D12Error(result)};
        }
        for (auto *buffer : allocatedBuffers) {
            const auto result = buffer->TryResetAllocator();
            if (!result.Succeeded())
                return result;
        }
        return {};
    }

    CommandBuffer *D3D12CommandPool::Allocate()
    {
        auto result = AllocateChecked();
        return std::holds_alternative<D3D12CommandBuffer *>(result) ? std::get<D3D12CommandBuffer *>(result) : nullptr;
    }
    std::variant<GpuError, D3D12CommandBuffer *> D3D12CommandPool::AllocateChecked(bool requireExtended)
    {
        const auto                    &fn = device.GetFunctions();
        ComPtr<ID3D12CommandAllocator> allocator;
        if (sharedAllocator) {
            if (!sharedAllocatorHandle) {
                const auto result = fn.createAllocator(device.GetNativeHandle(), listType, sharedAllocatorHandle.GetAddressOf());
                if (FAILED(result))
                    return D3D12Error(result);
            }
            allocator = sharedAllocatorHandle;
        } else {
            const auto result = fn.createAllocator(device.GetNativeHandle(), listType, allocator.GetAddressOf());
            if (FAILED(result))
                return D3D12Error(result);
        }
        ComPtr<ID3D12GraphicsCommandList>  list;
        ComPtr<ID3D12GraphicsCommandList1> extended;
        auto result = requireExtended ? fn.createList1(device.GetNativeHandle(), listType, allocator.Get(), extended.GetAddressOf())
                                      : fn.createList(device.GetNativeHandle(), listType, allocator.Get(), list.GetAddressOf());
        if (FAILED(result))
            return D3D12Error(result);
        if (requireExtended)
            list = extended;
        result = fn.closeList(list.Get());
        if (FAILED(result))
            return D3D12Error(result);
        auto *command = new D3D12CommandBuffer(device, std::move(list), std::move(allocator), std::move(extended));
        allocatedBuffers.push_back(command);
        return command;
    }
} // namespace sky::aurora
