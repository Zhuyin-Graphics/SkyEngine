//
// Created on 2026/03/29.
//

#include <D3D12Device.h>
#include <D3D12Semaphore.h>
#include <core/logger/Logger.h>

static const char *TAG = "AuroraDX12";

namespace sky::aurora {
    const Device *D3D12Semaphore::GetDevice() const noexcept
    {
        return &device;
    }

    D3D12Semaphore::D3D12Semaphore(D3D12Device &dev) : device(dev)
    {
    }

    D3D12Semaphore::~D3D12Semaphore() = default;

    bool D3D12Semaphore::Init(const Descriptor &desc)
    {
        if (desc.type != SemaphoreType::TIMELINE) {
            LOG_E(TAG, "DX12 semaphores only support SemaphoreType::TIMELINE");
            return false;
        }
        type = desc.type;

        HRESULT hr = device.GetNativeHandle()->CreateFence(desc.initialValue, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence));
        if (FAILED(hr)) {
            LOG_E(TAG, "failed to create ID3D12Fence for semaphore, HRESULT: 0x%08x", hr);
            return false;
        }

        return true;
    }

    void D3D12Semaphore::Signal(uint64_t value)
    {
        fence->Signal(value);
    }

} // namespace sky::aurora
