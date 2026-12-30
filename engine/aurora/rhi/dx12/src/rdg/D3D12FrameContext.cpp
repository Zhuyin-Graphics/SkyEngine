#include "D3D12FrameContext.h"

#include "D3D12BindlessTable.h"
#include "D3D12FrameCompiler.h"
#include "D3D12GraphInternal.h"
#include <D3D12Buffer.h>
#include <D3D12CommandPool.h>
#include <D3D12Conversion.h>
#include <D3D12Device.h>
#include <D3D12Image.h>
#include <D3D12Queue.h>
#include <D3D12Semaphore.h>
#include <common/BackendValidationUtils.h>
#include <common/FrameEncodingDispatcher.h>
#include <common/TimelineRingAllocator.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace sky::aurora {
    namespace {
        constexpr uint64_t kDefaultScratchBudgetBytes = 16ull * 1024ull * 1024ull;

        struct D3D12QuerySlot {
            ComPtr<ID3D12QueryHeap> heap;
            ComPtr<ID3D12Resource>  readback;
            uint32_t                capacity = 0;
        };

        class D3D12Profile final : public FrameGpuProfileReader {
        public:
            std::optional<FrameError> Init(D3D12Device       &device,
                                           D3D12QuerySlot    &slot,
                                           uint64_t          &cachedFrequency,
                                           D3D12CompiledFrame &plan,
                                           uint32_t          &nativeObjectsCreatedOut)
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
                const UINT count = 2u + 2u * static_cast<UINT>(passes.size());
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
                    nativeObjectsCreatedOut += 2u;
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

        // Timeline-reclaimed linear descriptor ring for Region 3 unified slices and fallback heaps.
        struct DescriptorRing {
            ComPtr<ID3D12DescriptorHeap> heap;
            uint32_t                     baseOffset       = 0;
            TimelineRingAllocator        allocator;
            uint64_t                     lastCommitTicket = 0;

            uint32_t Capacity() const noexcept
            {
                return static_cast<uint32_t>(allocator.Capacity());
            }

            void Init(uint32_t capacity) noexcept
            {
                allocator.Init(capacity);
                lastCommitTicket = 0u;
            }

            void Reset() noexcept
            {
                allocator.Reset();
                lastCommitTicket = 0u;
            }

            void Reclaim(uint64_t completedValue) noexcept
            {
                allocator.Reclaim(completedValue);
                if (allocator.Empty()) {
                    lastCommitTicket = 0u;
                }
            }
        };

        struct CpuDescriptorPartition {
            ComPtr<ID3D12DescriptorHeap> heap;
            uint32_t                     budget = 0;
            uint32_t                     cursor = 0;
        };

        struct SlotSamplerCache {
            std::unordered_map<D3D12SamplerTableKey, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12SamplerTableKeyHash> tables;
            std::vector<D3D12SamplerTableKey>                                                               order;

            void Clear() noexcept
            {
                tables.clear();
                order.clear();
            }
        };

        struct D3D12LaneSet {
            uint64_t                                                          poolGeneration = 0;
            uint32_t                                                          workerCount    = 0;
            // lanes[0..workerCount-1] = workers; lanes[workerCount] = coordinator/owner lane.
            std::vector<ParallelLane<D3D12CommandPool, D3D12CommandBuffer *>> lanes;
            uint64_t                                                          retireTimelineValue = 0;
        };

        // Context-owned freelist returning D3D12FrameEncoder instances after GPU completion.
        struct D3D12EncoderPool {
            std::mutex                                      mutex;
            std::vector<std::unique_ptr<D3D12FrameEncoder>> freeList;

            std::unique_ptr<D3D12FrameEncoder> Acquire()
            {
                std::lock_guard lock(mutex);
                if (!freeList.empty()) {
                    auto enc = std::move(freeList.back());
                    freeList.pop_back();
                    enc->Reset();
                    return enc;
                }
                return std::make_unique<D3D12FrameEncoder>();
            }

            void Release(std::unique_ptr<D3D12FrameEncoder> enc) noexcept
            {
                if (!enc)
                    return;
                enc->Reset();
                std::lock_guard lock(mutex);
                if (freeList.size() < 16u)
                    freeList.push_back(std::move(enc));
            }
        };

        struct D3D12TrackedImageFinalState {
            uint32_t              imageIndex  = 0;
            uint32_t              subresource = 0;
            D3D12_RESOURCE_STATES state       = D3D12_RESOURCE_STATE_COMMON;
        };

        struct D3D12RecycledGpuPayload {
            FrameResourceBindings                    resources;
            std::unique_ptr<D3D12FrameEncoder>       encoder;
            std::shared_ptr<D3D12EncoderPool>        encoderPool;
            std::shared_ptr<D3D12LaneSet>            laneSet;
            std::vector<D3D12TrackedImageFinalState> trackedImageStates;

            D3D12RecycledGpuPayload(FrameResourceBindings                    res,
                                    std::unique_ptr<D3D12FrameEncoder>       enc,
                                    std::shared_ptr<D3D12EncoderPool>        pool,
                                    std::shared_ptr<D3D12LaneSet>            lanes,
                                    std::vector<D3D12TrackedImageFinalState> imageStates) noexcept
                : resources(std::move(res))
                , encoder(std::move(enc))
                , encoderPool(std::move(pool))
                , laneSet(std::move(lanes))
                , trackedImageStates(std::move(imageStates))
            {
            }

            ~D3D12RecycledGpuPayload()
            {
                if (encoderPool && encoder)
                    encoderPool->Release(std::move(encoder));
            }
        };

        struct UnifiedTransientSamplerSpan {
            uint32_t baseIndex     = 0;
            uint32_t count         = 0;
            uint64_t timelineValue = 0;
            uint64_t allocId       = 0;
        };
    } // namespace

    struct D3D12FrameContext::EncodingSession : FrameEncodingBatch<D3D12CompiledFrame, CommandBuffer *, D3D12Profile> {
        uint32_t                      encodeWorkers = 1u;
        std::atomic_uint32_t          nativeObjectsCreated{0u};
        std::shared_ptr<D3D12LaneSet> laneSet;
    };

    struct D3D12FrameContext::State {
        struct CompileCheckpoint {
            uint64_t              scratch           = 0;
            uint32_t              rtvCursor         = 0;
            uint32_t              dsvCursor         = 0;
            TimelineRingAllocator resRingAllocator;
            uint64_t              resRingLastTicket = 0;
            TimelineRingAllocator smpRingAllocator;
            uint64_t              smpRingLastTicket = 0;
            uint32_t              slotResUsed       = 0;
            uint32_t              slotSmpUsed       = 0;
            size_t                seenSamplerTables = 0;
            uint64_t              unifiedSmpAllocId = 0;
        };

        struct SlotState {
            CpuDescriptorPartition                 rtv;
            CpuDescriptorPartition                 dsv;
            SlotSamplerCache                       samplerCache;
            D3D12QuerySlot                         querySlot;
            D3D12CompileScratch                    compileScratch;
            CompileCheckpoint                      checkpoint;
            BufferPtr                              scratchBuffer;
            uint64_t                               scratchCursor = 0;
            std::unique_ptr<D3D12CommandPool>      readbackPool;
            D3D12CommandBuffer                    *readbackCmd       = nullptr;
            bool                                   readbackPoolDirty = false;
            TimelineRingAllocator                  preCompileResAllocator;
            uint64_t                               preCompileResLastTicket  = 0;
            bool                                   hasPreCompileResSnapshot = false;
            TimelineRingAllocator                  preCompileSmpAllocator;
            uint64_t                               preCompileSmpLastTicket  = 0;
            bool                                   hasPreCompileSmpSnapshot = false;
            std::shared_ptr<EncodingSession>       activeSession;
            std::weak_ptr<D3D12RecycledGpuPayload> pendingSubmitPayload;
            uint32_t                               resUsed              = 0;
            uint32_t                               smpUsed              = 0;
            uint32_t                               nativeObjectsCreated = 0;
            bool                                   compiledOnceInSlot   = false;
        };

        FrameContextInit                               initInfo;
        bool                                           unifiedHeaps          = false;
        bool                                           gpuProfiling          = false;
        uint32_t                                       region3SliceBase      = 0;
        uint32_t                                       region3SliceCount     = 0;
        uint32_t                                       perSlotResBudget      = 0;
        uint32_t                                       perSlotSmpBudget      = 0;
        DescriptorRing                                 resRing;
        DescriptorRing                                 smpRing;
        std::vector<UnifiedTransientSamplerSpan>       unifiedSamplerSpans;
        uint64_t                                       nextUnifiedSmpAllocId = 0;
        std::vector<SlotState>                         slots;
        std::shared_ptr<D3D12EncoderPool>              encoderPool           = std::make_shared<D3D12EncoderPool>();
        uint64_t                                       timestampFrequency    = 0;

        // Per-context 64-bit graphics timeline fence + OS-native Win32 completion wait.
        SemaphorePtr                                   timelineSemaphore;
        ID3D12Fence                                   *timelineFence         = nullptr;
        HANDLE                                         timelineEvent         = nullptr;
        HANDLE                                         timelineWaitHandle    = nullptr;
        HANDLE                                         waitIdleEvent         = nullptr;
        std::atomic_uint64_t                           lastSubmittedValue{0u};
        std::atomic_bool                               destroying{false};

        // Per-context ParallelLane sets rebuilt on RenderWorkerPool generation change.
        std::shared_ptr<D3D12LaneSet>                  activeLanes;
        std::vector<std::shared_ptr<D3D12LaneSet>>     retiredLaneSets;

        void DrainActiveSessionsAndWaitCallback() noexcept
        {
            destroying.store(true, std::memory_order_release);
            for (auto &slot : slots) {
                if (slot.activeSession) {
                    slot.activeSession->cancelled.store(true, std::memory_order_release);
                    DrainParallelBatch(slot.activeSession);
                    slot.activeSession->plan.reset();
                    slot.activeSession->profile.reset();
                    slot.activeSession.reset();
                }
                slot.pendingSubmitPayload.reset();
            }
            if (timelineWaitHandle) {
                UnregisterWaitEx(timelineWaitHandle, INVALID_HANDLE_VALUE);
                timelineWaitHandle = nullptr;
            }
        }

        std::shared_ptr<D3D12LaneSet> CreateLaneSet(D3D12Device &dev, uint32_t workerCount, uint64_t generation, uint32_t inflightFrames)
        {
            auto set            = std::make_shared<D3D12LaneSet>();
            set->poolGeneration = generation;
            set->workerCount    = workerCount;
            set->lanes.resize(static_cast<size_t>(workerCount) + 1u);
            for (auto &lane : set->lanes) {
                lane.perSlot.resize(inflightFrames);
                for (auto &slotLane : lane.perSlot) {
                    slotLane.pool = std::make_unique<D3D12CommandPool>(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, true);
                    if (!slotLane.pool->Init())
                        return nullptr;
                }
            }
            return set;
        }

        void ReclaimRetiredLaneSets(uint64_t completedValue) noexcept
        {
            std::erase_if(retiredLaneSets, [&](const std::shared_ptr<D3D12LaneSet> &ls) {
                return !ls || ls->retireTimelineValue <= completedValue;
            });
        }

        void ReclaimUnifiedTransientSamplers(D3D12RenderBackend &owner, uint64_t completedValue) noexcept
        {
            size_t dst = 0u;
            for (size_t src = 0u; src < unifiedSamplerSpans.size(); ++src) {
                const auto &span = unifiedSamplerSpans[src];
                if (span.timelineValue <= completedValue) {
                    owner.FreeUnifiedTransientSamplers(span.baseIndex, span.count);
                } else {
                    if (dst != src)
                        unifiedSamplerSpans[dst] = span;
                    ++dst;
                }
            }
            unifiedSamplerSpans.resize(dst);
        }

        static VOID CALLBACK OnTimelineFenceSignaled(PVOID context, BOOLEAN /*timerOrWaitFired*/)
        {
            auto *ctx = static_cast<D3D12FrameContext *>(context);
            if (!ctx || ctx->state->destroying.load(std::memory_order_acquire) || !ctx->state->timelineFence)
                return;
            const uint64_t completedVal = ctx->device.GetFunctions().completed(ctx->state->timelineFence);
            if (completedVal == UINT64_MAX) {
                ctx->ObserveFailure(FrameError{FrameErrorCode::DEVICE_LOST, "D3D12 context timeline fence reported device lost"});
                ctx->NotifyCompletionCallback();
                return;
            }
            ctx->NotifyGpuTimelineCompleted(completedVal);
        }

        bool Encode(D3D12Device &dev, EncodingSession &batch, uint32_t batchIndex, uint32_t laneIndex)
        {
            if (batch.cancelled.load(std::memory_order_acquire))
                return true;
            const auto &slot = batch.ticket.frame.slot;
            auto        fail = [&](GpuError error) {
                batch.errors[batchIndex] = FrameError{FrameErrorCode::ENCODE_FAILED, {}, error};
                return false;
            };
            if (!batch.laneSet || laneIndex >= batch.laneSet->lanes.size() || slot.slot >= batch.laneSet->lanes[laneIndex].perSlot.size())
                return fail({GpuErrorCode::INVALID_ARGUMENT});

            auto &laneSlot = batch.laneSet->lanes[laneIndex].perSlot[slot.slot];
            if (laneSlot.sessionId != batch.ticket.sessionId) {
                if (laneSlot.sessionId != 0u) {
                    const auto reset = laneSlot.pool->TryReset();
                    if (!reset.Succeeded())
                        return fail(reset.error);
                }
                laneSlot.sessionId = batch.ticket.sessionId;
                laneSlot.issued    = 0u;
            }

            const auto &encoder = *batch.plan->encoder;
            const auto  ordinal = laneSlot.issued;
            if (ordinal == laneSlot.commands.size()) {
                auto allocation = laneSlot.pool->AllocateChecked(encoder.requiresDepthResolve);
                if (const auto *error = std::get_if<GpuError>(&allocation))
                    return fail(*error);
                laneSlot.commands.push_back(std::get<D3D12CommandBuffer *>(allocation));
                batch.nativeObjectsCreated.fetch_add(1u, std::memory_order_relaxed);
            }
            ++laneSlot.issued;
            auto      *command = laneSlot.commands[ordinal];
            const auto begun   = command->BeginAfterPoolReset(encoder.requiresDepthResolve);
            if (FAILED(begun))
                return fail(D3D12Error(begun));

            encoder.EncodeBatch(dev.GetFunctions(), command->GetNativeHandle(), command->GetNativeHandle1(), encoder.batches[batchIndex]);
            const auto ended = command->EndChecked();
            if (FAILED(ended))
                return fail(D3D12Error(ended));
            batch.fragments[batchIndex] = command;
            return true;
        }
    };

    D3D12FrameContext::D3D12FrameContext(D3D12Device &dev, D3D12RenderBackend &owner, TimelineId timelineId) noexcept
        : RhiFrameContextBase(owner, timelineId), device(dev), backend(owner), state(std::make_unique<State>())
    {
    }

    D3D12FrameContext::~D3D12FrameContext()
    {
        state->DrainActiveSessionsAndWaitCallback();
        ShutdownContext();
    }

    bool D3D12FrameContext::InitContext(const FrameContextInit &init) noexcept
    {
        state->initInfo         = init;
        state->gpuProfiling     = init.gpuProfiling;
        state->unifiedHeaps     = backend.UsesUnifiedHeaps();
        state->perSlotResBudget = std::max(1u, init.transientResourceDescriptors);
        state->perSlotSmpBudget = std::max(1u, init.transientSamplerDescriptors);

        state->slots.resize(init.inflightFrames);
        for (auto &s : state->slots) {
            s.rtv.budget = init.renderTargets;
            s.dsv.budget = init.renderTargets;
        }

        // Partition Region 3 transient CBV/SRV/UAV ring from unified heap, or configure per-context fallback heaps.
        if (state->unifiedHeaps) {
            auto *bindless = device.GetBindlessTable();
            if (!bindless || !bindless->GetResourceHeap())
                return false;
            const uint64_t desired64 = uint64_t(state->perSlotResBudget) * init.inflightFrames;
            const uint32_t maxFair   = std::max(1u, backend.GetRegion3Capacity() / std::max(1u, backend.GetInitInfo().maxFrameContexts));
            uint32_t       sliceCnt  = static_cast<uint32_t>(std::min<uint64_t>(desired64, backend.GetRegion3Capacity()));
            uint32_t       sliceBase = 0u;
            if (!backend.AllocateRegion3Slice(sliceCnt, sliceBase)) {
                sliceCnt = std::min<uint32_t>(sliceCnt, maxFair);
                if (!backend.AllocateRegion3Slice(sliceCnt, sliceBase))
                    return false;
            }
            state->region3SliceBase   = sliceBase;
            state->region3SliceCount  = sliceCnt;
            state->resRing.heap       = bindless->GetResourceHeap();
            state->resRing.baseOffset = sliceBase;
            state->resRing.Init(sliceCnt);
        } else {
            const uint64_t resCap64   = uint64_t(state->perSlotResBudget) * init.inflightFrames;
            state->resRing.baseOffset = 0u;
            state->resRing.Init(static_cast<uint32_t>(std::min<uint64_t>(resCap64, D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1)));

            const uint64_t smpCap64   = uint64_t(state->perSlotSmpBudget) * init.inflightFrames;
            state->smpRing.baseOffset = 0u;
            state->smpRing.Init(static_cast<uint32_t>(std::min<uint64_t>(smpCap64, D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE)));
        }

        // Initialize coordinator-only ParallelLane set (rebuilt lazily on RenderWorkerPool generation change).
        state->activeLanes = state->CreateLaneSet(device, 0u, 0u, init.inflightFrames);
        if (!state->activeLanes) {
            if (state->region3SliceCount > 0u) {
                backend.ReleaseRegion3Slice(state->region3SliceBase, state->region3SliceCount);
                state->region3SliceCount = 0u;
            }
            return false;
        }

        // Create dedicated 64-bit timeline fence (via D3D12Semaphore TIMELINE) + Win32 completion callback.
        state->timelineSemaphore = SemaphorePtr(device.CreateSema({SemaphoreType::TIMELINE, 0u}));
        if (!state->timelineSemaphore) {
            if (state->region3SliceCount > 0u) {
                backend.ReleaseRegion3Slice(state->region3SliceBase, state->region3SliceCount);
                state->region3SliceCount = 0u;
            }
            return false;
        }
        state->timelineFence  = static_cast<D3D12Semaphore *>(state->timelineSemaphore.Get())->GetNativeHandle();
        state->timelineEvent  = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        state->waitIdleEvent  = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!state->timelineEvent || !state->waitIdleEvent ||
            !RegisterWaitForSingleObject(&state->timelineWaitHandle, state->timelineEvent, &State::OnTimelineFenceSignaled, this, INFINITE,
                                         WT_EXECUTEDEFAULT)) {
            OnShutdownContext();
            return false;
        }

        return true;
    }

    void D3D12FrameContext::OnShutdownContext() noexcept
    {
        state->DrainActiveSessionsAndWaitCallback();

        if (state->region3SliceCount > 0u) {
            backend.ReleaseRegion3Slice(state->region3SliceBase, state->region3SliceCount);
            state->region3SliceBase  = 0u;
            state->region3SliceCount = 0u;
        }
        for (const auto &span : state->unifiedSamplerSpans)
            backend.FreeUnifiedTransientSamplers(span.baseIndex, span.count);
        state->unifiedSamplerSpans.clear();

        state->retiredLaneSets.clear();
        state->activeLanes.reset();
        state->slots.clear();
        state->resRing.heap.Reset();
        state->resRing.Reset();
        state->smpRing.heap.Reset();
        state->smpRing.Reset();
        if (state->encoderPool) {
            std::lock_guard lock(state->encoderPool->mutex);
            state->encoderPool->freeList.clear();
        }
        state->timelineFence     = nullptr;
        state->timelineSemaphore = {};

        if (state->timelineEvent) {
            CloseHandle(state->timelineEvent);
            state->timelineEvent = nullptr;
        }
        if (state->waitIdleEvent) {
            CloseHandle(state->waitIdleEvent);
            state->waitIdleEvent = nullptr;
        }
    }

    D3D12Device &D3D12FrameContext::GetD3D12Device() noexcept
    {
        return device;
    }

    D3D12RenderBackend &D3D12FrameContext::GetD3D12Backend() noexcept
    {
        return backend;
    }

    bool D3D12FrameContext::UsesUnifiedHeaps() const noexcept
    {
        return state->unifiedHeaps;
    }

    uint32_t D3D12FrameContext::GetPlannedParallelWorkers() const noexcept
    {
        if (state->activeLanes && state->activeLanes->workerCount > 1u)
            return std::min<uint32_t>(state->activeLanes->workerCount, 8u);
        return std::min<uint32_t>(std::max<uint32_t>(1u, backend.GetCapabilities().maxThreads), 8u);
    }

    uint32_t D3D12FrameContext::GetMaxRecordings() const noexcept
    {
        return GetMaxRecordingsPerSlot();
    }

    D3D12CompileScratch &D3D12FrameContext::GetCompileScratch(uint32_t slotIndex) noexcept
    {
        return state->slots[slotIndex].compileScratch;
    }

    std::unique_ptr<D3D12FrameEncoder> D3D12FrameContext::AcquireEncoder()
    {
        return state->encoderPool->Acquire();
    }

    void D3D12FrameContext::RecordNativeObjectCreated(uint32_t slotIndex, uint32_t count) noexcept
    {
        if (slotIndex < state->slots.size())
            state->slots[slotIndex].nativeObjectsCreated += count;
    }

    FrameOperationResult D3D12FrameContext::OnResetSlotResources(uint32_t slotIndex) noexcept
    {
        const uint64_t completed = CompletedValue();
        state->ReclaimRetiredLaneSets(completed);
        state->resRing.Reclaim(completed);
        state->smpRing.Reclaim(completed);
        state->ReclaimUnifiedTransientSamplers(backend, completed);

        if (slotIndex < state->slots.size()) {
            auto &s = state->slots[slotIndex];
            if (s.readbackPool && s.readbackPoolDirty) {
                const auto reset = s.readbackPool->TryReset();
                if (!reset.Succeeded()) {
                    return FrameError{reset.error.code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::ENCODE_FAILED,
                                      "Failed to reset DX12 readback command pool", reset.error};
                }
                s.readbackPoolDirty = false;
            }
            s.rtv.cursor               = 0u;
            s.dsv.cursor               = 0u;
            s.scratchCursor            = 0u;
            s.resUsed                  = 0u;
            s.smpUsed                  = 0u;
            s.nativeObjectsCreated     = 0u;
            s.compiledOnceInSlot       = false;
            s.hasPreCompileResSnapshot = false;
            s.hasPreCompileSmpSnapshot = false;
            s.samplerCache.Clear();
            s.pendingSubmitPayload.reset();
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, D3D12FrameContext::ScratchSlice>
    D3D12FrameContext::AllocateScratchBuffer(BackendFrameSlot slot, uint64_t size, uint64_t alignment) noexcept
    {
        if (auto err = ValidateAllocationSlot(slot))
            return std::move(*err);
        if (slot.slot >= state->slots.size())
            return FrameError{FrameErrorCode::STALE_LEASE};
        if (size == 0u || !IsPowerOfTwoU64(alignment))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Scratch buffer allocation requires nonzero size and power-of-two alignment"};
        auto          &s      = state->slots[slot.slot];
        const uint64_t offset = AlignUpU64(s.scratchCursor, alignment);
        if (offset == UINT64_MAX || offset > kDefaultScratchBudgetBytes || size > kDefaultScratchBudgetBytes - offset)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Per-slot scratch buffer budget exhausted"};
        if (!s.scratchBuffer) {
            Buffer::Descriptor desc{};
            desc.size       = kDefaultScratchBudgetBytes;
            desc.usage      = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST;
            desc.memory     = MemoryType::GPU_ONLY;
            s.scratchBuffer = BufferPtr(device.CreateBuffer(desc));
            if (!s.scratchBuffer)
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to allocate per-slot scratch buffer"};
        }
        s.scratchCursor = offset + size;
        return ScratchSlice{s.scratchBuffer, offset, size};
    }

    uint64_t D3D12FrameContext::GetScratchCursor(BackendFrameSlot slot) const noexcept
    {
        return slot.slot < state->slots.size() ? state->slots[slot.slot].scratchCursor : 0u;
    }

    void D3D12FrameContext::RestoreScratchCursor(BackendFrameSlot slot, uint64_t cursor) noexcept
    {
        if (slot.slot < state->slots.size())
            state->slots[slot.slot].scratchCursor = cursor;
    }

    uint64_t D3D12FrameContext::GetScratchBudgetBytes() const noexcept
    {
        return kDefaultScratchBudgetBytes;
    }

    std::variant<FrameError, D3D12FrameContext::ScratchSlice> D3D12FrameContext::AllocateCopyScratch(BackendFrameSlot slot, uint64_t size)
    {
        auto allocation = AllocateScratchBuffer(slot, size, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        if (auto *error = std::get_if<FrameError>(&allocation); error && error->code == FrameErrorCode::OUT_OF_MEMORY)
            error->message = "DX12 image copy scratch allocation failed (requested=" + std::to_string(size) +
                             ", used=" + std::to_string(GetScratchCursor(slot)) + ", budget=" + std::to_string(GetScratchBudgetBytes()) + ")";
        return allocation;
    }

    D3D12DescriptorAllocation
    D3D12FrameContext::AllocateDescriptors(BackendFrameSlot slot, D3D12_DESCRIPTOR_HEAP_TYPE type, uint32_t count)
    {
        if (auto err = ValidateAllocationSlot(slot))
            return std::move(*err);
        if (slot.slot >= state->slots.size())
            return FrameError{FrameErrorCode::STALE_LEASE};
        if (type < D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || type >= D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES || !count)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT};

        auto          &s        = state->slots[slot.slot];
        const uint64_t tlValue  = ExpectedValue(slot);
        const UINT     inc      = device.GetNativeHandle()->GetDescriptorHandleIncrementSize(type);

        if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
            auto &part = (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV) ? s.rtv : s.dsv;
            if (part.cursor >= part.budget || count > part.budget - part.cursor)
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 per-frame RTV/DSV descriptor budget exhausted"};
            if (!part.heap) {
                const D3D12_DESCRIPTOR_HEAP_DESC desc{type, std::max<uint32_t>(part.budget, 1u), D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
                const auto status = device.GetFunctions().createDescriptorHeap(device.GetNativeHandle(), &desc, part.heap.GetAddressOf());
                if (FAILED(status)) {
                    FrameError error{FrameErrorCode::COMPILE_FAILED, {}, D3D12Error(status)};
                    ObserveFailure(error);
                    return error;
                }
                ++s.nativeObjectsCreated;
            }
            D3D12FrameDescriptors result;
            result.heap = part.heap;
            result.cpu  = part.heap->GetCPUDescriptorHandleForHeapStart();
            result.cpu.ptr += static_cast<SIZE_T>(part.cursor) * inc;
            part.cursor += count;
            return result;
        }

        if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && state->unifiedHeaps) {
            if (s.smpUsed >= state->perSlotSmpBudget || count > state->perSlotSmpBudget - s.smpUsed)
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 per-slot transient sampler budget exhausted"};
            state->ReclaimUnifiedTransientSamplers(backend, CompletedValue());
            auto *bindless = device.GetBindlessTable();
            if (!bindless || !bindless->GetSamplerHeap())
                return FrameError{FrameErrorCode::INVALID_STATE, "DX12 unified sampler heap unavailable"};
            uint32_t baseIndex = 0u;
            if (!backend.AllocateUnifiedTransientSamplers(count, baseIndex))
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 unified sampler heap exhausted"};
            state->unifiedSamplerSpans.push_back({baseIndex, count, tlValue, ++state->nextUnifiedSmpAllocId});
            s.smpUsed += count;
            D3D12FrameDescriptors result;
            result.heap = bindless->GetSamplerHeap();
            result.cpu  = bindless->SamplerCpuHandle(baseIndex);
            result.gpu  = bindless->SamplerGpuHandle(baseIndex);
            return result;
        }

        auto          &ring      = (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) ? state->resRing : state->smpRing;
        uint32_t      &slotUsed  = (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) ? s.resUsed : s.smpUsed;
        const uint32_t slotCap   = (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) ? state->perSlotResBudget : state->perSlotSmpBudget;
        if (slotUsed >= slotCap || count > slotCap - slotUsed)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 per-slot transient descriptor budget exhausted"};

        TimelineRingAllocation               alloc{};
        std::optional<TimelineRingAllocator> savedAllocator;
        if (!ring.heap)
            savedAllocator = ring.allocator;
        if (!ring.allocator.TryAllocate(count, 1u, alloc))
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 transient descriptor ring exhausted"};

        if (!ring.heap) {
            const D3D12_DESCRIPTOR_HEAP_DESC desc{type, std::max<uint32_t>(ring.Capacity(), 1u), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
            const auto status = device.GetFunctions().createDescriptorHeap(device.GetNativeHandle(), &desc, ring.heap.GetAddressOf());
            if (FAILED(status)) {
                ring.allocator = std::move(*savedAllocator);
                FrameError error{FrameErrorCode::COMPILE_FAILED, {}, D3D12Error(status)};
                ObserveFailure(error);
                return error;
            }
            ++s.nativeObjectsCreated;
        }

        ring.allocator.Commit(alloc.endOffset, tlValue);
        ring.lastCommitTicket = tlValue;
        const uint32_t        heapIndex = ring.baseOffset + static_cast<uint32_t>(alloc.offset);
        const uint64_t        byteOff   = static_cast<uint64_t>(heapIndex) * inc;
        D3D12FrameDescriptors result;
        result.heap = ring.heap;
        result.cpu  = ring.heap->GetCPUDescriptorHandleForHeapStart();
        result.cpu.ptr += static_cast<SIZE_T>(byteOff);
        result.gpu = ring.heap->GetGPUDescriptorHandleForHeapStart();
        result.gpu.ptr += byteOff;
        slotUsed += count;
        return result;
    }

    std::variant<FrameError, D3D12SamplerTableAllocation>
    D3D12FrameContext::AcquireSamplerTable(BackendFrameSlot slot, std::span<const D3D12_SAMPLER_DESC> descs)
    {
        if (auto err = ValidateAllocationSlot(slot))
            return std::move(*err);
        if (slot.slot >= state->slots.size())
            return FrameError{FrameErrorCode::STALE_LEASE};
        if (descs.empty())
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Empty DX12 sampler table"};

        auto                &s         = state->slots[slot.slot];
        D3D12SamplerTableKey key       = D3D12SamplerTableKey::FromDescs(descs);
        if (const auto it = s.samplerCache.tables.find(key); it != s.samplerCache.tables.end()) {
            ComPtr<ID3D12DescriptorHeap> heap =
                state->unifiedHeaps ? ComPtr<ID3D12DescriptorHeap>(device.GetBindlessTable()->GetSamplerHeap()) : state->smpRing.heap;
            return D3D12SamplerTableAllocation{std::move(heap), it->second};
        }

        if (state->unifiedHeaps) {
            const SyncPoint usePoint{GetTimelineId(), ExpectedValue(slot)};
            auto            acquired = backend.AcquireRegion2SamplerTable(descs, usePoint);
            if (auto *err = std::get_if<FrameError>(&acquired))
                return std::move(*err);
            auto &r2 = std::get<D3D12Region2SamplerResult>(acquired);
            s.samplerCache.tables.emplace(key, r2.gpu);
            s.samplerCache.order.push_back(std::move(key));
            return D3D12SamplerTableAllocation{std::move(r2.heap), r2.gpu};
        }

        // Non-SM6.6 / forceDisableBindless fallback: allocate from per-context timeline-reclaimed sampler ring.
        auto alloc = AllocateDescriptors(slot, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, static_cast<uint32_t>(descs.size()));
        if (auto *err = std::get_if<FrameError>(&alloc))
            return std::move(*err);
        auto      &range = std::get<D3D12FrameDescriptors>(alloc);
        const UINT inc   = device.GetNativeHandle()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        auto       cpu   = range.cpu;
        for (const auto &d : descs) {
            device.GetNativeHandle()->CreateSampler(&d, cpu);
            cpu.ptr += inc;
        }
        s.samplerCache.tables.emplace(key, range.gpu);
        s.samplerCache.order.push_back(std::move(key));
        return D3D12SamplerTableAllocation{std::move(range.heap), range.gpu};
    }

    void D3D12FrameContext::OnBeginCompileTransaction(BackendFrameSlot slot) noexcept
    {
        // Reclaim completed spans before taking the checkpoint so rollback span counts remain exact.
        const uint64_t completed = CompletedValue();
        state->resRing.Reclaim(completed);
        state->smpRing.Reclaim(completed);
        state->ReclaimUnifiedTransientSamplers(backend, completed);

        if (slot.slot < state->slots.size()) {
            auto &s = state->slots[slot.slot];
            if (s.compiledOnceInSlot) {
                const uint64_t slotVal = ExpectedValue(slot);
                if (s.hasPreCompileResSnapshot && slotVal > 0u) {
                    if (state->resRing.lastCommitTicket == slotVal) {
                        state->resRing.allocator        = s.preCompileResAllocator;
                        state->resRing.lastCommitTicket = s.preCompileResLastTicket;
                        state->resRing.Reclaim(completed);
                        s.resUsed = 0u;
                    } else if (state->resRing.lastCommitTicket == 0u) {
                        s.resUsed = 0u;
                    } else if (s.resUsed > 0u) {
                        s.hasPreCompileResSnapshot = false;
                    }
                }
                if (!state->unifiedHeaps && s.hasPreCompileSmpSnapshot && slotVal > 0u) {
                    if (state->smpRing.lastCommitTicket == slotVal) {
                        state->smpRing.allocator        = s.preCompileSmpAllocator;
                        state->smpRing.lastCommitTicket = s.preCompileSmpLastTicket;
                        state->smpRing.Reclaim(completed);
                        s.smpUsed = 0u;
                    } else if (state->smpRing.lastCommitTicket == 0u) {
                        s.smpUsed = 0u;
                    } else if (s.smpUsed > 0u) {
                        s.hasPreCompileSmpSnapshot = false;
                    }
                }
                if (slotVal > 0u) {
                    size_t dst = 0u;
                    for (size_t src = 0u; src < state->unifiedSamplerSpans.size(); ++src) {
                        const auto &span = state->unifiedSamplerSpans[src];
                        if (span.timelineValue == slotVal) {
                            backend.FreeUnifiedTransientSamplers(span.baseIndex, span.count);
                        } else {
                            if (dst != src)
                                state->unifiedSamplerSpans[dst] = span;
                            ++dst;
                        }
                    }
                    state->unifiedSamplerSpans.resize(dst);
                }
                if (state->unifiedHeaps) {
                    uint32_t liveUnifiedSmp = 0u;
                    if (slotVal > 0u) {
                        for (const auto &span : state->unifiedSamplerSpans) {
                            if (span.timelineValue == slotVal)
                                liveUnifiedSmp += span.count;
                        }
                    }
                    s.smpUsed = liveUnifiedSmp;
                }
                s.rtv.cursor    = 0u;
                s.dsv.cursor    = 0u;
                s.scratchCursor = 0u;
                s.samplerCache.Clear();
            }
            if (!s.compiledOnceInSlot || s.resUsed == 0u) {
                s.preCompileResAllocator   = state->resRing.allocator;
                s.preCompileResLastTicket  = state->resRing.lastCommitTicket;
                s.hasPreCompileResSnapshot = true;
            }
            if (!state->unifiedHeaps && (!s.compiledOnceInSlot || s.smpUsed == 0u)) {
                s.preCompileSmpAllocator   = state->smpRing.allocator;
                s.preCompileSmpLastTicket  = state->smpRing.lastCommitTicket;
                s.hasPreCompileSmpSnapshot = true;
            }
            auto &cp               = s.checkpoint;
            cp.scratch             = GetScratchCursor(slot);
            cp.rtvCursor           = s.rtv.cursor;
            cp.dsvCursor           = s.dsv.cursor;
            cp.resRingAllocator    = state->resRing.allocator;
            cp.resRingLastTicket   = state->resRing.lastCommitTicket;
            cp.smpRingAllocator    = state->smpRing.allocator;
            cp.smpRingLastTicket   = state->smpRing.lastCommitTicket;
            cp.slotResUsed         = s.resUsed;
            cp.slotSmpUsed         = s.smpUsed;
            cp.seenSamplerTables   = s.samplerCache.order.size();
            cp.unifiedSmpAllocId   = state->nextUnifiedSmpAllocId;
        }
    }

    std::optional<FrameError> D3D12FrameContext::OnRollbackCompileTransaction(BackendFrameSlot slot) noexcept
    {
        if (slot.slot < state->slots.size()) {
            auto       &s  = state->slots[slot.slot];
            const auto &cp = s.checkpoint;
            RestoreScratchCursor(slot, cp.scratch);
            s.rtv.cursor                    = cp.rtvCursor;
            s.dsv.cursor                    = cp.dsvCursor;
            s.resUsed                       = cp.slotResUsed;
            s.smpUsed                       = cp.slotSmpUsed;
            state->resRing.allocator        = cp.resRingAllocator;
            state->resRing.lastCommitTicket = cp.resRingLastTicket;
            state->smpRing.allocator        = cp.smpRingAllocator;
            state->smpRing.lastCommitTicket = cp.smpRingLastTicket;
            {
                size_t dst = 0u;
                for (size_t src = 0u; src < state->unifiedSamplerSpans.size(); ++src) {
                    const auto &span = state->unifiedSamplerSpans[src];
                    if (span.allocId > cp.unifiedSmpAllocId) {
                        backend.FreeUnifiedTransientSamplers(span.baseIndex, span.count);
                    } else {
                        if (dst != src)
                            state->unifiedSamplerSpans[dst] = span;
                        ++dst;
                    }
                }
                state->unifiedSamplerSpans.resize(dst);
            }
            while (s.samplerCache.order.size() > cp.seenSamplerTables) {
                s.samplerCache.tables.erase(s.samplerCache.order.back());
                s.samplerCache.order.pop_back();
            }
            s.pendingSubmitPayload.reset();
        }
        return std::nullopt;
    }

    BackendCompileResult D3D12FrameContext::OnCompileGraph(BackendFrameSlot                        slot,
                                                           std::shared_ptr<const FrozenFrameGraph> graph,
                                                           const ResolvedFrameGraphHandles        &resolved,
                                                           const FrameGraphAnalysis               &analysis)
    {
        D3D12FrameCompiler compiler(device, *this, slot, resolved);
        auto               result = compiler.Compile(std::move(graph), analysis);
        if (auto *error = std::get_if<FrameError>(&result))
            return std::move(*error);
        if (std::holds_alternative<FrameNoWork>(result))
            return FrameNoWork{};
        auto  plan = std::move(std::get<std::unique_ptr<D3D12CompiledFrame>>(result));
        auto *raw  = plan.get();
        if (slot.slot < state->slots.size())
            state->slots[slot.slot].compiledOnceInSlot = true;
        return BackendCompilePlan{std::move(plan), raw->graph.get(), &raw->resources, raw->finalImageContents, &raw->reservation};
    }

    FrameOperationResult D3D12FrameContext::OnRecordReadbacks(uint32_t                              slotIndex,
                                                              std::span<const PreparedReadbackCopy> copies,
                                                              CommandBufferPtr                     &outCommandBuffer,
                                                              std::vector<RefObject *>             &/*extraPins*/) noexcept
    {
        outCommandBuffer = nullptr;
        if (slotIndex >= state->slots.size() || copies.empty())
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid DX12 readback slot or empty copy list"};

        struct PreparedBufferReadback {
            D3D12Buffer          *srcBuf      = nullptr;
            D3D12Buffer          *dstBuf      = nullptr;
            uint64_t              srcOffset   = 0;
            uint64_t              dstOffset   = 0;
            uint64_t              byteSize    = 0;
            D3D12_RESOURCE_STATES beforeState = D3D12_RESOURCE_STATE_COMMON;
            bool                  isDefault   = false;
        };
        struct PreparedImageReadback {
            D3D12Image                        *srcImg      = nullptr;
            D3D12Buffer                       *dstBuf      = nullptr;
            uint32_t                           subresource = 0;
            D3D12_RESOURCE_STATES              beforeState = D3D12_RESOURCE_STATE_COMMON;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
            D3D12_BOX                          srcBox{};
            bool                               useSrcBox = true;
        };

        std::vector<PreparedBufferReadback> bufCopies;
        std::vector<PreparedImageReadback>  imgCopies;
        bufCopies.reserve(copies.size());
        imgCopies.reserve(copies.size());

        // Validate all copies and footprints before resetting or mutating native command state.
        for (const auto &copy : copies) {
            if (!copy.dstStaging || copy.dstStaging->GetDevice() != &device)
                return FrameError{FrameErrorCode::WRONG_CONTEXT, "DX12 readback staging buffer belongs to another device or is null"};
            auto *dstBuf = static_cast<D3D12Buffer *>(copy.dstStaging);
            if (!dstBuf->GetNativeHandle())
                return FrameError{FrameErrorCode::INVALID_STATE, "DX12 readback staging buffer native handle is null"};

            if (copy.kind == ReadbackKind::BUFFER) {
                if (!copy.srcBuffer || copy.srcBuffer->GetDevice() != &device)
                    return FrameError{FrameErrorCode::WRONG_CONTEXT, "DX12 readback source buffer belongs to another device or is null"};
                auto *srcBuf = static_cast<D3D12Buffer *>(copy.srcBuffer);
                if (!srcBuf->GetNativeHandle())
                    return FrameError{FrameErrorCode::INVALID_STATE, "DX12 readback source buffer native handle is null"};
                if (copy.srcOffset > srcBuf->GetSize() || copy.byteSize > srcBuf->GetSize() - copy.srcOffset ||
                    copy.dstOffset > dstBuf->GetSize() || copy.byteSize > dstBuf->GetSize() - copy.dstOffset)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "DX12 buffer readback range exceeds buffer bounds"};

                PreparedBufferReadback prep{};
                prep.srcBuf      = srcBuf;
                prep.dstBuf      = dstBuf;
                prep.srcOffset   = copy.srcOffset;
                prep.dstOffset   = copy.dstOffset;
                prep.byteSize    = copy.byteSize;
                prep.beforeState =
                    copy.hasKnownBufferState ? d3d12_rdg::BufferState(copy.knownBufferState) : D3D12_RESOURCE_STATE_COMMON;
                prep.isDefault = (FromMemoryType(srcBuf->GetDescriptor().memory) == D3D12_HEAP_TYPE_DEFAULT);
                bufCopies.push_back(prep);
            } else if (copy.kind == ReadbackKind::IMAGE) {
                if (!copy.srcImage || copy.srcImage->GetDevice() != &device)
                    return FrameError{FrameErrorCode::WRONG_CONTEXT, "DX12 readback source image belongs to another device or is null"};
                auto *srcImg = static_cast<D3D12Image *>(copy.srcImage);
                if (!srcImg->GetNativeHandle())
                    return FrameError{FrameErrorCode::INVALID_STATE, "DX12 readback source image native handle is null"};

                const D3D12_RESOURCE_DESC srcDesc = srcImg->GetNativeHandle()->GetDesc();
                if (srcDesc.SampleDesc.Count > 1u)
                    return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 does not support CopyTextureRegion readback from MSAA images"};

                const uint32_t totalMips   = std::max(1u, copy.imageDesc.mipLevels);
                const uint32_t totalLayers = std::max(1u, copy.imageDesc.arrayLayers);
                if (copy.mipLevel >= totalMips || copy.arrayLayer >= totalLayers ||
                    !copy.imageExtent.width || !copy.imageExtent.height || !copy.imageExtent.depth)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "DX12 image readback subresource or extent is invalid"};

                const bool     isDepthStencil = (srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
                const uint32_t mipW           = std::max(1u, copy.imageDesc.extent.width >> copy.mipLevel);
                const uint32_t mipH           = std::max(1u, copy.imageDesc.extent.height >> copy.mipLevel);
                const uint32_t mipD           = std::max(1u, copy.imageDesc.extent.depth >> copy.mipLevel);
                if (isDepthStencil &&
                    (copy.imageExtent.width != mipW || copy.imageExtent.height != mipH || copy.imageExtent.depth != mipD))
                    return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 depth/stencil image readback requires full mip extent"};

                const auto    &fmtInfo    = GetImageFormatInfo(copy.imageDesc.format);
                const uint32_t bw         = std::max(1u, fmtInfo.blockWidth);
                const uint32_t bh         = std::max(1u, fmtInfo.blockHeight);
                const uint64_t bx         = (static_cast<uint64_t>(copy.imageExtent.width) + bw - 1u) / bw;
                const uint64_t by         = (static_cast<uint64_t>(copy.imageExtent.height) + bh - 1u) / bh;
                uint64_t       alignedW64 = 0u;
                uint64_t       alignedH64 = 0u;
                if (!CheckedMulU64(bx, bw, alignedW64) || !CheckedMulU64(by, bh, alignedH64) || alignedW64 > UINT32_MAX ||
                    alignedH64 > UINT32_MAX)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "DX12 image readback aligned extent overflow"};
                const uint32_t alignedW = static_cast<uint32_t>(alignedW64);
                const uint32_t alignedH = static_cast<uint32_t>(alignedH64);

                const uint32_t planeSlice =
                    (fmtInfo.hasStencil && copy.imageAspect.TestBit(AspectFlagBit::STENCIL_BIT) &&
                     !copy.imageAspect.TestBit(AspectFlagBit::DEPTH_BIT))
                        ? 1u
                        : 0u;

                D3D12_RESOURCE_DESC copyDesc = srcDesc;
                copyDesc.Width               = alignedW;
                copyDesc.Height              = (copyDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) ? 1u : alignedH;
                copyDesc.DepthOrArraySize    = static_cast<UINT16>(copy.imageExtent.depth);
                copyDesc.MipLevels           = 1u;

                D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
                UINT                               numRows    = 0;
                UINT64                             rowBytes   = 0;
                UINT64                             totalBytes = 0;
                device.GetNativeHandle()->GetCopyableFootprints(&copyDesc, planeSlice, 1u, 0u, &fp, &numRows, &rowBytes, &totalBytes);
                if (!totalBytes || totalBytes == UINT64_MAX || !numRows || !rowBytes || !fp.Footprint.RowPitch)
                    return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 image readback format has no valid native copy footprint"};

                if ((copy.dstOffset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) != 0u ||
                    (copy.alignedRowBytes % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) != 0u ||
                    copy.alignedRowBytes < fp.Footprint.RowPitch || copy.alignedRowBytes < rowBytes ||
                    copy.alignedRowBytes > UINT32_MAX)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "DX12 image readback staging alignment or row pitch is invalid"};

                uint64_t totalRows   = 0u;
                uint64_t tailOffset  = 0u;
                uint64_t neededBytes = 0u;
                if (!CheckedMulU64(numRows, copy.imageExtent.depth, totalRows) || totalRows == 0u ||
                    !CheckedMulU64(totalRows - 1u, copy.alignedRowBytes, tailOffset) ||
                    !CheckedAddU64(tailOffset, rowBytes, neededBytes) || copy.dstOffset > dstBuf->GetSize() ||
                    neededBytes > dstBuf->GetSize() - copy.dstOffset)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "DX12 image readback footprint exceeds staging buffer"};

                fp.Offset             = copy.dstOffset;
                fp.Footprint.RowPitch = static_cast<UINT>(copy.alignedRowBytes);

                PreparedImageReadback prep{};
                prep.srcImg      = srcImg;
                prep.dstBuf      = dstBuf;
                prep.subresource = copy.mipLevel + copy.arrayLayer * totalMips + planeSlice * totalMips * totalLayers;
                if (planeSlice == 1u) {
                    prep.beforeState = D3D12_RESOURCE_STATE_COMMON;
                } else if (copy.hasKnownImageLayout && copy.knownImageLayout != ImageLayout::UNDEFINED) {
                    prep.beforeState = d3d12_rdg::ImageState(copy.knownImageLayout);
                } else {
                    prep.beforeState = srcImg->GetTrackedState(copy.mipLevel + copy.arrayLayer * totalMips);
                }
                prep.footprint = fp;
                prep.srcBox    = {0u, 0u, 0u, alignedW, (copyDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) ? 1u : alignedH,
                                  copy.imageExtent.depth};
                prep.useSrcBox = !isDepthStencil;
                imgCopies.push_back(prep);
            } else {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unknown DX12 readback copy kind"};
            }
        }

        auto &s = state->slots[slotIndex];
        if (!s.readbackPool) {
            auto pool = std::make_unique<D3D12CommandPool>(device, D3D12_COMMAND_LIST_TYPE_DIRECT, true);
            if (!pool->Init())
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to initialize DX12 readback command pool"};
            auto alloc = pool->AllocateChecked(false);
            if (const auto *err = std::get_if<GpuError>(&alloc))
                return FrameError{err->code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::OUT_OF_MEMORY,
                                  "Failed to allocate DX12 readback command list", *err};
            s.readbackPool      = std::move(pool);
            s.readbackCmd       = std::get<D3D12CommandBuffer *>(alloc);
            s.readbackPoolDirty = false;
        } else if (s.readbackPoolDirty) {
            const auto reset = s.readbackPool->TryReset();
            if (!reset.Succeeded())
                return FrameError{reset.error.code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::ENCODE_FAILED,
                                  "Failed to reset DX12 readback command pool", reset.error};
            s.readbackPoolDirty = false;
        }

        const HRESULT begun = s.readbackCmd->BeginAfterPoolReset(false);
        if (FAILED(begun)) {
            const auto err = D3D12Error(begun);
            return FrameError{err.code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::ENCODE_FAILED,
                              "Failed to begin DX12 readback command list", err};
        }
        s.readbackPoolDirty = true;

        std::vector<D3D12_RESOURCE_BARRIER> preBarriers;
        std::vector<D3D12_RESOURCE_BARRIER> postBarriers;
        preBarriers.reserve(bufCopies.size() + imgCopies.size());
        postBarriers.reserve(bufCopies.size() + imgCopies.size());

        auto addTransitionOnce = [&](ID3D12Resource *resource, uint32_t subresource, D3D12_RESOURCE_STATES beforeState) {
            if (beforeState == D3D12_RESOURCE_STATE_COPY_SOURCE)
                return;
            for (const auto &existing : preBarriers) {
                if (existing.Transition.pResource == resource && existing.Transition.Subresource == subresource)
                    return;
            }
            preBarriers.push_back(d3d12_rdg::Transition(resource, beforeState, D3D12_RESOURCE_STATE_COPY_SOURCE, subresource));
            postBarriers.push_back(d3d12_rdg::Transition(resource, D3D12_RESOURCE_STATE_COPY_SOURCE, beforeState, subresource));
        };

        for (const auto &bc : bufCopies) {
            if (bc.isDefault)
                addTransitionOnce(bc.srcBuf->GetNativeHandle(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, bc.beforeState);
        }
        for (const auto &ic : imgCopies) {
            addTransitionOnce(ic.srcImg->GetNativeHandle(), ic.subresource, ic.beforeState);
        }

        ID3D12GraphicsCommandList *list = s.readbackCmd->GetNativeHandle();
        if (!preBarriers.empty())
            list->ResourceBarrier(static_cast<UINT>(preBarriers.size()), preBarriers.data());

        for (const auto &bc : bufCopies) {
            if (bc.byteSize > 0u)
                list->CopyBufferRegion(bc.dstBuf->GetNativeHandle(), bc.dstOffset, bc.srcBuf->GetNativeHandle(), bc.srcOffset, bc.byteSize);
        }
        for (const auto &ic : imgCopies) {
            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.pResource        = ic.srcImg->GetNativeHandle();
            srcLoc.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            srcLoc.SubresourceIndex = ic.subresource;

            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.pResource       = ic.dstBuf->GetNativeHandle();
            dstLoc.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dstLoc.PlacedFootprint = ic.footprint;

            list->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, ic.useSrcBox ? &ic.srcBox : nullptr);
        }

        if (!postBarriers.empty())
            list->ResourceBarrier(static_cast<UINT>(postBarriers.size()), postBarriers.data());

        const HRESULT ended = s.readbackCmd->EndChecked();
        if (FAILED(ended)) {
            const auto err = D3D12Error(ended);
            return FrameError{err.code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::ENCODE_FAILED,
                              "Failed to close DX12 readback command list", err};
        }

        outCommandBuffer = s.readbackCmd;
        return FrameOperationComplete{};
    }

    FrameRecordResult D3D12FrameContext::Finish(EncodingSession &batch, uint32_t encodeWorkers)
    {
        FrameRecordingInputs inputs;
        const uint32_t       slotIdx = batch.plan->reservation.identity.slot.slot;
        auto                &s       = state->slots[slotIdx];
        {
            const auto poolStats = device.GetTransientPool().GetStats();
            const auto gfxPso    = device.GetFramePipelineCache().GetStats();
            const auto cmpPso    = device.GetFrameComputePipelineCache().GetStats();
            PopulateCommonFrameGraphTelemetry(*batch.plan->graph, batch.plan->livePasses, batch.plan->resources, poolStats, inputs.telemetry);
            uint32_t barriers = 0;
            for (const auto &task : batch.plan->encoder->tasks)
                barriers += static_cast<uint32_t>(task.beforeAliasing.size() + task.before.size() + task.after.size() + task.initializeImages.size());
            inputs.telemetry.barriers                = barriers;
            inputs.telemetry.encodeWorkers           = std::max(1u, encodeWorkers);
            inputs.telemetry.encodeTasks             = static_cast<uint32_t>(batch.plan->encoder->tasks.size());
            inputs.telemetry.encodeBatches           = static_cast<uint32_t>(batch.plan->encoder->batches.size());
            inputs.telemetry.encodeSerialFallback    = inputs.telemetry.encodeWorkers > 1u && batch.plan->encoder->batches.size() <= 1u;
            inputs.telemetry.psoHits                 = gfxPso.hits + cmpPso.hits;
            inputs.telemetry.psoMisses               = gfxPso.misses + cmpPso.misses;
            inputs.telemetry.resourceDescriptorsUsed = s.resUsed;
            inputs.telemetry.samplerDescriptorsUsed  = s.smpUsed;
            inputs.telemetry.elidedStoreOps          = batch.plan->elidedStoreOps;
            inputs.telemetry.nativeObjectsCreated =
                s.nativeObjectsCreated + batch.plan->nativeObjectsCreated + batch.nativeObjectsCreated.load(std::memory_order_relaxed);
            inputs.telemetry.ringHighWaterBytes      = GetUploadRingHighWaterBytes();
            inputs.telemetry.uploadPayloadBytes      = GetSlotUploadPayloadBytes(slotIdx);
            inputs.telemetry.uploadCopyBytes         = GetSlotUploadCopyBytes(slotIdx);
            inputs.telemetry.bindingGroupCacheHits   = batch.plan->bindingGroupCacheHits;
            inputs.telemetry.bindingGroupCacheMisses = batch.plan->bindingGroupCacheMisses;
        }

        std::vector<D3D12TrackedImageFinalState> trackedImageStates;
        if (batch.plan->graph) {
            const auto &gImages = batch.plan->graph->GetData().images;
            for (size_t i = 0; i < gImages.size() && i < batch.plan->resources.images.size(); ++i) {
                if (gImages[i].transient || !batch.plan->resources.images[i].Get())
                    continue;
                const uint32_t mips   = std::max(1u, gImages[i].descriptor.mipLevels);
                const uint32_t layers = std::max(1u, gImages[i].descriptor.arrayLayers);
                for (uint32_t layer = 0; layer < layers; ++layer) {
                    for (uint32_t mip = 0; mip < mips; ++mip) {
                        const uint32_t sub = layer * mips + mip;
                        trackedImageStates.push_back(
                            {static_cast<uint32_t>(i), sub, d3d12_rdg::ImageState(gImages[i].final.At(sub))});
                    }
                }
            }
        }

        auto payload = std::make_shared<D3D12RecycledGpuPayload>(std::move(batch.plan->resources), std::move(batch.plan->encoder),
                                                                 state->encoderPool, std::move(batch.laneSet),
                                                                 std::move(trackedImageStates));
        s.pendingSubmitPayload = payload;
        inputs.profile         = std::move(batch.profile);
        inputs.commands        = std::move(batch.fragments);
        inputs.onAccepted      = [payload]() { payload->resources.CommitNativeStates(); };
        inputs.payload         = std::move(payload);
        inputs.receipt         = {std::move(batch.plan->graph), std::move(batch.plan->livePasses)};
        auto finished          = FinishPlanRecording(batch.plan->reservation, std::move(inputs));
        if (std::holds_alternative<FrameError>(finished))
            s.pendingSubmitPayload.reset();
        return finished;
    }

    FrameDispatchResult D3D12FrameContext::OnDispatchEncode(std::unique_ptr<BackendCompiledFrame> &compiled,
                                                            const RenderWorkerPool                *workerPool) noexcept
    {
        if (!MatchesIssuedPlan(compiled))
            return FrameError{FrameErrorCode::WRONG_CONTEXT, "Compiled frame does not match active slot"};
        auto *plan    = static_cast<D3D12CompiledFrame *>(compiled.get());
        auto  started = BeginEncoding(plan->reservation);
        if (std::holds_alternative<FrameError>(started))
            return started;

        auto           batch   = std::make_shared<EncodingSession>();
        batch->ticket          = std::get<EncodingTicket>(started);
        const uint32_t slotIdx = batch->ticket.frame.slot.slot;
        batch->plan.reset(static_cast<D3D12CompiledFrame *>(compiled.release()));
        ClearIssuedPlan(slotIdx);
        const auto ticket = batch->ticket;

        if (state->gpuProfiling) {
            batch->profile       = std::make_shared<D3D12Profile>();
            uint32_t queryCreate = 0u;
            if (auto error = batch->profile->Init(device, state->slots[slotIdx].querySlot, state->timestampFrequency, *batch->plan, queryCreate)) {
                PublishEncoding(ticket, *error);
                return ticket;
            }
            if (queryCreate > 0u)
                batch->nativeObjectsCreated.fetch_add(queryCreate, std::memory_order_relaxed);
        }

        const auto &batches = batch->plan->encoder->batches;
        if (batches.size() > GetMaxRecordingsPerSlot()) {
            PublishEncoding(ticket, FrameError{FrameErrorCode::OUT_OF_MEMORY, "DX12 encode task/recording budget exceeded"});
            return ticket;
        }

        const bool serial = !workerPool || workerPool->GetWorkerCount() <= 1u || batches.size() <= 1u;
        if (serial) {
            batch->encodeWorkers = 1u;
            batch->laneSet       = state->activeLanes;
            batch->fragments.resize(batches.size());
            batch->errors.resize(batches.size());
            const uint32_t coordLane = batch->laneSet->workerCount;
            for (uint32_t i = 0; i < batches.size(); ++i) {
                if (!state->Encode(device, *batch, i, coordLane)) {
                    PublishEncoding(ticket, std::move(*batch->errors[i]));
                    return ticket;
                }
            }
            PublishEncoding(ticket, Finish(*batch, 1u));
            return ticket;
        }

        // Rebuild ParallelLanes whenever RenderWorkerPool generation or worker count changes.
        const uint32_t poolWorkers = workerPool->GetWorkerCount();
        const uint64_t poolGen     = workerPool->GetGeneration();
        if (!state->activeLanes || state->activeLanes->poolGeneration != poolGen || state->activeLanes->workerCount != poolWorkers) {
            auto newLanes = state->CreateLaneSet(device, poolWorkers, poolGen, GetInflightFrames());
            if (!newLanes) {
                PublishEncoding(ticket, FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to initialize DX12 ParallelLane command pools"});
                return ticket;
            }
            if (state->activeLanes) {
                state->activeLanes->retireTimelineValue = state->lastSubmittedValue.load(std::memory_order_acquire);
                state->retiredLaneSets.push_back(std::move(state->activeLanes));
            }
            state->activeLanes = std::move(newLanes);
            state->ReclaimRetiredLaneSets(CompletedValue());
        }

        batch->laneSet       = state->activeLanes;
        batch->encodeWorkers = std::min<uint32_t>(static_cast<uint32_t>(batches.size()), poolWorkers);
        batch->fragments.resize(batches.size());
        batch->errors.resize(batches.size());

        if (auto error = DispatchParallelBatch(
                *workerPool, GetMaxRecordingsPerSlot(), batch, batches.size(),
                [this]() {
                    if (!state->destroying.load(std::memory_order_acquire))
                        NotifyCompletionCallback();
                },
                "DX12 encode task/recording budget exceeded", "DX12 dispatcher rejected the batch",
                [this](EncodingSession &session, uint32_t batchIndex, const RenderWorkerContext &workerCtx) {
                    return state->Encode(device, session, batchIndex, workerCtx.workerIndex);
                })) {
            PublishEncoding(ticket, std::move(*error));
            return ticket;
        }
        state->slots[slotIdx].activeSession = std::move(batch);
        return ticket;
    }

    FrameCollectResult D3D12FrameContext::OnPollEncode(const EncodingTicket &ticket) noexcept
    {
        const uint32_t slotIdx = ticket.frame.slot.slot;
        if (slotIdx < state->slots.size()) {
            if (PollParallelBatch(
                    state->slots[slotIdx].activeSession, ticket,
                    [this](EncodingSession &session) { return Finish(session, session.encodeWorkers); },
                    [this](const EncodingTicket &t, FrameRecordResult r) { PublishEncoding(t, std::move(r)); },
                    [this](const EncodingTicket &t) { PublishCancelledEncoding(t); }))
                return FramePending{};
        }
        return TryCollectPublishedEncode(ticket);
    }

    FrameOperationResult D3D12FrameContext::OnCancelEncode(const EncodingTicket &ticket) noexcept
    {
        if (auto valid = ValidateCancelTicket(ticket); std::holds_alternative<FrameError>(valid))
            return valid;
        const uint32_t slotIdx = ticket.frame.slot.slot;
        if (slotIdx < state->slots.size())
            state->slots[slotIdx].pendingSubmitPayload.reset();
        if (slotIdx < state->slots.size() && state->slots[slotIdx].activeSession && state->slots[slotIdx].activeSession->ticket == ticket) {
            auto session = std::move(state->slots[slotIdx].activeSession);
            session->cancelled.store(true, std::memory_order_release);
            DrainParallelBatch(session);
            std::optional<FrameError> lostError;
            if (auto *error = FindEncodingFailure(session->errors);
                error && (error->code == FrameErrorCode::DEVICE_LOST || error->cause.code == GpuErrorCode::DEVICE_LOST)) {
                lostError = std::move(*error);
            }
            session->plan.reset();
            session->profile.reset();
            session.reset();
            if (lostError) {
                ObserveFailure(*lostError);
                PublishEncoding(ticket, std::move(*lostError));
            } else {
                PublishCancelledEncoding(ticket);
            }
            return FrameOperationComplete{};
        }
        return CancelPublishedEncode(ticket);
    }

    void D3D12FrameContext::OnBeforeQueueSubmit(uint32_t                            /*slotIndex*/,
                                                uint64_t                            timelineValue,
                                                SubmitInfo                         &submission,
                                                std::span<const SurfacePresentItem> /*presents*/,
                                                std::span<SwapChain *const>         /*presentSwapChains*/,
                                                std::span<const uint64_t>           /*presentSerials*/,
                                                std::vector<CounterPtr<RefObject>> &extraPins,
                                                std::vector<uint8_t>               &/*handledPresents*/) noexcept
    {
        // Runs under GetGraphicsQueueMutex(): wait on async COPY uploads and attach context timeline signal.
        backend.InsertGraphicsWaitForCopyUploads(device.GetQueue(QueueType::GRAPHICS));
        if (state->timelineSemaphore && timelineValue > 0u) {
            submission.signalSemaphores.push_back({state->timelineSemaphore.Get(), timelineValue, PipelineStageBit::BOTTOM});
            extraPins.emplace_back(state->timelineSemaphore.Get());
        }
    }

    void D3D12FrameContext::OnQueueSubmitOutcome(uint32_t slotIndex, bool submitted) noexcept
    {
        // Runs inside GetGraphicsQueueMutex(); keep tracked image state atomic with GraphicsQueue order.
        if (!submitted || slotIndex >= state->slots.size())
            return;
        auto &s       = state->slots[slotIndex];
        auto  payload = s.pendingSubmitPayload.lock();
        s.pendingSubmitPayload.reset();
        if (!payload || payload->trackedImageStates.empty())
            return;
        auto            trackedMutex = backend.GetTrackedStateMutex();
        std::lock_guard stateLock(*trackedMutex);
        for (const auto &entry : payload->trackedImageStates) {
            if (entry.imageIndex >= payload->resources.images.size())
                continue;
            Image *raw = payload->resources.images[entry.imageIndex].Get();
            if (!raw || raw->GetDevice() != &device)
                continue;
            static_cast<D3D12Image *>(raw)->SetTrackedState(entry.subresource, entry.state);
        }
    }

    void D3D12FrameContext::OnPostQueueSubmit(uint32_t /*slotIndex*/, uint64_t timelineValue, Fence * /*slotFence*/) noexcept
    {
        if (timelineValue > 0u) {
            state->lastSubmittedValue.store(timelineValue, std::memory_order_release);
            if (state->timelineFence && state->timelineEvent)
                (void)state->timelineFence->SetEventOnCompletion(timelineValue, state->timelineEvent);
        }
    }

    void D3D12FrameContext::OnSlotCompleted(uint32_t /*slotIndex*/, uint64_t /*timelineValue*/) noexcept
    {
        const uint64_t completed = CompletedValue();
        state->ReclaimRetiredLaneSets(completed);
        state->ReclaimUnifiedTransientSamplers(backend, completed);
    }

    void D3D12FrameContext::OnWaitIdleContext() noexcept
    {
        const uint64_t target = state->lastSubmittedValue.load(std::memory_order_acquire);
        if (target > 0u && state->timelineFence && !IsDeviceLost()) {
            const uint64_t done = device.GetFunctions().completed(state->timelineFence);
            if (done == UINT64_MAX || FAILED(device.GetFunctions().removed(device.GetNativeHandle()))) {
                ObserveFailure(FrameError{FrameErrorCode::DEVICE_LOST, "D3D12 context timeline fence lost during WaitIdle"});
                return;
            }
            if (done < target && state->waitIdleEvent) {
                if (SUCCEEDED(state->timelineFence->SetEventOnCompletion(target, state->waitIdleEvent)))
                    ::WaitForSingleObject(state->waitIdleEvent, INFINITE);
            }
            const uint64_t after = device.GetFunctions().completed(state->timelineFence);
            if (after != UINT64_MAX && after > 0u)
                NotifyGpuTimelineCompleted(after);
        }
        const uint64_t completed = CompletedValue();
        state->ReclaimRetiredLaneSets(completed);
        state->ReclaimUnifiedTransientSamplers(backend, completed);
    }

    bool D3D12FrameContext::OnSetGpuProfilingEnabled(bool enabled) noexcept
    {
        state->gpuProfiling = enabled;
        return true;
    }

    bool D3D12FrameContext::OnIsGpuProfilingEnabled() const noexcept
    {
        return state->gpuProfiling;
    }

} // namespace sky::aurora
