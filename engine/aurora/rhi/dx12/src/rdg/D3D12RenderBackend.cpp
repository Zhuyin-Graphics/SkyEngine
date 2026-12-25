#include <rdg/D3D12RenderBackend.h>

#include "D3D12BindlessTable.h"
#include "D3D12FrameCompiler.h"
#include <D3D12Buffer.h>
#include <D3D12CommandPool.h>
#include <D3D12Conversion.h>
#include <D3D12Device.h>
#include <D3D12Fence.h>
#include <D3D12Image.h>
#include <D3D12Queue.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <common/BackendValidationUtils.h>
#include <common/FrameEncodingDispatcher.h>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace sky::aurora {
    namespace {
        struct D3D12QuerySlot {
            ComPtr<ID3D12QueryHeap> heap;
            ComPtr<ID3D12Resource>  readback;
            uint32_t                capacity = 0;
        };

        class D3D12Profile final : public FrameGpuProfileReader {
        public:
            std::optional<FrameError> Init(D3D12Device &device, D3D12QuerySlot &slot, uint64_t &cachedFrequency, D3D12CompiledFrame &plan)
            {
                if (!cachedFrequency) {
                    auto *queue = device.GetQueue(QueueType::GRAPHICS);
                    if (!queue)
                        return FrameError{FrameErrorCode::INVALID_STATE, "Profiling requires a graphics queue"};
                    const auto status = queue->GetNativeHandle()->GetTimestampFrequency(&cachedFrequency);
                    if (FAILED(status) || !cachedFrequency)
                        return FrameError{FrameErrorCode::UNSUPPORTED, "Graphics timestamp frequency unavailable", D3D12Error(status)};
                }
                frequency          = cachedFrequency;
                const auto &passes = plan.graph->GetData().passes;
                if (passes.size() > 4096)
                    return FrameError{FrameErrorCode::UNSUPPORTED, "Profiling supports at most 4096 graph passes"};
                const UINT count = 2 + 2 * static_cast<UINT>(passes.size());
                if (!slot.heap || !slot.readback || slot.capacity < count) {
                    const UINT                  allocated = std::max<UINT>(count, 64u);
                    const D3D12_QUERY_HEAP_DESC query{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, allocated, 0};
                    ComPtr<ID3D12QueryHeap>     newHeap;
                    auto                        status = device.GetNativeHandle()->CreateQueryHeap(&query, IID_PPV_ARGS(&newHeap));
                    if (FAILED(status))
                        return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Timestamp heap creation failed", D3D12Error(status)};
                    D3D12_HEAP_PROPERTIES memory{};
                    memory.Type = D3D12_HEAP_TYPE_READBACK;
                    D3D12_RESOURCE_DESC buffer{};
                    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    buffer.Width     = uint64_t(allocated) * sizeof(uint64_t);
                    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
                    buffer.SampleDesc.Count                                    = 1;
                    buffer.Layout                                              = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    ComPtr<ID3D12Resource> newReadback;
                    status = device.GetNativeHandle()->CreateCommittedResource(&memory, D3D12_HEAP_FLAG_NONE, &buffer,
                                                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&newReadback));
                    if (FAILED(status))
                        return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Timestamp readback creation failed", D3D12Error(status)};
                    slot.heap     = std::move(newHeap);
                    slot.readback = std::move(newReadback);
                    slot.capacity = allocated;
                }
                heap     = slot.heap;
                readback = slot.readback;
                for (const auto pass : plan.livePasses) {
                    if (const auto *raster = std::get_if<FrameRasterPass>(&passes[pass])) {
                        profile.intervals.push_back({pass, raster->profileLabel.empty() ? "raster" : raster->profileLabel, 0});
                        plan.encoder->profilePasses.push_back(pass);
                    } else if (const auto *copy = std::get_if<BufferCopyPass>(&passes[pass]); copy && !copy->profileLabel.empty()) {
                        profile.intervals.push_back({pass, copy->profileLabel, 0});
                        plan.encoder->profilePasses.push_back(pass);
                    } else if (const auto *imgCopy = std::get_if<BufferImageCopyPass>(&passes[pass]); imgCopy && !imgCopy->profileLabel.empty()) {
                        profile.intervals.push_back({pass, imgCopy->profileLabel, 0});
                        plan.encoder->profilePasses.push_back(pass);
                    } else if (const auto *clear = std::get_if<ClearImagePass>(&passes[pass]); clear && !clear->profileLabel.empty()) {
                        profile.intervals.push_back({pass, clear->profileLabel, 0});
                        plan.encoder->profilePasses.push_back(pass);
                    } else if (const auto *compute = std::get_if<FrameComputePass>(&passes[pass]); compute && !compute->profileLabel.empty()) {
                        profile.intervals.push_back({pass, compute->profileLabel, 0});
                        plan.encoder->profilePasses.push_back(pass);
                    } else if (const auto *custom = std::get_if<FrameCustomPass>(&passes[pass]); custom && !custom->profileLabel.empty()) {
                        profile.intervals.push_back({pass, custom->profileLabel, 0});
                        plan.encoder->profilePasses.push_back(pass);
                    }
                }
                const uint64_t bufferWidth    = uint64_t(slot.capacity) * sizeof(uint64_t);
                profile.transientPoolBytes    = device.GetTransientPool().GetStats().bytes;
                profile.queryBytes            = 2 * bufferWidth;
                readbackBytes                 = uint64_t(count) * sizeof(uint64_t);
                plan.encoder->profileHeap     = heap.Get();
                plan.encoder->profileReadback = readback.Get();
                return {};
            }

            FrameGpuProfileResult Read() const override
            {
                void             *data = nullptr;
                const D3D12_RANGE range{0, static_cast<SIZE_T>(readbackBytes)};
                const auto        status = readback->Map(0, &range, &data);
                if (FAILED(status) || !data)
                    return FrameError{FrameErrorCode::INVALID_STATE, "Timestamp readback mapping failed", D3D12Error(status)};
                const auto *timestamps   = static_cast<const uint64_t *>(data);
                const auto  duration     = [&](uint32_t first) { return double(timestamps[first + 1] - timestamps[first]) * 1000.0 / frequency; };
                auto        result       = profile;
                result.totalMilliseconds = duration(0);
                for (auto &interval : result.intervals)
                    interval.milliseconds = duration(2 + 2 * interval.pass);
                const D3D12_RANGE written{0, 0};
                readback->Unmap(0, &written);
                return result;
            }

        private:
            ComPtr<ID3D12QueryHeap> heap;
            ComPtr<ID3D12Resource>  readback;
            uint64_t                frequency = 0, readbackBytes = 0;
            FrameGpuProfile         profile;
        };

        struct InFlightCopyUpload {
            uint64_t                          fenceValue   = 0;
            uint64_t                          uploadSerial = 0;
            BufferPtr                         staging;
            std::unique_ptr<D3D12CommandPool> pool;
            std::vector<BufferPtr>            dstBuffers;
            std::vector<ImagePtr>             dstImages;
        };

        D3D12_RESOURCE_STATES TargetUploadedImageState(const BackendImageDesc &desc) noexcept
        {
            if (desc.usage.TestBit(ImageUsageFlagBit::SAMPLED))
                return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (desc.usage.TestBit(ImageUsageFlagBit::STORAGE))
                return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            return D3D12_RESOURCE_STATE_COMMON;
        }

        D3D12_RESOURCE_STATES GraphLayoutToD3D12State(ImageLayout layout) noexcept
        {
            switch (layout) {
            case ImageLayout::SHADER_READ_ONLY:
                return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            case ImageLayout::COLOR_ATTACHMENT: return D3D12_RESOURCE_STATE_RENDER_TARGET;
            case ImageLayout::DEPTH_STENCIL_ATTACHMENT: return D3D12_RESOURCE_STATE_DEPTH_WRITE;
            case ImageLayout::DEPTH_STENCIL_READ_ONLY: return D3D12_RESOURCE_STATE_DEPTH_READ;
            case ImageLayout::TRANSFER_SRC: return D3D12_RESOURCE_STATE_COPY_SOURCE;
            case ImageLayout::TRANSFER_DST: return D3D12_RESOURCE_STATE_COPY_DEST;
            default: return D3D12_RESOURCE_STATE_COMMON;
            }
        }
    } // namespace

    struct D3D12RenderBackend::EncodingSession : FrameEncodingBatch<D3D12CompiledFrame, CommandBuffer *, D3D12Profile> {
        uint32_t encodeWorkers = 1;
    };

    struct D3D12RenderBackend::State {
        struct Descriptors {
            ComPtr<ID3D12DescriptorHeap> heap;
            uint32_t                     base   = 0;
            uint32_t                     budget = 0;
            uint32_t                     cursor = 0;
        };
        struct CompileCheckpoint {
            uint64_t                scratch = 0;
            std::array<uint32_t, 4> descriptors{};
            size_t                  seenSamplerTables = 0;
        };
        struct SlotSamplerCache {
            std::unordered_map<D3D12SamplerTableKey, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12SamplerTableKeyHash> tables;
            std::vector<D3D12SamplerTableKey>                                                               order;
        };
        struct SlotWakeup {
            D3D12RenderBackend *owner      = nullptr;
            HANDLE              event      = nullptr;
            HANDLE              waitHandle = nullptr;
        };

        RenderBackendInit                                                                 initInfo;
        bool                                                                              unifiedHeaps = false;
        std::vector<std::array<Descriptors, 4>>                                           descriptors;
        std::vector<SlotSamplerCache>                                                     samplerCaches;
        std::vector<CompileCheckpoint>                                                    checkpoints;
        std::vector<D3D12QuerySlot>                                                       querySlots;
        std::deque<SlotWakeup>                                                            slotWakeups;
        uint64_t                                                                          timestampFrequency = 0;
        std::vector<std::vector<WorkerPartition<D3D12CommandPool, D3D12CommandBuffer *>>> partitions;
        std::vector<WorkerPartition<D3D12CommandPool, D3D12CommandBuffer *>>              coordinatorPartitions;
        WorkerThreadAffinity                                                              workerAffinity;
        std::vector<std::unique_ptr<EncodingSession>>                                     sessions;
        bool                                                                              gpuProfiling = false;

        // Async COPY queue upload fence + OS-native RegisterWaitForSingleObject wakeup.
        ComPtr<ID3D12Fence>             copyFence;
        HANDLE                          copyFenceEvent     = nullptr;
        HANDLE                          copyWaitHandle     = nullptr;
        std::atomic_uint64_t            copyFenceSubmitted{0};
        std::atomic_uint64_t            copyFenceWaited{0};
        uint64_t                        maxRetiredUploadSerial = 0;
        bool                            lastUploadUsedCopyQueue = false;
        std::atomic_bool                destroying{false};
        // Lock ordering: frameMutex -> trackedStateMutex -> uploadMutex.
        std::shared_ptr<std::mutex>     trackedStateMutex = std::make_shared<std::mutex>();
        std::mutex                      uploadMutex;
        std::vector<InFlightCopyUpload> inFlightUploads;

        void AdvanceCopyFenceWaited(uint64_t value) noexcept
        {
            uint64_t waited = copyFenceWaited.load(std::memory_order_acquire);
            while (waited < value && !copyFenceWaited.compare_exchange_weak(waited, value, std::memory_order_acq_rel, std::memory_order_acquire)) {
            }
        }

        static VOID CALLBACK OnSlotFenceSignaled(PVOID context, BOOLEAN /*timerOrWaitFired*/)
        {
            auto *wakeup  = static_cast<SlotWakeup *>(context);
            auto *backend = wakeup ? wakeup->owner : nullptr;
            if (!backend || backend->state->destroying.load(std::memory_order_acquire))
                return;
            backend->NotifyWakeup();
        }

        static VOID CALLBACK OnCopyFenceSignaled(PVOID context, BOOLEAN /*timerOrWaitFired*/)
        {
            auto *backend = static_cast<D3D12RenderBackend *>(context);
            if (!backend || backend->state->destroying.load(std::memory_order_acquire) || !backend->state->copyFence)
                return;
            const uint64_t completedVal = backend->state->copyFence->GetCompletedValue();
            if (completedVal == UINT64_MAX) {
                backend->ObserveFailure(FrameError{FrameErrorCode::DEVICE_LOST, "D3D12 copy fence reported device lost"});
                backend->NotifyWakeup();
                return;
            }
            const uint64_t maxSerial = backend->state->RetireCompletedUploads(completedVal);
            if (maxSerial > 0)
                backend->OnUploadSerialCompleted(maxSerial);
            else
                backend->NotifyWakeup();
        }

        uint64_t RetireCompletedUploads(uint64_t completedFenceVal)
        {
            std::vector<InFlightCopyUpload> retired;
            uint64_t                        maxSerial = 0;
            {
                std::lock_guard lock(uploadMutex);
                auto            it = inFlightUploads.begin();
                while (it != inFlightUploads.end()) {
                    if (it->fenceValue <= completedFenceVal) {
                        maxSerial = std::max(maxSerial, it->uploadSerial);
                        retired.push_back(std::move(*it));
                        it = inFlightUploads.erase(it);
                    } else {
                        ++it;
                    }
                }
                maxRetiredUploadSerial = std::max(maxRetiredUploadSerial, maxSerial);
            }
            retired.clear();
            return maxSerial;
        }

        bool Encode(D3D12Device &device, EncodingSession &batch, uint32_t batchIndex, uint32_t worker, bool serial = false)
        {
            if (batch.cancelled.load(std::memory_order_acquire))
                return true;
            const auto &slot      = batch.ticket.frame.slot;
            auto       &partition = serial ? coordinatorPartitions[slot.slot] : partitions[slot.slot][worker];
            auto        fail      = [&](GpuError error) {
                batch.errors[batchIndex] = FrameError{FrameErrorCode::ENCODE_FAILED, {}, error};
                return false;
            };
            if (partition.sessionId != batch.ticket.sessionId) {
                const auto reset = partition.pool->TryReset();
                if (!reset.Succeeded())
                    return fail(reset.error);
                partition.sessionId = batch.ticket.sessionId;
                partition.issued    = 0;
            }
            const auto &encoder = *batch.plan->encoder;
            const auto  ordinal = partition.issued;
            if (ordinal == partition.commands.size()) {
                auto allocation = partition.pool->AllocateChecked(encoder.requiresDepthResolve);
                if (const auto *error = std::get_if<GpuError>(&allocation))
                    return fail(*error);
                partition.commands.push_back(std::get<D3D12CommandBuffer *>(allocation));
            }
            ++partition.issued;
            auto      *command = partition.commands[ordinal];
            const auto begun   = command->BeginAfterPoolReset(encoder.requiresDepthResolve);
            if (FAILED(begun))
                return fail(D3D12Error(begun));
            std::optional<FrameError> customError;
            if (serial)
                customError = encoder.EncodeCoordinatorBatch(device.GetFunctions(), *command, command->GetNativeHandle(),
                                                             command->GetNativeHandle1(), encoder.batches[batchIndex]);
            else
                encoder.EncodeParallelBatch(device.GetFunctions(), command->GetNativeHandle(), command->GetNativeHandle1(),
                                            encoder.batches[batchIndex]);
            const auto ended = command->EndChecked();
            if (customError && (SUCCEEDED(ended) || customError->code == FrameErrorCode::DEVICE_LOST ||
                                customError->cause.code == GpuErrorCode::DEVICE_LOST)) {
                batch.errors[batchIndex] = std::move(*customError);
                return false;
            }
            if (FAILED(ended))
                return fail(D3D12Error(ended));
            batch.fragments[batchIndex] = command;
            return true;
        }
    };

    D3D12RenderBackend::D3D12RenderBackend(D3D12Device &dev)
        : RhiRenderBackendBase(dev), state(std::make_unique<State>()), device(dev)
    {
    }

    D3D12RenderBackend::~D3D12RenderBackend()
    {
        state->destroying.store(true, std::memory_order_release);

        // Drain all borrowed parallel encoding batches before releasing command pools.
        for (auto &sess : state->sessions) {
            if (sess) {
                sess->cancelled.store(true, std::memory_order_release);
                while (!sess->done.load(std::memory_order_acquire))
                    std::this_thread::yield();
                sess.reset();
            }
        }
        state->sessions.clear();

        // Unregister all Win32 wait callbacks before draining queues and shutting down base state.
        if (state->copyWaitHandle) {
            UnregisterWaitEx(state->copyWaitHandle, INVALID_HANDLE_VALUE);
            state->copyWaitHandle = nullptr;
        }
        for (auto &w : state->slotWakeups) {
            if (w.waitHandle) {
                UnregisterWaitEx(w.waitHandle, INVALID_HANDLE_VALUE);
                w.waitHandle = nullptr;
            }
        }

        OnWaitIdle();
        ShutdownBase();

        if (state->copyFenceEvent) {
            CloseHandle(state->copyFenceEvent);
            state->copyFenceEvent = nullptr;
        }
        for (auto &w : state->slotWakeups) {
            if (w.event) {
                CloseHandle(w.event);
                w.event = nullptr;
            }
        }
        state->slotWakeups.clear();
        {
            std::lock_guard lock(state->uploadMutex);
            state->inFlightUploads.clear();
        }
        state->copyFence.Reset();
        state->partitions.clear();
        state->coordinatorPartitions.clear();
        state->querySlots.clear();
        state->descriptors.clear();
    }

    bool D3D12RenderBackend::InitBackend(const RenderBackendInit &init)
    {
        state->initInfo     = init;
        state->gpuProfiling = init.gpuProfiling;
        if (init.samplerDescriptors > D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE ||
            init.resourceDescriptors > D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1)
            return false;

        // Populate AdapterInfo from DXGI_ADAPTER_DESC1.
        {
            const auto &desc = device.GetAdapterDesc();
            auto       &info = MutableAdapterInfo();
            info.vendorId    = desc.VendorId;
            info.deviceId    = desc.DeviceId;
            info.dedicatedVideoMemory = desc.DedicatedVideoMemory;
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
                info.type = AdapterType::SOFTWARE;
            else if (device.GetCapability().isUMA)
                info.type = AdapterType::INTEGRATED;
            else
                info.type = AdapterType::DISCRETE;
        }

        state->descriptors.resize(init.inflightFrames);
        state->samplerCaches.resize(init.inflightFrames);
        state->checkpoints.resize(init.inflightFrames);
        state->querySlots.resize(init.inflightFrames);
        state->partitions.resize(init.inflightFrames);
        state->coordinatorPartitions.resize(init.inflightFrames);
        state->sessions.resize(init.inflightFrames);

        // Configure unified shader-visible heaps when SM6.6+ D3D12BindlessTable is active.
        auto *bindless = device.GetBindlessTable();
        if (bindless && bindless->GetCapability() == BindlessCapability::INDEX_HEAP) {
            state->unifiedHeaps       = true;
            const uint32_t perSlotRes = bindless->TransientResourceCapacity() / init.inflightFrames;
            const uint32_t perSlotSmp = bindless->TransientSamplerCapacity() / init.inflightFrames;
            for (uint32_t i = 0; i < init.inflightFrames; ++i) {
                auto &resDesc  = state->descriptors[i][D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV];
                resDesc.heap   = bindless->GetResourceHeap();
                resDesc.base   = bindless->TransientResourceBase() + i * perSlotRes;
                resDesc.budget = std::min(init.resourceDescriptors, perSlotRes);
                resDesc.cursor = 0;

                auto &smpDesc  = state->descriptors[i][D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER];
                smpDesc.heap   = bindless->GetSamplerHeap();
                smpDesc.base   = bindless->TransientSamplerBase() + i * perSlotSmp;
                smpDesc.budget = std::min(init.samplerDescriptors, perSlotSmp);
                smpDesc.cursor = 0;

                state->descriptors[i][D3D12_DESCRIPTOR_HEAP_TYPE_RTV].budget = init.renderTargets;
                state->descriptors[i][D3D12_DESCRIPTOR_HEAP_TYPE_DSV].budget = init.renderTargets;
            }
        } else {
            for (uint32_t i = 0; i < init.inflightFrames; ++i) {
                state->descriptors[i][D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV].budget = init.resourceDescriptors;
                state->descriptors[i][D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER].budget     = init.samplerDescriptors;
                state->descriptors[i][D3D12_DESCRIPTOR_HEAP_TYPE_RTV].budget         = init.renderTargets;
                state->descriptors[i][D3D12_DESCRIPTOR_HEAP_TYPE_DSV].budget         = init.renderTargets;
            }
        }

        for (auto &partition : state->coordinatorPartitions) {
            partition.pool = std::make_unique<D3D12CommandPool>(device, D3D12_COMMAND_LIST_TYPE_DIRECT, true);
            if (!partition.pool->Init())
                return false;
        }

        // Register OS-native Win32 completion wait events for every graphics slot.
        state->slotWakeups.clear();
        for (uint32_t i = 0; i < init.inflightFrames; ++i) {
            auto &w = state->slotWakeups.emplace_back();
            w.owner = this;
            w.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!w.event || !RegisterWaitForSingleObject(&w.waitHandle, w.event, &State::OnSlotFenceSignaled, &w, INFINITE, WT_EXECUTEDEFAULT))
                return false;
        }

        // Create 64-bit COPY queue fence and RegisterWaitForSingleObject wakeup for async uploads.
        if (FAILED(device.GetNativeHandle()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state->copyFence))))
            return false;
        state->copyFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!state->copyFenceEvent ||
            !RegisterWaitForSingleObject(&state->copyWaitHandle, state->copyFenceEvent, &State::OnCopyFenceSignaled, this, INFINITE, WT_EXECUTEDEFAULT))
            return false;

        return true;
    }

    uint32_t D3D12RenderBackend::GetPlannedParallelWorkers() const noexcept
    {
        return std::min<uint32_t>(std::max<uint32_t>(1u, GetCapabilities().maxThreads), 8u);
    }

    uint32_t D3D12RenderBackend::GetMaxRecordings() const noexcept
    {
        return GetMaxRecordingsPerSlot();
    }

    bool D3D12RenderBackend::SetBackendGpuProfilingEnabled(bool enabled) noexcept
    {
        state->gpuProfiling = enabled;
        return true;
    }

    bool D3D12RenderBackend::IsBackendGpuProfilingEnabled() const noexcept
    {
        return state->gpuProfiling;
    }

    FrameOperationResult D3D12RenderBackend::ResetSlotResources(uint32_t slotIndex) noexcept
    {
        for (auto &partition : state->descriptors[slotIndex])
            partition.cursor = 0;
        if (slotIndex < state->samplerCaches.size()) {
            state->samplerCaches[slotIndex].tables.clear();
            state->samplerCaches[slotIndex].order.clear();
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, RhiRenderBackendBase::ScratchSlice> D3D12RenderBackend::AllocateCopyScratch(BackendFrameSlot slot, uint64_t size)
    {
        auto allocation = AllocateScratchBuffer(slot, size, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        if (auto *error = std::get_if<FrameError>(&allocation); error && error->code == FrameErrorCode::OUT_OF_MEMORY)
            error->message = "DX12 image copy scratch allocation failed (requested=" + std::to_string(size) +
                             ", used=" + std::to_string(GetScratchCursor(slot)) + ", budget=" + std::to_string(GetScratchBudgetBytes()) + ")";
        return allocation;
    }

    D3D12DescriptorAllocation
    D3D12RenderBackend::AllocateDescriptors(BackendFrameSlot slot, D3D12_DESCRIPTOR_HEAP_TYPE type, uint32_t count)
    {
        if (auto err = ValidateAllocationSlot(slot))
            return std::move(*err);
        if (slot.slot >= state->descriptors.size())
            return FrameError{FrameErrorCode::STALE_LEASE};
        if (type < D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || type >= D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES || !count)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT};

        auto      &partition = state->descriptors[slot.slot][type];
        const bool visible   = type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        if (count > partition.budget - partition.cursor)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 per-frame descriptor budget exhausted"};

        if (!partition.heap) {
            const D3D12_DESCRIPTOR_HEAP_DESC desc{type, std::max<uint32_t>(partition.budget, 1u),
                                                  visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            const auto status = device.GetFunctions().createDescriptorHeap(device.GetNativeHandle(), &desc, partition.heap.GetAddressOf());
            if (FAILED(status)) {
                FrameError error{FrameErrorCode::COMPILE_FAILED, {}, D3D12Error(status)};
                ObserveFailure(error);
                return error;
            }
        }
        D3D12FrameDescriptors result;
        result.heap       = partition.heap;
        const auto index  = uint64_t{partition.base} + partition.cursor;
        const auto offset = index * device.GetNativeHandle()->GetDescriptorHandleIncrementSize(type);
        result.cpu        = partition.heap->GetCPUDescriptorHandleForHeapStart();
        result.cpu.ptr += static_cast<SIZE_T>(offset);
        if (visible) {
            result.gpu = partition.heap->GetGPUDescriptorHandleForHeapStart();
            result.gpu.ptr += offset;
        }
        partition.cursor += count;
        return result;
    }

    std::variant<FrameError, D3D12SamplerTableAllocation>
    D3D12RenderBackend::AcquireSamplerTable(BackendFrameSlot slot, std::span<const D3D12_SAMPLER_DESC> descs)
    {
        if (auto err = ValidateAllocationSlot(slot))
            return std::move(*err);
        if (slot.slot >= state->descriptors.size())
            return FrameError{FrameErrorCode::STALE_LEASE};
        if (descs.empty())
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Empty DX12 sampler table"};

        if (state->unifiedHeaps && device.GetBindlessTable()) {
            auto                &partition = state->descriptors[slot.slot][D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER];
            auto                &slotCache = state->samplerCaches[slot.slot];
            D3D12SamplerTableKey key       = D3D12SamplerTableKey::FromDescs(descs);
            if (const auto it = slotCache.tables.find(key); it != slotCache.tables.end())
                return D3D12SamplerTableAllocation{partition.heap, it->second};
            if (descs.size() > partition.budget - partition.cursor)
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Per-slot sampler descriptor budget exhausted"};
            auto acquired = device.GetBindlessTable()->AcquireSamplerTable(descs);
            if (auto *err = std::get_if<FrameError>(&acquired))
                return std::move(*err);
            auto &span = std::get<D3D12SamplerTableSpan>(acquired);
            slotCache.tables.emplace(key, span.gpu);
            slotCache.order.push_back(std::move(key));
            partition.cursor += span.slotCount;
            return D3D12SamplerTableAllocation{std::move(span.heap), span.gpu};
        }

        // Non-SM6.6 fallback: allocate from per-slot sampler heap.
        auto alloc = AllocateDescriptors(slot, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, static_cast<uint32_t>(descs.size()));
        if (auto *err = std::get_if<FrameError>(&alloc))
            return std::move(*err);
        auto          &range = std::get<D3D12FrameDescriptors>(alloc);
        const UINT     inc   = device.GetNativeHandle()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        auto           cpu   = range.cpu;
        for (const auto &d : descs) {
            device.GetNativeHandle()->CreateSampler(&d, cpu);
            cpu.ptr += inc;
        }
        return D3D12SamplerTableAllocation{std::move(range.heap), range.gpu};
    }

    void D3D12RenderBackend::BeginCompileTransaction(BackendFrameSlot slot) noexcept
    {
        if (slot.slot < state->checkpoints.size()) {
            auto &cp   = state->checkpoints[slot.slot];
            cp.scratch = GetScratchCursor(slot);
            for (uint32_t i = 0; i < cp.descriptors.size(); ++i)
                cp.descriptors[i] = state->descriptors[slot.slot][i].cursor;
            cp.seenSamplerTables = state->samplerCaches[slot.slot].order.size();
        }
    }

    std::optional<FrameError> D3D12RenderBackend::RollbackCompileTransaction(BackendFrameSlot slot) noexcept
    {
        if (slot.slot < state->checkpoints.size()) {
            const auto &cp = state->checkpoints[slot.slot];
            RestoreScratchCursor(slot, cp.scratch);
            for (uint32_t i = 0; i < cp.descriptors.size(); ++i)
                state->descriptors[slot.slot][i].cursor = cp.descriptors[i];
            auto &slotCache = state->samplerCaches[slot.slot];
            while (slotCache.order.size() > cp.seenSamplerTables) {
                slotCache.tables.erase(slotCache.order.back());
                slotCache.order.pop_back();
            }
        }
        return std::nullopt;
    }

    BackendCompileResult D3D12RenderBackend::CompileGraph(BackendFrameSlot                        slot,
                                                          std::shared_ptr<const FrozenFrameGraph> graph,
                                                          const ResolvedFrameGraphHandles        &resolved)
    {
        D3D12FrameCompiler compiler(device, *this, slot, resolved);
        auto               result = compiler.Compile(std::move(graph));
        if (auto *error = std::get_if<FrameError>(&result))
            return std::move(*error);
        if (std::holds_alternative<FrameNoWork>(result))
            return FrameNoWork{};
        auto  plan = std::move(std::get<std::unique_ptr<D3D12CompiledFrame>>(result));
        auto *raw  = plan.get();
        return BackendCompilePlan{std::move(plan), raw->graph.get(), &raw->resources, raw->finalImageContents, &raw->reservation};
    }

    FrameRecordResult D3D12RenderBackend::Finish(EncodingSession &batch, uint32_t encodeWorkers)
    {
        FrameRecordingInputs inputs;
        {
            const auto poolStats = device.GetTransientPool().GetStats();
            const auto gfxPso    = device.GetFramePipelineCache().GetStats();
            const auto cmpPso    = device.GetFrameComputePipelineCache().GetStats();
            const auto slotIdx   = batch.plan->reservation.identity.slot.slot;
            PopulateCommonFrameGraphTelemetry(*batch.plan->graph, batch.plan->livePasses, batch.plan->resources, poolStats, inputs.telemetry);
            uint32_t barriers = 0;
            for (const auto &task : batch.plan->encoder->tasks)
                barriers += static_cast<uint32_t>(task.beforeAliasing.size() + task.before.size() + task.after.size() + task.initializeImages.size());
            uint32_t parallelBatches = 0;
            for (const auto &b : batch.plan->encoder->batches)
                if (!b.coordinatorOnly)
                    ++parallelBatches;
            inputs.telemetry.barriers                = barriers;
            inputs.telemetry.encodeWorkers           = std::max(1u, encodeWorkers);
            inputs.telemetry.encodeTasks             = static_cast<uint32_t>(batch.plan->encoder->tasks.size());
            inputs.telemetry.encodeBatches           = static_cast<uint32_t>(batch.plan->encoder->batches.size());
            inputs.telemetry.encodeSerialFallback    = inputs.telemetry.encodeWorkers > 1u && parallelBatches <= 1u;
            inputs.telemetry.psoHits                 = gfxPso.hits + cmpPso.hits;
            inputs.telemetry.psoMisses               = gfxPso.misses + cmpPso.misses;
            inputs.telemetry.resourceDescriptorsUsed = state->descriptors[slotIdx][D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV].cursor;
            inputs.telemetry.elidedStoreOps          = batch.plan->elidedStoreOps;
            inputs.telemetry.samplerDescriptorsUsed  = state->descriptors[slotIdx][D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER].cursor;
        }
        auto payload           = std::make_shared<FrameGpuPayload<D3D12FrameEncoder>>(std::move(batch.plan->resources), std::move(batch.plan->encoder));
        inputs.profile         = std::move(batch.profile);
        inputs.commands        = std::move(batch.fragments);
        inputs.onAccepted      = [payload, graph = batch.plan->graph, dev = &device, trackedStateMutex = state->trackedStateMutex]() {
            payload->resources.CommitNativeStates();
            if (!graph)
                return;
            std::lock_guard stateLock(*trackedStateMutex);
            const auto     &gImages = graph->GetData().images;
            for (size_t i = 0; i < gImages.size() && i < payload->resources.images.size(); ++i) {
                if (gImages[i].transient)
                    continue;
                Image *raw = payload->resources.images[i].Get();
                if (!raw || raw->GetDevice() != dev)
                    continue;
                auto          *d3dImg = static_cast<D3D12Image *>(raw);
                const uint32_t mips   = std::max(1u, gImages[i].descriptor.mipLevels);
                const uint32_t layers = std::max(1u, gImages[i].descriptor.arrayLayers);
                for (uint32_t layer = 0; layer < layers; ++layer) {
                    for (uint32_t mip = 0; mip < mips; ++mip) {
                        const uint32_t sub = layer * mips + mip;
                        d3dImg->SetTrackedState(sub, GraphLayoutToD3D12State(gImages[i].final.At(sub)));
                    }
                }
            }
        };
        inputs.onIndeterminate = [payload]() { payload->resources.InvalidateNativeStates(); };
        inputs.payload         = std::move(payload);
        inputs.receipt         = {std::move(batch.plan->graph), std::move(batch.plan->livePasses)};
        return FinishPlanRecording(batch.plan->reservation, std::move(inputs));
    }

    FrameDispatchResult D3D12RenderBackend::DispatchBackendEncode(std::unique_ptr<BackendCompiledFrame> &compiled, ThreadPool *framePool) noexcept
    {
        if (!MatchesIssuedPlan(compiled))
            return FrameError{FrameErrorCode::WRONG_CONTEXT, "Compiled frame does not match active slot"};
        auto *plan    = static_cast<D3D12CompiledFrame *>(compiled.get());
        auto  started = BeginEncoding(plan->reservation);
        if (std::holds_alternative<FrameError>(started))
            return started;
        auto batch             = std::make_unique<EncodingSession>();
        batch->ticket          = std::get<EncodingTicket>(started);
        const uint32_t slotIdx = batch->ticket.frame.slot.slot;
        batch->plan.reset(static_cast<D3D12CompiledFrame *>(compiled.release()));
        ClearIssuedPlan(slotIdx);
        const auto ticket = batch->ticket;

        if (state->gpuProfiling) {
            batch->profile = std::make_shared<D3D12Profile>();
            if (auto error = batch->profile->Init(device, state->querySlots[slotIdx], state->timestampFrequency, *batch->plan)) {
                PublishEncoding(ticket, *error);
                return ticket;
            }
        }
        const auto &batches     = batch->plan->encoder->batches;
        uint32_t    parallelCnt = 0;
        for (const auto &b : batches)
            if (!b.coordinatorOnly)
                ++parallelCnt;
        const bool serial = !framePool || framePool->GetThreadCount() <= 1 || plan->coordinatorOnly || parallelCnt <= 1;
        if (batches.size() > GetMaxRecordingsPerSlot()) {
            PublishEncoding(ticket, FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 encode task/recording budget exceeded"});
            return ticket;
        }
        if (serial) {
            batch->encodeWorkers = 1;
            batch->fragments.resize(batches.size());
            batch->errors.resize(batches.size());
            for (uint32_t i = 0; i < batches.size(); ++i) {
                if (!state->Encode(device, *batch, i, 0, true)) {
                    PublishEncoding(ticket, std::move(*batch->errors[i]));
                    return ticket;
                }
            }
            PublishEncoding(ticket, Finish(*batch, 1));
            return ticket;
        }

        const uint32_t poolThreads = framePool->GetThreadCount();
        const uint32_t workerJobs  = std::min<uint32_t>(static_cast<uint32_t>(batches.size()), poolThreads);
        auto          &slotParts   = state->partitions[slotIdx];
        while (slotParts.size() < poolThreads) {
            WorkerPartition<D3D12CommandPool, D3D12CommandBuffer *> part;
            part.pool = std::make_unique<D3D12CommandPool>(device, D3D12_COMMAND_LIST_TYPE_DIRECT, true);
            if (!part.pool->Init()) {
                PublishEncoding(ticket, FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to initialize DX12 worker command pool"});
                return ticket;
            }
            slotParts.push_back(std::move(part));
        }

        batch->encodeWorkers = workerJobs;
        batch->fragments.resize(batches.size());
        batch->errors.resize(batches.size());
        for (uint32_t i = 0; i < batches.size(); ++i) {
            if (batches[i].coordinatorOnly) {
                if (!state->Encode(device, *batch, i, 0, true)) {
                    PublishEncoding(ticket, std::move(*batch->errors[i]));
                    return ticket;
                }
            }
        }
        state->workerAffinity.Prepare(framePool, poolThreads);
        if (auto error = DispatchParallelBatch(*framePool, GetMaxRecordingsPerSlot(), batch, batches.size(), [this]() { NotifyWakeup(); },
                                               "DX12 encode task/recording budget exceeded", "DX12 dispatcher rejected the batch",
                                               [this](EncodingSession &session, uint32_t batchIndex, uint32_t worker) {
                                                   if (session.plan->encoder->batches[batchIndex].coordinatorOnly)
                                                       return true;
                                                   return state->Encode(device, session, batchIndex, worker, false);
                                               },
                                               &state->workerAffinity)) {
            PublishEncoding(ticket, std::move(*error));
            return ticket;
        }
        state->sessions[slotIdx] = std::move(batch);
        return ticket;
    }

    FrameCollectResult D3D12RenderBackend::PollBackendEncode(const EncodingTicket &ticket) noexcept
    {
        const uint32_t slotIdx = ticket.frame.slot.slot;
        if (slotIdx < state->sessions.size()) {
            if (PollParallelBatch(
                    state->sessions[slotIdx], ticket,
                    [this](EncodingSession &session) { return Finish(session, session.encodeWorkers); },
                    [this](const EncodingTicket &t, FrameRecordResult r) { PublishEncoding(t, std::move(r)); },
                    [this](const EncodingTicket &t) { PublishCancelledEncoding(t); }))
                return FramePending{};
        }
        return TryCollectPublishedEncode(ticket);
    }

    FrameOperationResult D3D12RenderBackend::CancelBackendEncode(const EncodingTicket &ticket) noexcept
    {
        if (auto valid = ValidateCancelTicket(ticket); std::holds_alternative<FrameError>(valid))
            return valid;
        const uint32_t slotIdx = ticket.frame.slot.slot;
        if (slotIdx < state->sessions.size() && state->sessions[slotIdx] && state->sessions[slotIdx]->ticket == ticket) {
            state->sessions[slotIdx]->cancelled.store(true, std::memory_order_release);
            return FrameOperationComplete{};
        }
        return CancelPublishedEncode(ticket);
    }

    FrameOperationResult D3D12RenderBackend::SubmitNativeUploadBatch(const ResolvedUploadBatch &batch, uint64_t uploadSerial) noexcept
    {
        D3D12Queue *copyQueue    = device.GetQueue(QueueType::TRANSFER);
        D3D12Queue *graphicsQ    = device.GetQueue(QueueType::GRAPHICS);
        // Buffers stream on COPY queue; images use DIRECT queue for explicit SHADER_RESOURCE barriers.
        const bool  useCopyQueue = (batch.images.empty() && batch.queue == QueueClass::TRANSFER && copyQueue != nullptr);
        D3D12Queue *targetQueue  = useCopyQueue ? copyQueue : graphicsQ;
        const auto  listType     = useCopyQueue ? D3D12_COMMAND_LIST_TYPE_COPY : D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (!targetQueue || !state->copyFence)
            return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 upload queue unavailable"};

        uint64_t totalStagingBytes = 0;
        for (const auto &b : batch.buffers) {
            const uint64_t aligned = AlignUpU64(totalStagingBytes, 16u);
            if (aligned == UINT64_MAX || b.data.size() > UINT64_MAX - aligned)
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 upload staging size overflow"};
            totalStagingBytes = aligned + b.data.size();
        }
        for (const auto &img : batch.images) {
            const auto &fmt = GetImageFormatInfo(img.desc.format);
            if (!fmt.blockSize || !img.imageExtent.width || !img.imageExtent.height || !img.imageExtent.depth)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid DX12 image upload format or extent"};
            const uint32_t bw         = std::max(1u, fmt.blockWidth);
            const uint32_t bh         = std::max(1u, fmt.blockHeight);
            const uint64_t tightRow   = ((uint64_t(img.imageExtent.width) + bw - 1u) / bw) * fmt.blockSize;
            const uint64_t aligned    = AlignUpU64(tightRow, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
            const uint64_t rows       = (uint64_t(img.imageExtent.height) + bh - 1u) / bh;
            const uint64_t totalRows  = rows * img.imageExtent.depth;
            if (tightRow > 0u && totalRows > UINT64_MAX / tightRow)
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 upload staging size overflow"};
            const uint64_t tightBytes = tightRow * totalRows;
            const uint64_t srcPitch   = img.rowPitch ? uint64_t(img.rowPitch) : tightRow;
            if (totalRows > 1u && srcPitch > (UINT64_MAX - tightRow) / (totalRows - 1u))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "DX12 image upload strided size overflows"};
            const uint64_t needed = totalRows > 0u ? ((totalRows - 1u) * srcPitch + tightRow) : 0u;
            if ((img.rowPitch != 0u && img.rowPitch < tightRow) || img.data.size() < tightBytes || img.data.size() < needed)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "DX12 image upload payload is smaller than required image extent"};
            if (aligned == UINT64_MAX || (aligned > 0u && totalRows > UINT64_MAX / aligned))
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 upload staging size overflow"};
            const uint64_t sliceBytes = aligned * totalRows;
            const uint64_t base       = AlignUpU64(totalStagingBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            if (base == UINT64_MAX || sliceBytes > UINT64_MAX - base)
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 upload staging size overflow"};
            totalStagingBytes = base + sliceBytes;
        }
        if (totalStagingBytes == 0u) {
            if (!batch.images.empty())
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "DX12 image upload requires nonzero staging size"};
            OnUploadSerialCompleted(uploadSerial);
            return FrameOperationComplete{};
        }

        Buffer::Descriptor stDesc{};
        stDesc.size   = totalStagingBytes;
        stDesc.usage  = BufferUsageFlagBit::TRANSFER_SRC;
        stDesc.memory = MemoryType::CPU_TO_GPU;
        BufferPtr staging(device.CreateBuffer(stDesc));
        if (!staging)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to create DX12 COPY upload staging buffer"};
        uint8_t *mapped = staging->Map();
        if (!mapped)
            return FrameError{FrameErrorCode::INVALID_STATE, "Failed to map DX12 COPY upload staging buffer"};

        std::vector<uint64_t> bufOffsets(batch.buffers.size(), 0);
        std::vector<uint64_t> imgOffsets(batch.images.size(), 0);
        std::vector<uint32_t> imgRowPitches(batch.images.size(), 0);
        uint64_t              cursor = 0;
        for (size_t i = 0; i < batch.buffers.size(); ++i) {
            cursor        = AlignUpU64(cursor, 16u);
            bufOffsets[i] = cursor;
            if (!batch.buffers[i].data.empty())
                std::memcpy(mapped + cursor, batch.buffers[i].data.data(), batch.buffers[i].data.size());
            cursor += batch.buffers[i].data.size();
        }
        for (size_t i = 0; i < batch.images.size(); ++i) {
            const auto    &img      = batch.images[i];
            const auto    &fmt      = GetImageFormatInfo(img.desc.format);
            const uint32_t bw       = std::max(1u, fmt.blockWidth);
            const uint32_t bh       = std::max(1u, fmt.blockHeight);
            const uint64_t tightRow = ((img.imageExtent.width + bw - 1) / bw) * fmt.blockSize;
            const uint64_t aligned  = AlignUpU64(tightRow, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
            const uint64_t rows     = (img.imageExtent.height + bh - 1) / bh;
            const uint64_t srcPitch = img.rowPitch ? img.rowPitch : tightRow;
            cursor                  = AlignUpU64(cursor, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            imgOffsets[i]           = cursor;
            imgRowPitches[i]        = static_cast<uint32_t>(aligned);
            for (uint32_t z = 0; z < img.imageExtent.depth; ++z) {
                for (uint64_t r = 0; r < rows; ++r) {
                    const uint64_t srcOff = (z * rows + r) * srcPitch;
                    const uint64_t dstOff = cursor + (z * rows + r) * aligned;
                    if (srcOff < img.data.size()) {
                        const uint64_t copyLen = std::min<uint64_t>(tightRow, img.data.size() - srcOff);
                        std::memcpy(mapped + dstOff, img.data.data() + srcOff, static_cast<size_t>(copyLen));
                    }
                }
            }
            cursor += aligned * rows * img.imageExtent.depth;
        }
        if (staging)
            staging->UnMap();

        auto pool = std::make_unique<D3D12CommandPool>(device, listType, true);
        if (!pool->Init())
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to create DX12 COPY upload command pool"};
        auto alloc = pool->AllocateChecked(false);
        if (const auto *err = std::get_if<GpuError>(&alloc))
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to allocate DX12 COPY upload command list", *err};
        auto      *cmdBuf = std::get<D3D12CommandBuffer *>(alloc);
        const auto begun  = cmdBuf->BeginAfterPoolReset(false);
        if (FAILED(begun))
            return FrameError{FrameErrorCode::ENCODE_FAILED, "Failed to begin DX12 COPY upload command list", D3D12Error(begun)};

        ID3D12GraphicsCommandList *list      = cmdBuf->GetNativeHandle();
        ID3D12Resource            *stagingRes = staging ? static_cast<D3D12Buffer *>(staging.Get())->GetNativeHandle() : nullptr;

        struct ImageStateUpdate {
            D3D12Image           *image       = nullptr;
            uint32_t              subresource = 0;
            D3D12_RESOURCE_STATES afterState  = D3D12_RESOURCE_STATE_COMMON;
        };
        std::vector<ImageStateUpdate>       imageUpdates;
        std::vector<D3D12_RESOURCE_BARRIER> preBarriers;
        std::vector<D3D12_RESOURCE_BARRIER> postBarriers;
        // Serialize image tracked-state read, barrier recording, submission, and commit against Finish::onAccepted.
        std::unique_lock<std::mutex> stateLock(*state->trackedStateMutex, std::defer_lock);
        if (!useCopyQueue && !batch.images.empty()) {
            stateLock.lock();
            imageUpdates.reserve(batch.images.size());
            preBarriers.reserve(batch.images.size());
            postBarriers.reserve(batch.images.size());
            for (const auto &img : batch.images) {
                if (!img.image || img.image->GetDevice() != &device)
                    continue;
                auto          *d3dImg = static_cast<D3D12Image *>(img.image.Get());
                const uint32_t sub    = img.mipLevel + img.arrayLayer * img.desc.mipLevels;
                const bool     seen   = std::any_of(imageUpdates.begin(), imageUpdates.end(),
                                                    [&](const ImageStateUpdate &u) { return u.image == d3dImg && u.subresource == sub; });
                if (seen)
                    continue;
                const D3D12_RESOURCE_STATES beforeState = d3dImg->GetTrackedState(sub);
                const D3D12_RESOURCE_STATES afterState  = TargetUploadedImageState(img.desc);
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
            if (!preBarriers.empty())
                list->ResourceBarrier(static_cast<UINT>(preBarriers.size()), preBarriers.data());
        }

        for (size_t i = 0; i < batch.buffers.size(); ++i) {
            if (batch.buffers[i].data.empty())
                continue;
            auto *dst = static_cast<D3D12Buffer *>(batch.buffers[i].buffer.Get())->GetNativeHandle();
            list->CopyBufferRegion(dst, batch.buffers[i].dstOffset, stagingRes, bufOffsets[i], batch.buffers[i].data.size());
        }
        for (size_t i = 0; i < batch.images.size(); ++i) {
            const auto *d3dImg = static_cast<const D3D12Image *>(batch.images[i].image.Get());
            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.pResource        = d3dImg->GetNativeHandle();
            dstLoc.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dstLoc.SubresourceIndex = batch.images[i].mipLevel + batch.images[i].arrayLayer * batch.images[i].desc.mipLevels;

            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.pResource                          = stagingRes;
            srcLoc.Type                               = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcLoc.PlacedFootprint.Offset             = imgOffsets[i];
            srcLoc.PlacedFootprint.Footprint.Format   = d3dImg->GetDxgiFormat();
            srcLoc.PlacedFootprint.Footprint.Width    = batch.images[i].imageExtent.width;
            srcLoc.PlacedFootprint.Footprint.Height   = batch.images[i].imageExtent.height;
            srcLoc.PlacedFootprint.Footprint.Depth    = batch.images[i].imageExtent.depth;
            srcLoc.PlacedFootprint.Footprint.RowPitch = imgRowPitches[i];

            list->CopyTextureRegion(&dstLoc, static_cast<UINT>(batch.images[i].imageOffset.x), static_cast<UINT>(batch.images[i].imageOffset.y),
                                    static_cast<UINT>(batch.images[i].imageOffset.z), &srcLoc, nullptr);
        }
        if (!postBarriers.empty())
            list->ResourceBarrier(static_cast<UINT>(postBarriers.size()), postBarriers.data());

        const auto ended = cmdBuf->EndChecked();
        if (FAILED(ended))
            return FrameError{FrameErrorCode::ENCODE_FAILED, "Failed to close DX12 COPY upload command list", D3D12Error(ended)};

        std::lock_guard uploadLock(state->uploadMutex);
        const uint64_t  prevSubmitted = state->copyFenceSubmitted.load(std::memory_order_acquire);
        const uint64_t  completedNow  = state->copyFence->GetCompletedValue();
        if (prevSubmitted > 0 && state->lastUploadUsedCopyQueue != useCopyQueue &&
            (completedNow == UINT64_MAX || completedNow < prevSubmitted)) {
            (void)targetQueue->GetNativeHandle()->Wait(state->copyFence.Get(), prevSubmitted);
            if (!useCopyQueue)
                state->AdvanceCopyFenceWaited(prevSubmitted);
        }
        ID3D12CommandList *rawLists[] = {list};
        targetQueue->GetNativeHandle()->ExecuteCommandLists(1, rawLists);
        for (const auto &upd : imageUpdates)
            upd.image->SetTrackedState(upd.subresource, upd.afterState);
        const uint64_t nextFenceVal = prevSubmitted + 1;
        const HRESULT  sigHr        = device.GetFunctions().signal(targetQueue->GetNativeHandle(), state->copyFence.Get(), nextFenceVal);

        InFlightCopyUpload rec{};
        rec.staging = std::move(staging);
        rec.pool    = std::move(pool);
        for (const auto &b : batch.buffers)
            rec.dstBuffers.push_back(b.buffer);
        for (const auto &img : batch.images)
            rec.dstImages.push_back(img.image);

        if (FAILED(sigHr)) {
            // Keep submitted staging/pool alive until teardown WaitIdle because ExecuteCommandLists already ran.
            rec.fenceValue   = UINT64_MAX;
            rec.uploadSerial = 0;
            state->inFlightUploads.push_back(std::move(rec));
            return FrameError{sigHr == DXGI_ERROR_DEVICE_REMOVED || sigHr == DXGI_ERROR_DEVICE_RESET ? FrameErrorCode::DEVICE_LOST
                                                                                                      : FrameErrorCode::SUBMIT_REJECTED,
                              "DX12 COPY queue fence signal failed", D3D12Error(sigHr)};
        }

        state->lastUploadUsedCopyQueue = useCopyQueue;
        state->copyFenceSubmitted.store(nextFenceVal, std::memory_order_release);
        rec.fenceValue   = nextFenceVal;
        rec.uploadSerial = uploadSerial;
        state->inFlightUploads.push_back(std::move(rec));

        // Arm Win32 RegisterWaitForSingleObject completion callback without polling.
        (void)state->copyFence->SetEventOnCompletion(nextFenceVal, state->copyFenceEvent);
        return FrameOperationComplete{};
    }

    void D3D12RenderBackend::OnBeforeQueueSubmit(SubmitInfo                         &/*submission*/,
                                                 std::span<const SurfacePresentItem> /*presents*/,
                                                 std::span<SwapChain *const>         /*presentSwapChains*/,
                                                 std::span<const uint64_t>           /*presentSerials*/,
                                                 std::vector<CounterPtr<RefObject>> &/*extraPins*/,
                                                 std::vector<uint8_t>               &/*handledPresents*/) noexcept
    {
        const uint64_t submitted = state->copyFenceSubmitted.load(std::memory_order_acquire);
        const uint64_t waited    = state->copyFenceWaited.load(std::memory_order_acquire);
        if (submitted > waited && state->copyFence) {
            if (auto *graphics = device.GetQueue(QueueType::GRAPHICS)) {
                (void)graphics->GetNativeHandle()->Wait(state->copyFence.Get(), submitted);
                state->AdvanceCopyFenceWaited(submitted);
            }
        }
    }

    void D3D12RenderBackend::OnPostQueueSubmit(uint32_t slotIndex, uint64_t serial, Fence *slotFence) noexcept
    {
        (void)serial;
        if (slotIndex >= state->slotWakeups.size() || !slotFence || !state->slotWakeups[slotIndex].event || !GetWakeupCallback())
            return;
        auto *d3dFence = static_cast<D3D12Fence *>(slotFence);
        if (d3dFence->GetNativeHandle()) {
            (void)d3dFence->GetNativeHandle()->SetEventOnCompletion(d3dFence->GetPendingValue(), state->slotWakeups[slotIndex].event);
        }
    }

    void D3D12RenderBackend::OnWaitIdle() noexcept
    {
        if (auto *copyQ = device.GetQueue(QueueType::TRANSFER))
            copyQ->WaitIdle();
        if (auto *graphicsQ = device.GetQueue(QueueType::GRAPHICS))
            graphicsQ->WaitIdle();
        if (state->copyFence) {
            const uint64_t completedVal = state->copyFence->GetCompletedValue();
            if (completedVal != UINT64_MAX) {
                const uint64_t maxSerial = state->RetireCompletedUploads(completedVal);
                uint64_t       knownMax  = maxSerial;
                {
                    std::lock_guard lock(state->uploadMutex);
                    knownMax = std::max(knownMax, state->maxRetiredUploadSerial);
                }
                if (knownMax > 0)
                    OnUploadSerialCompleted(knownMax);
            }
        }
    }

} // namespace sky::aurora
