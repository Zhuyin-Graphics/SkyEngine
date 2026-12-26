#include <rdg/D3D12RenderBackend.h>

#include "D3D12BindlessTable.h"
#include "D3D12FrameContext.h"
#include <D3D12Buffer.h>
#include <D3D12CommandPool.h>
#include <D3D12Conversion.h>
#include <D3D12Device.h>
#include <D3D12FreeRangeList.h>
#include <D3D12Image.h>
#include <D3D12Queue.h>
#include <common/BackendValidationUtils.h>
#include <common/BindingGroupCache.h>
#include <common/FrameContext.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sky::aurora {
    namespace {
        D3D12_RESOURCE_STATES TargetUploadedImageState(const BackendImageDesc &desc) noexcept
        {
            if (desc.usage.TestBit(ImageUsageFlagBit::SAMPLED))
                return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            return D3D12_RESOURCE_STATE_COMMON;
        }

        struct D3D12Region2BindingEntry {
            uint32_t                    baseIndex = 0;
            uint32_t                    blockSize = 0;
            D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
        };

        struct D3D12Region2SamplerEntry {
            uint32_t                    baseIndex = 0;
            uint32_t                    count     = 0;
            D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
        };

        struct UploadCmdEntry {
            std::unique_ptr<D3D12CommandPool> pool;
            D3D12CommandBuffer               *cmdBuf   = nullptr;
            D3D12_COMMAND_LIST_TYPE           listType = D3D12_COMMAND_LIST_TYPE_COPY;
        };

        struct InFlightUpload {
            uint64_t               fenceValue  = 0;
            uint64_t               uploadValue = 0;
            UploadCmdEntry         cmdEntry;
            BufferPtr              pooledScratch;
            std::vector<BufferPtr> pinnedBuffers;
            std::vector<ImagePtr>  pinnedImages;
        };

        struct PreparedImageUpload {
            size_t   cmdIndex     = 0;
            bool     directCopy   = false;
            uint32_t fpWidth      = 0;
            uint32_t fpHeight     = 0;
            uint32_t fpDepth      = 1;
            uint64_t tightRow     = 0;
            uint64_t srcPitch     = 0;
            uint64_t alignedRow   = 0;
            uint64_t totalRows    = 0;
            uint64_t scratchOff   = 0;
        };
    } // namespace

    struct D3D12RenderBackend::State {
        RenderBackendInit initInfo;
        bool              unifiedHeaps    = false;
        uint32_t          region2Base     = 0;
        uint32_t          region2Capacity = 0;
        uint32_t          region3Base     = 0;
        uint32_t          region3Capacity = 0;
        uint32_t          samplerBase     = 0;
        uint32_t          samplerCapacity = 0;

        // Region 2 persistent binding group cache & bounded LRU sampler table cache (<= 2048 total samplers).
        std::mutex                                                                                      region2BgAllocMutex;
        PowerOfTwoBlockAllocator                                                                        region2BgAllocator;
        BindingGroupCache<D3D12Region2BindingEntry>                                                     bindingGroupCache;
        std::mutex                                                                                      region2SmpAllocMutex;
        D3D12FreeRangeList                                                                              region2SamplerFreeRanges;
        BindingGroupCache<D3D12Region2SamplerEntry, D3D12SamplerTableKey, D3D12SamplerTableKeyHash>     samplerTableCache;

        // Region 3 per-context slice pool carved from the unified CBV/SRV/UAV heap.
        std::mutex         region3AllocMutex;
        D3D12FreeRangeList region3FreeRanges;

        // Active contexts indexed by contextTag for exported AllocateDescriptors compatibility.
        std::mutex                                        contextsMutex;
        std::unordered_map<uint16_t, D3D12FrameContext *> activeContexts;

        // Generational handles for per-context internal upload ring pages excluded from Region 2 caching.
        mutable std::shared_mutex                                            internalUploadPagesMutex;
        std::unordered_set<BufferHandle, BackendHandleHash<BufferHandleTag>> internalUploadPages;
        std::atomic_uint32_t                                                 internalUploadPageCount{0u};

        // Shared tracked-state lock ordered strictly after graphicsQueueMutex.
        std::shared_ptr<std::mutex> trackedStateMutex = std::make_shared<std::mutex>();

        // Unified 64-bit upload fence, Win32 completion callback, and pooled upload command/scratch resources.
        ComPtr<ID3D12Fence>         uploadFence;
        HANDLE                      uploadFenceEvent        = nullptr;
        HANDLE                      uploadWaitHandle        = nullptr;
        std::atomic_uint64_t        uploadFenceSubmitted{0u};
        std::atomic_uint64_t        uploadFenceWaited{0u};
        bool                        lastUploadUsedCopyQueue = false;
        uint64_t                    maxRetiredUploadValue   = 0u;
        std::atomic_bool            destroying{false};

        std::mutex                  uploadPoolMutex;
        std::vector<UploadCmdEntry> copyUploadFreePool;
        std::vector<UploadCmdEntry> graphicsUploadFreePool;
        std::vector<BufferPtr>      uploadScratchFreePool;
        std::vector<InFlightUpload> inFlightUploads;

        void AdvanceUploadFenceWaited(uint64_t value) noexcept
        {
            uint64_t waited = uploadFenceWaited.load(std::memory_order_acquire);
            while (waited < value && !uploadFenceWaited.compare_exchange_weak(waited, value, std::memory_order_acq_rel, std::memory_order_acquire)) {
            }
        }

        uint64_t RetireCompletedUploads(uint64_t completedFenceVal) noexcept
        {
            std::vector<InFlightUpload> retired;
            uint64_t                    maxVal = 0u;
            {
                std::lock_guard lock(uploadPoolMutex);
                auto            it = inFlightUploads.begin();
                while (it != inFlightUploads.end()) {
                    if (it->fenceValue <= completedFenceVal) {
                        maxVal = std::max(maxVal, it->uploadValue);
                        retired.push_back(std::move(*it));
                        it = inFlightUploads.erase(it);
                    } else {
                        ++it;
                    }
                }
                for (auto &rec : retired) {
                    if (rec.cmdEntry.pool && rec.cmdEntry.cmdBuf) {
                        auto &poolVec = (rec.cmdEntry.listType == D3D12_COMMAND_LIST_TYPE_COPY) ? copyUploadFreePool : graphicsUploadFreePool;
                        poolVec.push_back(std::move(rec.cmdEntry));
                    }
                    if (rec.pooledScratch) {
                        uploadScratchFreePool.push_back(std::move(rec.pooledScratch));
                    }
                }
                maxRetiredUploadValue = std::max(maxRetiredUploadValue, maxVal);
            }
            // Drop pinned staging/destination resources strictly outside uploadPoolMutex.
            retired.clear();
            return maxVal;
        }

        static VOID CALLBACK OnUploadFenceSignaled(PVOID context, BOOLEAN /*timerOrWaitFired*/)
        {
            auto *backend = static_cast<D3D12RenderBackend *>(context);
            if (!backend || backend->state->destroying.load(std::memory_order_acquire) || !backend->state->uploadFence)
                return;
            const uint64_t completedVal = backend->device.GetFunctions().completed(backend->state->uploadFence.Get());
            if (completedVal == UINT64_MAX) {
                backend->ObserveFailure(FrameError{FrameErrorCode::DEVICE_LOST, "D3D12 upload fence reported device lost"});
                std::vector<uint64_t> failedVals;
                {
                    std::lock_guard lock(backend->state->uploadPoolMutex);
                    for (const auto &rec : backend->state->inFlightUploads) {
                        if (rec.uploadValue > 0u)
                            failedVals.push_back(rec.uploadValue);
                    }
                }
                for (const uint64_t v : failedVals)
                    backend->NotifyUploadCompleted(v, true);
                return;
            }
            const uint64_t maxVal = backend->state->RetireCompletedUploads(completedVal);
            if (maxVal > 0u)
                backend->NotifyUploadCompleted(maxVal, false);
        }
    };

    D3D12RenderBackend::D3D12RenderBackend(D3D12Device &dev)
        : RhiRenderBackendBase(dev), state(std::make_unique<State>()), device(dev)
    {
    }

    D3D12RenderBackend::~D3D12RenderBackend()
    {
        state->destroying.store(true, std::memory_order_release);

        if (state->uploadWaitHandle) {
            UnregisterWaitEx(state->uploadWaitHandle, INVALID_HANDLE_VALUE);
            state->uploadWaitHandle = nullptr;
        }

        OnWaitIdle();
        ShutdownBase();

        state->bindingGroupCache.Clear();
        state->samplerTableCache.Clear();
        {
            std::unique_lock lock(state->internalUploadPagesMutex);
            state->internalUploadPages.clear();
            state->internalUploadPageCount.store(0u, std::memory_order_release);
        }

        if (state->uploadFenceEvent) {
            CloseHandle(state->uploadFenceEvent);
            state->uploadFenceEvent = nullptr;
        }
        {
            std::lock_guard lock(state->uploadPoolMutex);
            state->inFlightUploads.clear();
            state->copyUploadFreePool.clear();
            state->graphicsUploadFreePool.clear();
            state->uploadScratchFreePool.clear();
        }
        state->uploadFence.Reset();
    }

    bool D3D12RenderBackend::InitBackend(const RenderBackendInit &init)
    {
        state->initInfo = init;
        if (init.samplerDescriptors > D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE ||
            init.resourceDescriptors > D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1)
            return false;

        // Populate AdapterInfo from DXGI_ADAPTER_DESC1.
        {
            const auto &desc          = device.GetAdapterDesc();
            auto       &info          = MutableAdapterInfo();
            info.vendorId             = desc.VendorId;
            info.deviceId             = desc.DeviceId;
            info.dedicatedVideoMemory = desc.DedicatedVideoMemory;
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
                info.type = AdapterType::SOFTWARE;
            else if (device.GetCapability().isUMA)
                info.type = AdapterType::INTEGRATED;
            else
                info.type = AdapterType::DISCRETE;
        }

        // Populate DX12 capability probes and apply desktop force-downgrade switches.
        {
            auto &caps              = MutableCapabilities();
            caps.supportsResidencySet = false;
            if (!init.forceDisableDepthStencilResolve && !device.CheckDepthResolveSupport().has_value()) {
                caps.supportsDepthStencilResolve = true;
                caps.supportedDepthResolveModeMask =
                    static_cast<uint8_t>(DepthResolveModeFlagBit::MINIMUM) | static_cast<uint8_t>(DepthResolveModeFlagBit::MAXIMUM);
            } else {
                caps.supportsDepthStencilResolve   = false;
                caps.supportedDepthResolveModeMask = 0u;
            }
            if (init.forceDisableBindless) {
                caps.bindless             = BindlessCapability::NONE;
                caps.maxBindlessResources = 0u;
                caps.maxBindlessSamplers  = 0u;
            }
        }

        // Configure 3-region unified shader-visible heaps when SM6.6+ Tier >= 3 and not force-disabled.
        auto *bindless = device.GetBindlessTable();
        if (!init.forceDisableBindless && bindless && bindless->GetCapability() == BindlessCapability::INDEX_HEAP) {
            state->unifiedHeaps      = true;
            const uint32_t resBase   = bindless->TransientResourceBase();
            const uint32_t resCap    = bindless->TransientResourceCapacity();
            const uint32_t maxR2Cap  = resCap / 2u;
            state->region2Base       = resBase;
            state->region2Capacity   = std::min<uint32_t>(init.persistentBindingGroupDescriptors, maxR2Cap);
            state->region3Base       = resBase + state->region2Capacity;
            state->region3Capacity   = resCap - state->region2Capacity;

            state->region2BgAllocator.Reset(state->region2Base, state->region2Capacity);
            state->bindingGroupCache.SetMaxCapacity(state->region2Capacity);
            state->bindingGroupCache.SetDestroyCallback([this](D3D12Region2BindingEntry &entry) {
                std::lock_guard lock(state->region2BgAllocMutex);
                state->region2BgAllocator.Free(entry.baseIndex, entry.blockSize);
            });
            state->region3FreeRanges.Reset(state->region3Base, state->region3Capacity);

            const uint32_t maxSmpCap = bindless->TransientSamplerCapacity();
            const uint32_t reqSmpCap = init.persistentSamplerTableDescriptors ? init.persistentSamplerTableDescriptors : maxSmpCap;
            state->samplerBase       = bindless->TransientSamplerBase();
            state->samplerCapacity   = std::min<uint32_t>(reqSmpCap, maxSmpCap);
            state->region2SamplerFreeRanges.Reset(state->samplerBase, maxSmpCap);
            state->samplerTableCache.SetMaxCapacity(state->samplerCapacity);
            state->samplerTableCache.SetDestroyCallback([this](D3D12Region2SamplerEntry &entry) {
                std::lock_guard lock(state->region2SmpAllocMutex);
                state->region2SamplerFreeRanges.Free(entry.baseIndex, entry.count);
            });
        } else {
            state->unifiedHeaps = false;
        }

        // Create 64-bit upload timeline fence and OS-native RegisterWaitForSingleObject wakeup.
        if (FAILED(device.GetNativeHandle()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state->uploadFence))))
            return false;
        state->uploadFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!state->uploadFenceEvent ||
            !RegisterWaitForSingleObject(&state->uploadWaitHandle, state->uploadFenceEvent, &State::OnUploadFenceSignaled, this, INFINITE,
                                         WT_EXECUTEDEFAULT))
            return false;

        return true;
    }

    std::variant<FrameError, std::unique_ptr<IFrameContext>>
    D3D12RenderBackend::CreateNativeFrameContext(const FrameContextInit &init, TimelineId timelineId) noexcept
    {
        if (init.transientSamplerDescriptors > D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE ||
            init.transientResourceDescriptors > D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "FrameContext descriptor budget exceeds DX12 heap limits"};

        auto ctx = std::make_unique<D3D12FrameContext>(device, *this, timelineId);
        if (!ctx->InitBase(init))
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to initialize D3D12FrameContext"};
        return std::unique_ptr<IFrameContext>(std::move(ctx));
    }

    D3D12DescriptorAllocation
    D3D12RenderBackend::AllocateDescriptors(BackendFrameSlot slot, D3D12_DESCRIPTOR_HEAP_TYPE type, uint32_t count)
    {
        const uint16_t     tag = UnpackSlotContextTag(slot.generation);
        D3D12FrameContext *ctx = nullptr;
        {
            std::lock_guard lock(state->contextsMutex);
            const auto      it = state->activeContexts.find(tag);
            if (it != state->activeContexts.end())
                ctx = it->second;
        }
        if (!ctx)
            return FrameError{FrameErrorCode::WRONG_CONTEXT, "Frame slot does not match any active D3D12FrameContext"};
        return ctx->AllocateDescriptors(slot, type, count);
    }

    FrameOperationResult D3D12RenderBackend::UnregisterBindless(BindlessHandle handle) noexcept
    {
        if (GetCapabilities().bindless == BindlessCapability::NONE)
            return FrameError{FrameErrorCode::UNSUPPORTED, "Bindless is disabled or unsupported"};
        auto *bindless = device.GetBindlessTable();
        if (!bindless)
            return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 bindless table unavailable"};
        auto res = bindless->BeginRetire(handle);
        if (std::holds_alternative<FrameError>(res))
            return res;

        RetireSet retire = CaptureRetireSet();
        if (IsRetired(retire)) {
            bindless->FinishRetire(handle.kind, handle.index);
        } else {
            EnqueueRetire(std::move(retire), [bindless, kind = handle.kind, index = handle.index]() { bindless->FinishRetire(kind, index); });
        }
        return FrameOperationComplete{};
    }

    bool D3D12RenderBackend::UsesUnifiedHeaps() const noexcept
    {
        return state->unifiedHeaps;
    }

    uint32_t D3D12RenderBackend::GetRegion2Capacity() const noexcept
    {
        return state->region2Capacity;
    }

    uint32_t D3D12RenderBackend::GetRegion3Capacity() const noexcept
    {
        return state->region3Capacity;
    }

    std::variant<FrameError, D3D12Region2BindingResult>
    D3D12RenderBackend::AcquireRegion2BindingGroup(BindingGroupCacheKey          key,
                                                   uint32_t                      descriptorCount,
                                                   SyncPoint                     usePoint,
                                                   const D3D12DescriptorWriteFn &writeFn)
    {
        auto *bindless = device.GetBindlessTable();
        if (!state->unifiedHeaps || !bindless || !bindless->GetResourceHeap() || state->region2Capacity == 0u)
            return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 Region 2 binding group cache is inactive"};
        if (descriptorCount == 0u)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Region 2 binding group requires nonzero descriptor count"};

        const uint32_t blockSize = PowerOfTwoBlockAllocator::RoundUpPow2(descriptorCount);
        auto           isRetired = [this](const RetireSet &retireSet) noexcept { return IsRetired(retireSet); };

        auto acquired = state->bindingGroupCache.Acquire(
            std::move(key), blockSize, usePoint, isRetired,
            [&]() -> std::variant<FrameError, D3D12Region2BindingEntry> {
                std::optional<uint32_t> off;
                uint32_t                allocSize = 0u;
                {
                    std::lock_guard lock(state->region2BgAllocMutex);
                    off = state->region2BgAllocator.Allocate(blockSize, &allocSize);
                }
                if (!off) {
                    (void)state->bindingGroupCache.EvictRetired(isRetired);
                    std::lock_guard lock(state->region2BgAllocMutex);
                    if (state->region2BgAllocator.UsedCapacity() == 0u)
                        state->region2BgAllocator.Reset(state->region2Base, state->region2Capacity);
                    off = state->region2BgAllocator.Allocate(blockSize, &allocSize);
                }
                if (!off)
                    return FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 Region 2 CBV/SRV/UAV block allocator exhausted"};

                writeFn(bindless->ResourceCpuHandle(*off));
                return D3D12Region2BindingEntry{*off, allocSize, bindless->ResourceGpuHandle(*off)};
            });
        if (auto *error = std::get_if<FrameError>(&acquired))
            return std::move(*error);
        const auto &res = std::get<BindingGroupCache<D3D12Region2BindingEntry>::AcquireResult>(acquired);
        return D3D12Region2BindingResult{bindless->GetResourceHeap(), res.value.gpu, res.hit};
    }

    std::variant<FrameError, D3D12Region2SamplerResult>
    D3D12RenderBackend::AcquireRegion2SamplerTable(std::span<const D3D12_SAMPLER_DESC> descs, SyncPoint usePoint)
    {
        auto *bindless = device.GetBindlessTable();
        if (!state->unifiedHeaps || !bindless || !bindless->GetSamplerHeap() || state->samplerCapacity == 0u)
            return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 Region 2 sampler table cache is inactive"};
        if (descs.empty())
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Sampler table requires at least one sampler"};

        const uint32_t count     = static_cast<uint32_t>(descs.size());
        auto           key       = D3D12SamplerTableKey::FromDescs(descs);
        auto           isRetired = [this](const RetireSet &retireSet) noexcept { return IsRetired(retireSet); };

        auto acquired = state->samplerTableCache.Acquire(
            std::move(key), count, usePoint, isRetired,
            [&]() -> std::variant<FrameError, D3D12Region2SamplerEntry> {
                uint32_t baseIndex = 0u;
                bool     allocated = false;
                {
                    std::lock_guard lock(state->region2SmpAllocMutex);
                    allocated = state->region2SamplerFreeRanges.Allocate(count, baseIndex);
                }
                if (!allocated) {
                    (void)state->samplerTableCache.EvictRetired(isRetired);
                    std::lock_guard lock(state->region2SmpAllocMutex);
                    allocated = state->region2SamplerFreeRanges.Allocate(count, baseIndex);
                }
                if (!allocated)
                    return FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 shader-visible sampler heap 2048 limit exhausted"};

                auto *native = device.GetNativeHandle();
                for (uint32_t i = 0; i < count; ++i)
                    native->CreateSampler(&descs[i], bindless->SamplerCpuHandle(baseIndex + i));
                return D3D12Region2SamplerEntry{baseIndex, count, bindless->SamplerGpuHandle(baseIndex)};
            });
        if (auto *error = std::get_if<FrameError>(&acquired))
            return std::move(*error);
        const auto &res = std::get<BindingGroupCache<D3D12Region2SamplerEntry, D3D12SamplerTableKey, D3D12SamplerTableKeyHash>::AcquireResult>(acquired);
        return D3D12Region2SamplerResult{bindless->GetSamplerHeap(), res.value.gpu, res.hit};
    }

    bool D3D12RenderBackend::AllocateRegion3Slice(uint32_t count, uint32_t &outBase) noexcept
    {
        if (!state->unifiedHeaps || count == 0u)
            return false;
        std::lock_guard lock(state->region3AllocMutex);
        return state->region3FreeRanges.Allocate(count, outBase);
    }

    void D3D12RenderBackend::ReleaseRegion3Slice(uint32_t base, uint32_t count) noexcept
    {
        if (!state->unifiedHeaps || count == 0u)
            return;
        std::lock_guard lock(state->region3AllocMutex);
        state->region3FreeRanges.Free(base, count);
    }

    bool D3D12RenderBackend::AllocateUnifiedTransientSamplers(uint32_t count, uint32_t &outBase) noexcept
    {
        if (!state->unifiedHeaps || count == 0u)
            return false;
        {
            std::lock_guard lock(state->region2SmpAllocMutex);
            if (state->region2SamplerFreeRanges.Allocate(count, outBase))
                return true;
        }
        auto isRetired = [this](const RetireSet &retireSet) noexcept { return IsRetired(retireSet); };
        (void)state->samplerTableCache.EvictRetired(isRetired);
        std::lock_guard lock(state->region2SmpAllocMutex);
        return state->region2SamplerFreeRanges.Allocate(count, outBase);
    }

    void D3D12RenderBackend::FreeUnifiedTransientSamplers(uint32_t base, uint32_t count) noexcept
    {
        if (!state->unifiedHeaps || count == 0u)
            return;
        std::lock_guard lock(state->region2SmpAllocMutex);
        state->region2SamplerFreeRanges.Free(base, count);
    }

    void D3D12RenderBackend::InsertGraphicsWaitForCopyUploads(D3D12Queue *graphicsQueue) noexcept
    {
        if (!graphicsQueue || !state->uploadFence)
            return;
        const uint64_t submitted = state->uploadFenceSubmitted.load(std::memory_order_acquire);
        const uint64_t waited    = state->uploadFenceWaited.load(std::memory_order_acquire);
        if (submitted <= waited)
            return;
        const uint64_t done = device.GetFunctions().completed(state->uploadFence.Get());
        if (done != UINT64_MAX && done >= submitted) {
            state->AdvanceUploadFenceWaited(submitted);
            return;
        }
        (void)device.GetFunctions().wait(graphicsQueue->GetNativeHandle(), state->uploadFence.Get(), submitted);
        state->AdvanceUploadFenceWaited(submitted);
    }

    std::shared_ptr<std::mutex> D3D12RenderBackend::GetTrackedStateMutex() const noexcept
    {
        return state->trackedStateMutex;
    }

    void D3D12RenderBackend::RegisterFrameContext(uint16_t contextTag, D3D12FrameContext *context)
    {
        std::lock_guard lock(state->contextsMutex);
        state->activeContexts[contextTag] = context;
    }

    void D3D12RenderBackend::UnregisterFrameContext(uint16_t contextTag) noexcept
    {
        std::lock_guard lock(state->contextsMutex);
        state->activeContexts.erase(contextTag);
    }

    void D3D12RenderBackend::RegisterInternalUploadPageHandle(BufferHandle handle) noexcept
    {
        if (!handle.IsValid())
            return;
        std::unique_lock lock(state->internalUploadPagesMutex);
        std::erase_if(state->internalUploadPages, [this](const BufferHandle &h) { return !GetBufferDesc(h).has_value(); });
        state->internalUploadPages.insert(handle);
        state->internalUploadPageCount.store(static_cast<uint32_t>(state->internalUploadPages.size()), std::memory_order_release);
    }

    bool D3D12RenderBackend::IsInternalUploadPage(BufferHandle handle) const noexcept
    {
        if (!handle.IsValid() || state->internalUploadPageCount.load(std::memory_order_acquire) == 0u)
            return false;
        std::shared_lock lock(state->internalUploadPagesMutex);
        return state->internalUploadPages.contains(handle);
    }

    FrameOperationResult D3D12RenderBackend::SubmitNativeUploads(std::span<const ResolvedUploadCommand> commands,
                                                                 const UploadRoutingDecision           &routing,
                                                                 uint64_t                               uploadValue) noexcept
    {
        // Called under GetUploadSubmitMutex(); follow strict DAG: uploadSubmitMutex -> (copyQueueMutex | graphicsQueueMutex) -> trackedStateMutex.
        if (!state->uploadFence)
            return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 upload fence unavailable"};

        bool                             hasImages          = false;
        bool                             anyNonZeroTransfer = false;
        uint64_t                         scratchBytesNeeded = 0u;
        std::vector<PreparedImageUpload> preparedImages;

        for (size_t i = 0; i < commands.size(); ++i) {
            const auto &cmd = commands[i];
            if (!cmd.stagingBuffer || cmd.stagingBuffer->GetDevice() != &device)
                return FrameError{FrameErrorCode::WRONG_CONTEXT, "Upload staging buffer belongs to another device"};
            if (cmd.kind == UploadCommandKind::BUFFER) {
                if (!cmd.dstBuffer || cmd.dstBuffer->GetDevice() != &device)
                    return FrameError{FrameErrorCode::WRONG_CONTEXT, "Upload destination buffer belongs to another device"};
                if (cmd.byteSize > 0u)
                    anyNonZeroTransfer = true;
            } else {
                hasImages          = true;
                anyNonZeroTransfer = true;
                if (!cmd.dstImage || cmd.dstImage->GetDevice() != &device)
                    return FrameError{FrameErrorCode::WRONG_CONTEXT, "Upload destination image belongs to another device"};
                const auto &fmt = GetImageFormatInfo(cmd.dstImageDesc.format);
                if (!fmt.blockSize || !cmd.imageExtent.width || !cmd.imageExtent.height || !cmd.imageExtent.depth)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid DX12 image upload format or extent"};

                const uint32_t bw = std::max(1u, fmt.blockWidth);
                const uint32_t bh = std::max(1u, fmt.blockHeight);
                const uint64_t bx = (static_cast<uint64_t>(cmd.imageExtent.width) + bw - 1u) / bw;
                const uint64_t by = (static_cast<uint64_t>(cmd.imageExtent.height) + bh - 1u) / bh;

                uint64_t tightRow  = 0u;
                uint64_t totalRows = 0u;
                if (!CheckedMulU64(bx, fmt.blockSize, tightRow) || !CheckedMulU64(by, cmd.imageExtent.depth, totalRows))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "DX12 image upload dimensions overflow"};

                const uint64_t srcPitch   = cmd.rowPitch ? static_cast<uint64_t>(cmd.rowPitch) : tightRow;
                const uint64_t alignedRow = AlignUpU64(tightRow, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
                if (alignedRow == UINT64_MAX)
                    return FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 image upload row alignment overflow"};

                uint64_t directTail = 0u;
                bool     directFits = false;
                if (totalRows > 0u && CheckedMulU64(totalRows - 1u, srcPitch, directTail) &&
                    CheckedAddU64(directTail, tightRow, directTail) && directTail <= cmd.stagingBuffer->GetSize() &&
                    cmd.stagingOffset <= cmd.stagingBuffer->GetSize() - directTail) {
                    directFits = true;
                }

                const bool directCopy = directFits && (cmd.stagingOffset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT == 0u) &&
                                        (srcPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0u) && srcPitch >= tightRow &&
                                        srcPitch <= UINT32_MAX;

                PreparedImageUpload prep{};
                prep.cmdIndex   = i;
                prep.directCopy = directCopy;
                prep.fpWidth    = static_cast<uint32_t>(bx * bw);
                prep.fpHeight   = static_cast<uint32_t>(by * bh);
                prep.fpDepth    = cmd.imageExtent.depth;
                prep.tightRow   = tightRow;
                prep.srcPitch   = srcPitch;
                prep.alignedRow = alignedRow;
                prep.totalRows  = totalRows;

                if (!directCopy) {
                    uint64_t sliceBytes = 0u;
                    if (!CheckedMulU64(alignedRow, totalRows, sliceBytes))
                        return FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 image upload scratch size overflow"};
                    const uint64_t alignedOff = AlignUpU64(scratchBytesNeeded, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
                    if (alignedOff == UINT64_MAX || sliceBytes > UINT64_MAX - alignedOff)
                        return FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 image upload scratch size overflow"};
                    prep.scratchOff    = alignedOff;
                    scratchBytesNeeded = alignedOff + sliceBytes;
                }
                preparedImages.push_back(prep);
            }
        }

        D3D12Queue                   *copyQueue    = device.GetQueue(QueueType::TRANSFER);
        D3D12Queue                   *graphicsQ    = device.GetQueue(QueueType::GRAPHICS);
        const bool                    useCopyQueue = routing.useCopyQueue && !hasImages && (copyQueue != nullptr);
        D3D12Queue                   *targetQueue  = useCopyQueue ? copyQueue : graphicsQ;
        const D3D12_COMMAND_LIST_TYPE listType     = useCopyQueue ? D3D12_COMMAND_LIST_TYPE_COPY : D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (!targetQueue)
            return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 upload queue unavailable"};

        // Reclaim completed upload pools before allocating from the free lists.
        const uint64_t completedBefore = device.GetFunctions().completed(state->uploadFence.Get());
        if (completedBefore != UINT64_MAX) {
            const uint64_t retiredVal = state->RetireCompletedUploads(completedBefore);
            if (retiredVal > 0u)
                NotifyUploadCompleted(retiredVal, false);
        }

        if (!anyNonZeroTransfer) {
            const uint64_t prevVal = state->uploadFenceSubmitted.load(std::memory_order_acquire);
            if (prevVal == 0u || (completedBefore != UINT64_MAX && completedBefore >= prevVal)) {
                NotifyUploadCompleted(uploadValue, false);
                return FrameOperationComplete{};
            }
        }

        // Borrow or allocate a pooled GPU-only repitch scratch buffer only for unaligned image rows.
        BufferPtr pooledScratch;
        if (scratchBytesNeeded > 0u) {
            {
                std::lock_guard lock(state->uploadPoolMutex);
                for (auto it = state->uploadScratchFreePool.begin(); it != state->uploadScratchFreePool.end(); ++it) {
                    if (*it && (*it)->GetSize() >= scratchBytesNeeded) {
                        pooledScratch = std::move(*it);
                        state->uploadScratchFreePool.erase(it);
                        break;
                    }
                }
            }
            if (!pooledScratch) {
                Buffer::Descriptor scDesc{};
                scDesc.size   = std::max<uint64_t>(scratchBytesNeeded, 65536u);
                scDesc.usage  = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST;
                scDesc.memory = MemoryType::GPU_ONLY;
                pooledScratch = BufferPtr(device.CreateBuffer(scDesc));
                if (!pooledScratch)
                    return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to allocate DX12 image upload repitch scratch buffer"};
            }
        }

        // Borrow or create a pooled command allocator/list for the target queue type.
        UploadCmdEntry cmdEntry{};
        bool           reusedCmd = false;
        {
            std::lock_guard lock(state->uploadPoolMutex);
            auto           &poolVec = useCopyQueue ? state->copyUploadFreePool : state->graphicsUploadFreePool;
            if (!poolVec.empty()) {
                cmdEntry = std::move(poolVec.back());
                poolVec.pop_back();
                reusedCmd = true;
            }
        }
        auto returnUnusedOnFailure = [&]() {
            std::lock_guard lock(state->uploadPoolMutex);
            if (cmdEntry.pool && cmdEntry.cmdBuf) {
                auto &poolVec = (cmdEntry.listType == D3D12_COMMAND_LIST_TYPE_COPY) ? state->copyUploadFreePool : state->graphicsUploadFreePool;
                poolVec.push_back(std::move(cmdEntry));
            }
            if (pooledScratch)
                state->uploadScratchFreePool.push_back(std::move(pooledScratch));
        };

        if (reusedCmd) {
            const auto reset = cmdEntry.pool->TryReset();
            if (!reset.Succeeded()) {
                returnUnusedOnFailure();
                return FrameError{reset.error.code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::ENCODE_FAILED,
                                  "Failed to reset DX12 upload command pool", reset.error};
            }
        } else {
            cmdEntry.listType = listType;
            cmdEntry.pool     = std::make_unique<D3D12CommandPool>(device, listType, true);
            if (!cmdEntry.pool->Init()) {
                returnUnusedOnFailure();
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to initialize DX12 upload command pool"};
            }
            auto alloc = cmdEntry.pool->AllocateChecked(false);
            if (const auto *err = std::get_if<GpuError>(&alloc)) {
                returnUnusedOnFailure();
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to allocate DX12 upload command list", *err};
            }
            cmdEntry.cmdBuf = std::get<D3D12CommandBuffer *>(alloc);
        }

        const auto begun = cmdEntry.cmdBuf->BeginAfterPoolReset(false);
        if (FAILED(begun)) {
            returnUnusedOnFailure();
            return FrameError{FrameErrorCode::ENCODE_FAILED, "Failed to begin DX12 upload command list", D3D12Error(begun)};
        }

        ID3D12GraphicsCommandList *list = cmdEntry.cmdBuf->GetNativeHandle();
        struct ImageStateUpdate {
            D3D12Image           *image       = nullptr;
            uint32_t              subresource = 0;
            D3D12_RESOURCE_STATES afterState  = D3D12_RESOURCE_STATE_COMMON;
        };
        std::vector<ImageStateUpdate> imageUpdates;

        // Acquire queue lock strictly before trackedStateMutex when image transitions are recorded.
        std::unique_lock<std::mutex> queueLock(useCopyQueue ? GetCopyQueueMutex() : GetGraphicsQueueMutex(), std::defer_lock);
        std::unique_lock<std::mutex> stateLock(*state->trackedStateMutex, std::defer_lock);

        if (hasImages) {
            queueLock.lock();
            stateLock.lock();

            std::vector<D3D12_RESOURCE_BARRIER> preBarriers;
            std::vector<D3D12_RESOURCE_BARRIER> postBarriers;
            imageUpdates.reserve(preparedImages.size());
            preBarriers.reserve(preparedImages.size());
            postBarriers.reserve(preparedImages.size());

            for (const auto &prep : preparedImages) {
                const auto    &cmd    = commands[prep.cmdIndex];
                auto          *d3dImg = static_cast<D3D12Image *>(cmd.dstImage.Get());
                const uint32_t sub    = cmd.mipLevel + cmd.arrayLayer * cmd.dstImageDesc.mipLevels;
                const bool     seen   = std::any_of(imageUpdates.begin(), imageUpdates.end(),
                                                    [&](const ImageStateUpdate &u) { return u.image == d3dImg && u.subresource == sub; });
                if (seen)
                    continue;
                const D3D12_RESOURCE_STATES beforeState = d3dImg->GetTrackedState(sub);
                const D3D12_RESOURCE_STATES afterState  = TargetUploadedImageState(cmd.dstImageDesc);
                imageUpdates.push_back({d3dImg, sub, afterState});
                if (beforeState != D3D12_RESOURCE_STATE_COPY_DEST) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.pResource   = d3dImg->GetNativeHandle();
                    b.Transition.Subresource = sub;
                    b.Transition.StateBefore = beforeState;
                    b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
                    preBarriers.push_back(b);
                }
                if (afterState != D3D12_RESOURCE_STATE_COPY_DEST) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.pResource   = d3dImg->GetNativeHandle();
                    b.Transition.Subresource = sub;
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                    b.Transition.StateAfter  = afterState;
                    postBarriers.push_back(b);
                }
            }
            if (pooledScratch) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource   = static_cast<D3D12Buffer *>(pooledScratch.Get())->GetNativeHandle();
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
                preBarriers.push_back(b);
            }
            if (!preBarriers.empty())
                list->ResourceBarrier(static_cast<UINT>(preBarriers.size()), preBarriers.data());

            // Copy buffer commands and stage any unaligned image rows into GPU-only repitch scratch.
            for (const auto &cmd : commands) {
                if (cmd.kind != UploadCommandKind::BUFFER || cmd.byteSize == 0u)
                    continue;
                auto *src = static_cast<D3D12Buffer *>(cmd.stagingBuffer.Get())->GetNativeHandle();
                auto *dst = static_cast<D3D12Buffer *>(cmd.dstBuffer.Get())->GetNativeHandle();
                list->CopyBufferRegion(dst, cmd.dstOffset, src, cmd.stagingOffset, cmd.byteSize);
            }

            if (pooledScratch) {
                ID3D12Resource *scratchRes = static_cast<D3D12Buffer *>(pooledScratch.Get())->GetNativeHandle();
                for (const auto &prep : preparedImages) {
                    if (prep.directCopy)
                        continue;
                    const auto     &cmd = commands[prep.cmdIndex];
                    ID3D12Resource *src = static_cast<D3D12Buffer *>(cmd.stagingBuffer.Get())->GetNativeHandle();
                    for (uint64_t r = 0; r < prep.totalRows; ++r) {
                        list->CopyBufferRegion(scratchRes, prep.scratchOff + r * prep.alignedRow, src, cmd.stagingOffset + r * prep.srcPitch,
                                               prep.tightRow);
                    }
                }
                D3D12_RESOURCE_BARRIER b{};
                b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource   = scratchRes;
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
                list->ResourceBarrier(1u, &b);
            }

            for (const auto &prep : preparedImages) {
                const auto *cmd    = &commands[prep.cmdIndex];
                const auto *d3dImg = static_cast<const D3D12Image *>(cmd->dstImage.Get());
                D3D12_TEXTURE_COPY_LOCATION dstLoc{};
                dstLoc.pResource        = d3dImg->GetNativeHandle();
                dstLoc.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dstLoc.SubresourceIndex = cmd->mipLevel + cmd->arrayLayer * cmd->dstImageDesc.mipLevels;

                D3D12_TEXTURE_COPY_LOCATION srcLoc{};
                srcLoc.Type                               = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                srcLoc.PlacedFootprint.Footprint.Format   = d3dImg->GetDxgiFormat();
                srcLoc.PlacedFootprint.Footprint.Width    = prep.fpWidth;
                srcLoc.PlacedFootprint.Footprint.Height   = prep.fpHeight;
                srcLoc.PlacedFootprint.Footprint.Depth    = prep.fpDepth;
                if (prep.directCopy) {
                    srcLoc.pResource                          = static_cast<D3D12Buffer *>(cmd->stagingBuffer.Get())->GetNativeHandle();
                    srcLoc.PlacedFootprint.Offset             = cmd->stagingOffset;
                    srcLoc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(prep.srcPitch);
                } else {
                    srcLoc.pResource                          = static_cast<D3D12Buffer *>(pooledScratch.Get())->GetNativeHandle();
                    srcLoc.PlacedFootprint.Offset             = prep.scratchOff;
                    srcLoc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(prep.alignedRow);
                }
                list->CopyTextureRegion(&dstLoc, static_cast<UINT>(cmd->imageOffset.x), static_cast<UINT>(cmd->imageOffset.y),
                                        static_cast<UINT>(cmd->imageOffset.z), &srcLoc, nullptr);
            }

            if (!postBarriers.empty())
                list->ResourceBarrier(static_cast<UINT>(postBarriers.size()), postBarriers.data());
        } else {
            for (const auto &cmd : commands) {
                if (cmd.kind != UploadCommandKind::BUFFER || cmd.byteSize == 0u)
                    continue;
                auto *src = static_cast<D3D12Buffer *>(cmd.stagingBuffer.Get())->GetNativeHandle();
                auto *dst = static_cast<D3D12Buffer *>(cmd.dstBuffer.Get())->GetNativeHandle();
                list->CopyBufferRegion(dst, cmd.dstOffset, src, cmd.stagingOffset, cmd.byteSize);
            }
        }

        const auto ended = cmdEntry.cmdBuf->EndChecked();
        if (FAILED(ended)) {
            if (stateLock.owns_lock())
                stateLock.unlock();
            if (queueLock.owns_lock())
                queueLock.unlock();
            returnUnusedOnFailure();
            return FrameError{FrameErrorCode::ENCODE_FAILED, "Failed to close DX12 upload command list", D3D12Error(ended)};
        }

        if (!queueLock.owns_lock())
            queueLock.lock();

        // Preserve upload timeline ordering when switching between COPY and DIRECT queues.
        const uint64_t prevFenceVal = state->uploadFenceSubmitted.load(std::memory_order_acquire);
        const uint64_t completedNow = device.GetFunctions().completed(state->uploadFence.Get());
        if (prevFenceVal > 0u && state->lastUploadUsedCopyQueue != useCopyQueue &&
            (completedNow == UINT64_MAX || completedNow < prevFenceVal)) {
            (void)device.GetFunctions().wait(targetQueue->GetNativeHandle(), state->uploadFence.Get(), prevFenceVal);
            if (!useCopyQueue)
                state->AdvanceUploadFenceWaited(prevFenceVal);
        }

        ID3D12CommandList *rawLists[] = {list};
        device.GetFunctions().execute(targetQueue->GetNativeHandle(), 1u, rawLists);

        if (!imageUpdates.empty()) {
            std::unordered_set<D3D12Image *> bumpedImages;
            for (const auto &upd : imageUpdates) {
                upd.image->SetTrackedState(upd.subresource, upd.afterState);
                if (bumpedImages.insert(upd.image).second)
                    upd.image->BumpBindingVersion();
            }
        }
        {
            std::unordered_set<D3D12Buffer *> bumpedBuffers;
            for (const auto &cmd : commands) {
                if (cmd.kind == UploadCommandKind::BUFFER && cmd.byteSize > 0u && cmd.dstBuffer &&
                    cmd.dstBuffer->GetDevice() == &device) {
                    auto *d3dBuf = static_cast<D3D12Buffer *>(cmd.dstBuffer.Get());
                    if (bumpedBuffers.insert(d3dBuf).second)
                        d3dBuf->BumpBindingVersion();
                }
            }
        }

        const uint64_t nextFenceVal = prevFenceVal + 1u;
        const HRESULT  sigHr        = device.GetFunctions().signal(targetQueue->GetNativeHandle(), state->uploadFence.Get(), nextFenceVal);

        InFlightUpload rec{};
        rec.cmdEntry      = std::move(cmdEntry);
        rec.pooledScratch = std::move(pooledScratch);
        rec.pinnedBuffers.reserve(commands.size() * 2u);
        for (const auto &cmd : commands) {
            if (cmd.stagingBuffer)
                rec.pinnedBuffers.push_back(cmd.stagingBuffer);
            if (cmd.dstBuffer)
                rec.pinnedBuffers.push_back(cmd.dstBuffer);
            if (cmd.dstImage)
                rec.pinnedImages.push_back(cmd.dstImage);
        }

        if (FAILED(sigHr)) {
            // ExecuteCommandLists already ran; keep resources alive until teardown and fail+advance upload timeline.
            rec.fenceValue  = UINT64_MAX;
            rec.uploadValue = 0u;
            {
                std::lock_guard lock(state->uploadPoolMutex);
                state->inFlightUploads.push_back(std::move(rec));
            }
            if (stateLock.owns_lock())
                stateLock.unlock();
            if (queueLock.owns_lock())
                queueLock.unlock();
            NotifyUploadCompleted(uploadValue, true);
            const bool lost = (sigHr == DXGI_ERROR_DEVICE_REMOVED || sigHr == DXGI_ERROR_DEVICE_RESET || sigHr == DXGI_ERROR_DEVICE_HUNG);
            return FrameError{lost ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::SUBMIT_REJECTED, "DX12 upload queue fence signal failed",
                              D3D12Error(sigHr)};
        }

        state->lastUploadUsedCopyQueue = useCopyQueue;
        state->uploadFenceSubmitted.store(nextFenceVal, std::memory_order_release);
        if (!useCopyQueue) {
            // DIRECT uploads are already FIFO-ordered on GraphicsQueue; no cross-queue wait needed.
            state->AdvanceUploadFenceWaited(nextFenceVal);
        }
        rec.fenceValue  = nextFenceVal;
        rec.uploadValue = uploadValue;
        {
            std::lock_guard lock(state->uploadPoolMutex);
            state->inFlightUploads.push_back(std::move(rec));
        }

        (void)state->uploadFence->SetEventOnCompletion(nextFenceVal, state->uploadFenceEvent);
        return FrameOperationComplete{};
    }

    void D3D12RenderBackend::OnWaitIdle() noexcept
    {
        if (auto *copyQ = device.GetQueue(QueueType::TRANSFER)) {
            std::lock_guard clock(GetCopyQueueMutex());
            copyQ->WaitIdle();
        }
        if (auto *graphicsQ = device.GetQueue(QueueType::GRAPHICS)) {
            std::lock_guard glock(GetGraphicsQueueMutex());
            graphicsQ->WaitIdle();
        }
        if (state->uploadFence) {
            const uint64_t completedVal = device.GetFunctions().completed(state->uploadFence.Get());
            if (completedVal != UINT64_MAX) {
                const uint64_t maxVal = state->RetireCompletedUploads(completedVal);
                uint64_t       known  = maxVal;
                {
                    std::lock_guard lock(state->uploadPoolMutex);
                    known = std::max(known, state->maxRetiredUploadValue);
                }
                if (known > 0u)
                    NotifyUploadCompleted(known, false);
            }
        }
    }

} // namespace sky::aurora
