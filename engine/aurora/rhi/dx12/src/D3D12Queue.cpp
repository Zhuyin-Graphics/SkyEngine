//
// Aurora D3D12 Queue.
//

#include <D3D12CommandPool.h>
#include <D3D12Device.h>
#include <D3D12Fence.h>
#include <D3D12Queue.h>
#include <D3D12Semaphore.h>
#include <algorithm>
#include <aurora/rhi/SubmitInfo.h>
#include <core/logger/Logger.h>
#include <vector>

static const char *TAG = "AuroraDX12";

namespace sky::aurora {

    D3D12Queue::D3D12Queue(D3D12Device &dev, QueueType t, ComPtr<ID3D12CommandQueue> q) : Queue(dev), device(dev), type(t), queue(std::move(q))
    {
    }

    D3D12Queue::~D3D12Queue()
    {
        ReleasePendingUploads();
        if (idleEvent != nullptr) {
            ::CloseHandle(idleEvent);
            idleEvent = nullptr;
        }
    }

    bool D3D12Queue::Init()
    {
        HRESULT hr = device.GetNativeHandle()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&idleFence));
        if (FAILED(hr)) {
            LOG_E(TAG, "queue idle fence creation failed: 0x%08x", hr);
            return false;
        }
        idleEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return idleEvent != nullptr;
    }

    void D3D12Queue::Submit(const SubmitInfo &info)
    {
        const auto result = TrySubmit(info);
        if (result.status != QueueSubmitStatus::ACCEPTED)
            LOG_E(TAG, "Queue submission failed: %lld", result.error.nativeCode);
    }

    QueueSubmitResult D3D12Queue::TrySubmit(const SubmitInfo &info) noexcept
    {
        bool attempted = false;

        if (info.commandBuffers.size() > UINT32_MAX)
            return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};
        std::vector<ID3D12CommandList *> lists;
        lists.reserve(info.commandBuffers.size());
        for (auto *buffer : info.commandBuffers) {
            if (!buffer || buffer->GetDevice() != &device)
                return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};
            auto *native = static_cast<D3D12CommandBuffer *>(buffer);
            if (FAILED(native->GetRecordingError()))
                return {QueueSubmitStatus::REJECTED, D3D12Error(native->GetRecordingError())};
            if (!native->GetNativeHandle())
                return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};
            lists.push_back(native->GetNativeHandle());
        }
        for (const auto *semaphores : {&info.waitSemaphores, &info.signalSemaphores}) {
            for (const auto &entry : *semaphores) {
                if (!entry.semaphore || entry.semaphore->GetDevice() != &device)
                    return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};
                auto *native = static_cast<D3D12Semaphore *>(entry.semaphore);
                if ((native->GetType() == SemaphoreType::TIMELINE && entry.value == UINT64_MAX) ||
                    (native->GetType() == SemaphoreType::BINARY && native->GetBinaryWaitValue() >= UINT64_MAX - 1))
                    return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};
            }
        }
        if (info.fence) {
            if (info.fence->GetDevice() != &device)
                return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};
            auto *native = static_cast<D3D12Fence *>(info.fence);
            if (native->GetPendingValue() >= UINT64_MAX - 1)
                return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};
        }
        const auto failure = [&](HRESULT hr) {
            const auto lost = device.GetFunctions().removed(device.GetNativeHandle());
            return QueueSubmitResult{attempted ? QueueSubmitStatus::INDETERMINATE : QueueSubmitStatus::REJECTED,
                                     FAILED(lost) ? GpuError{GpuErrorCode::DEVICE_LOST, lost} : D3D12Error(hr)};
        };
        if (const auto lost = device.GetFunctions().removed(device.GetNativeHandle()); FAILED(lost))
            return failure(lost);

        // After the first native queue operation, any failure may leave partially enqueued work.
        for (const auto &w : info.waitSemaphores) {
            auto        *sema  = static_cast<D3D12Semaphore *>(w.semaphore);
            const UINT64 value = (sema->GetType() == SemaphoreType::TIMELINE) ? w.value : sema->GetBinaryWaitValue();
            attempted          = true;
            const auto hr      = device.GetFunctions().wait(queue.Get(), sema->GetNativeHandle(), value);
            if (FAILED(hr))
                return failure(hr);
        }

        if (!lists.empty()) {
            attempted = true;
            device.GetFunctions().execute(queue.Get(), static_cast<UINT>(lists.size()), lists.data());
        }

        for (const auto &s : info.signalSemaphores) {
            auto        *sema  = static_cast<D3D12Semaphore *>(s.semaphore);
            const UINT64 value = (sema->GetType() == SemaphoreType::TIMELINE) ? s.value : sema->AdvanceBinarySignalValue();
            attempted          = true;
            const auto hr      = device.GetFunctions().signal(queue.Get(), sema->GetNativeHandle(), value);
            if (FAILED(hr))
                return failure(hr);
        }

        if (info.fence != nullptr) {
            auto        *fence = static_cast<D3D12Fence *>(info.fence);
            const UINT64 v     = fence->BumpPendingValue();
            attempted          = true;
            const auto hr      = device.GetFunctions().signal(queue.Get(), fence->GetNativeHandle(), v);
            if (FAILED(hr))
                return failure(hr);
        }
        if (const auto lost = device.GetFunctions().removed(device.GetNativeHandle()); FAILED(lost))
            return failure(lost);
        return {QueueSubmitStatus::ACCEPTED};
    }

    void D3D12Queue::WaitIdle()
    {
        ++idleValue;
        // A failed signal must not lead to an infinite wait for an unreachable fence value.
        while (FAILED(device.GetFunctions().signal(queue.Get(), idleFence.Get(), idleValue))) {
            if (FAILED(device.GetFunctions().removed(device.GetNativeHandle())))
                return;
            ::Sleep(1);
        }
        if (idleFence->GetCompletedValue() < idleValue) {
            const auto eventResult = idleFence->SetEventOnCompletion(idleValue, idleEvent);
            if (SUCCEEDED(eventResult))
                ::WaitForSingleObject(idleEvent, INFINITE);
            else
                while (idleFence->GetCompletedValue() < idleValue)
                    ::Sleep(1);
        }
    }

} // namespace sky::aurora
