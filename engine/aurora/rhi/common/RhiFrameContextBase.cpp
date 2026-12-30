#include <common/RhiFrameContextBase.h>

#include <aurora/rhi/CommandBuffer.h>
#include <aurora/rhi/Fence.h>
#include <aurora/rhi/Queue.h>
#include <aurora/rhi/Semaphore.h>
#include <aurora/rhi/SwapChain.h>
#include <common/BackendValidationUtils.h>
#include <common/RhiRenderBackendBase.h>
#include <common/TimelineRingAllocator.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace sky::aurora {

    struct FrameStateChanges {
        struct BufferChange {
            BufferHandle    handle;
            CopyBufferState final = CopyBufferState::COMMON;
        };
        struct ImageChange {
            ImageHandle          handle;
            ImageBoundaryState   final;
            ImageContentSnapshot contents;
        };
        std::vector<BufferChange> buffers;
        std::vector<ImageChange>  images;
    };

    namespace {
        constexpr uint64_t kMaxLocalSlotGeneration = (1ull << 48u) - 1u;

        constexpr uint64_t PackSlotGeneration(uint16_t contextTag, uint64_t localGen) noexcept
        {
            return (static_cast<uint64_t>(contextTag) << 48u) | (localGen & kMaxLocalSlotGeneration);
        }

        FrameError MakeError(FrameErrorCode code, std::string message = {}, GpuError cause = {}) noexcept
        {
            return FrameError{code, std::move(message), cause};
        }

        bool IsDepthResolveModeSupported(DepthResolveMode mode, uint8_t mask) noexcept
        {
            if (mask == 0u) {
                return true;
            }
            switch (mode) {
            case DepthResolveMode::MINIMUM: return (mask & static_cast<uint8_t>(DepthResolveModeFlagBit::MINIMUM)) != 0u;
            case DepthResolveMode::MAXIMUM: return (mask & static_cast<uint8_t>(DepthResolveModeFlagBit::MAXIMUM)) != 0u;
            case DepthResolveMode::UNDEFINED: return (mask & static_cast<uint8_t>(DepthResolveModeFlagBit::SAMPLE_ZERO)) != 0u;
            case DepthResolveMode::END: break;
            }
            return false;
        }

        struct PendingReadback {
            uint64_t     requestId       = 0;
            ReadbackKind kind            = ReadbackKind::BUFFER;
            BufferPtr    staging;
            uint8_t     *persistentPtr   = nullptr;
            uint64_t     stagingOffset   = 0;
            uint64_t     tightRowBytes   = 0;
            uint64_t     alignedRowBytes = 0;
            uint32_t                    rowCount        = 0;
            uint32_t                    depthSlices     = 1;
            uint64_t                    payloadBytes    = 0;
            uint64_t                    stagingBytes    = 0;
            std::shared_ptr<const void> sourcePin;
        };

        struct TrackedBufferEntry {
            TrackedBufferStateSnapshot snapshot;
            uint32_t                   pending   = 0;
            bool                       destroyed = false;
        };

        struct TrackedImageEntry {
            TrackedImageStateSnapshot snapshot;
            uint32_t                  pending          = 0;
            uint32_t                  subresourceCount = 0;
            bool                      destroyed        = false;
        };

        class SlotRecording final : public RecordedFrame {
        public:
            const FrameGraphReceipt *GetGraphReceipt() const noexcept override
            {
                return hasReceipt ? &receipt : nullptr;
            }
            CompiledFrameIdentity GetIdentity() const noexcept override
            {
                return identity;
            }

            CompiledFrameIdentity                        identity;
            const void                                  *ownerState = nullptr;
            FrameGraphReceipt                            receipt;
            bool                                         hasReceipt = false;
            SubmitInfo                                   submission;
            std::vector<CounterPtr<RefObject>>           resources;
            std::shared_ptr<const void>                  payload;
            std::shared_ptr<const FrameGpuProfileReader> profile;
            FrameGraphTelemetry                          telemetry;
            std::shared_ptr<const uint8_t>               borrower;
            std::shared_ptr<const FrameStateChanges>     states;
            std::function<void()>                        onAccepted;
        };

        enum class SlotPhase : uint8_t { IDLE = 0, RECORDING, SUBMITTED };

        enum class TimelineTicketState : uint8_t {
            BEGUN = 0,
            SUBMITTED,
            DISCARDED,
            GPU_COMPLETE,
        };

        struct TimelineTicket {
            uint64_t            value = 0;
            TimelineTicketState state = TimelineTicketState::BEGUN;
        };

        struct RetiredRingBytes {
            uint64_t lastUsedValue  = 0;
            uint64_t allocatedBytes = 0;
        };

        // Persistent mapped linear ring reclaimed monotonically by context timeline value.
        struct PersistentRing {
            BufferPtr                     buffer;
            BufferHandle                  registeredHandle;
            uint8_t                      *mapped                = nullptr;
            uint64_t                      maxCapacity           = 0;
            uint64_t                      retiredAllocatedBytes = 0;
            uint64_t                      highWaterBytes        = 0;
            uint64_t                      lastUsedValue         = 0;
            uint64_t                      ringId                = 1;
            TimelineRingAllocator         allocator;
            std::vector<RetiredRingBytes> retiredBytes;

            uint64_t Capacity() const noexcept
            {
                return allocator.Capacity();
            }

            uint64_t InFlightBytes() const noexcept
            {
                return allocator.UsedBytes() + retiredAllocatedBytes;
            }

            void RecordRetiredCurrent()
            {
                const uint64_t used = allocator.UsedBytes();
                if (used == 0u) {
                    return;
                }
                retiredBytes.push_back(RetiredRingBytes{lastUsedValue, used});
                retiredAllocatedBytes += used;
            }

            void Reclaim(uint64_t completedValue) noexcept
            {
                allocator.Reclaim(completedValue);
                size_t writeIdx = 0u;
                for (size_t i = 0; i < retiredBytes.size(); ++i) {
                    if (retiredBytes[i].lastUsedValue <= completedValue) {
                        const uint64_t bytes  = retiredBytes[i].allocatedBytes;
                        retiredAllocatedBytes = retiredAllocatedBytes >= bytes ? (retiredAllocatedBytes - bytes) : 0u;
                    } else {
                        retiredBytes[writeIdx++] = retiredBytes[i];
                    }
                }
                retiredBytes.resize(writeIdx);
            }

            struct Checkpoint {
                TimelineRingAllocator allocator;
                uint64_t              highWaterBytes = 0;
                uint64_t              lastUsedValue  = 0;
            };

            Checkpoint SaveCheckpoint() const
            {
                return Checkpoint{allocator, highWaterBytes, lastUsedValue};
            }

            void RestoreCheckpoint(const Checkpoint &cp)
            {
                allocator      = cp.allocator;
                highWaterBytes = cp.highWaterBytes;
                lastUsedValue  = cp.lastUsedValue;
            }

            bool TryAllocateAndCommit(uint64_t size, uint64_t alignment, uint64_t timelineValue, TimelineRingAllocation &out) noexcept
            {
                if (!allocator.TryAllocate(size, alignment, out)) {
                    return false;
                }
                allocator.Commit(out.endOffset, timelineValue);
                const uint64_t totalInFlight = InFlightBytes();
                if (totalInFlight > highWaterBytes) {
                    highWaterBytes = totalInFlight;
                }
                if (timelineValue > lastUsedValue) {
                    lastUsedValue = timelineValue;
                }
                return true;
            }
        };

    } // namespace

    struct RhiFrameContextBase::State {
        struct Slot {
            FencePtr                           fence;
            uint64_t                           localGeneration    = 0;
            uint64_t                           generation         = 0;
            uint64_t                           timelineValue      = 0;
            uint32_t                           issued             = 0;
            SlotPhase                          phase              = SlotPhase::IDLE;
            SubmissionToken                    token;
            std::weak_ptr<const uint8_t>       borrower;
            std::unique_ptr<RecordedFrame>     retained;
            const RecordedFrame               *issuedRecording    = nullptr;
            const BackendCompiledFrame        *issuedPlan         = nullptr;
            CompiledFrameIdentity              issuedIdentity;
            std::optional<EncodingTicket>      ticket;
            FrameCollectResult                 encoded            = FramePending{};
            bool                               encodeCancelled    = false;
            bool                               reported           = false;
            bool                               usedForPlan        = false;
            uint64_t                           uploadPayloadBytes = 0;
            uint64_t                           uploadCopyBytes    = 0;
            uint32_t                           uploadRingGrowths  = 0;
            std::vector<PendingSurfacePresentInfo> pendingPresents;
            std::vector<PendingReadback>       pendingReadbacks;
        };

        State(RhiRenderBackendBase &backendIn, TimelineId timelineIn) noexcept
            : backend(backendIn), timelineId(timelineIn), contextTag(AllocateFrameContextTag())
        {
        }

        bool IsLost() const noexcept
        {
            return backend.IsDeviceLostFlag();
        }

        std::optional<FrameError> ValidateSlot(BackendFrameSlot slot, bool allowLost = false) const noexcept
        {
            if (!allowLost && IsLost()) {
                return MakeError(FrameErrorCode::DEVICE_LOST, "Render backend device lost");
            }
            if (!slot.IsValid()) {
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Frame slot is invalid");
            }
            if (UnpackSlotContextTag(slot.generation) != contextTag) {
                return MakeError(FrameErrorCode::WRONG_CONTEXT, "Frame slot belongs to a different IFrameContext");
            }
            if (slot.slot >= slots.size() || slots[slot.slot].generation != slot.generation) {
                return MakeError(FrameErrorCode::STALE_LEASE, "Frame slot generation is stale");
            }
            if (slots[slot.slot].phase != SlotPhase::RECORDING) {
                return MakeError(FrameErrorCode::INVALID_STATE, "Frame slot is not in recording state");
            }
            return std::nullopt;
        }

        std::optional<FrameError> ValidateCompileSlot(BackendFrameSlot slot) const noexcept
        {
            if (auto err = ValidateSlot(slot)) {
                return err;
            }
            const auto &s = slots[slot.slot];
            if ((s.issued && !s.usedForPlan) || (s.ticket && !s.encodeCancelled) || !s.borrower.expired()) {
                return MakeError(FrameErrorCode::INVALID_STATE, "Frame slot already has active compiled or encoding work");
            }
            return std::nullopt;
        }

        bool CanChangeTracking() const noexcept
        {
            if (IsLost()) {
                return false;
            }
            for (const auto &s : slots) {
                if (s.phase == SlotPhase::RECORDING &&
                    ((s.issued && !s.usedForPlan) || (s.ticket && !s.encodeCancelled) || !s.borrower.expired())) {
                    return false;
                }
            }
            return true;
        }

        void RecordTimelineTicketBegun(uint64_t value)
        {
            std::lock_guard lock(timelineTicketMutex);
            pendingTimeline.push_back(TimelineTicket{value, TimelineTicketState::BEGUN});
        }

        bool CanSubmitInOrder(uint64_t value) const noexcept
        {
            std::lock_guard lock(timelineTicketMutex);
            for (const auto &t : pendingTimeline) {
                if (t.value >= value) {
                    break;
                }
                if (t.state == TimelineTicketState::BEGUN) {
                    return false;
                }
            }
            return true;
        }

        bool AdvanceTimelineTicketsLocked() noexcept
        {
            uint64_t highest = 0u;
            while (!pendingTimeline.empty()) {
                const auto st = pendingTimeline.front().state;
                if (st == TimelineTicketState::GPU_COMPLETE || st == TimelineTicketState::DISCARDED) {
                    highest = std::max(highest, pendingTimeline.front().value);
                    pendingTimeline.pop_front();
                } else {
                    break;
                }
            }
            if (highest > 0u) {
                return backend.GetTimelineRegistry().AdvanceCompleted(timelineId, highest);
            }
            return false;
        }

        bool MarkTimelineTicketState(uint64_t value, TimelineTicketState newState) noexcept
        {
            bool advanced = false;
            {
                std::lock_guard lock(timelineTicketMutex);
                const TimelineTicketState effectiveState =
                    (newState == TimelineTicketState::SUBMITTED && value <= highestGpuCompleted) ? TimelineTicketState::GPU_COMPLETE : newState;
                for (auto &t : pendingTimeline) {
                    if (t.value == value) {
                        t.state = effectiveState;
                        break;
                    }
                }
                advanced = AdvanceTimelineTicketsLocked();
            }
            if (advanced) {
                InvokeCompletionNotify();
            }
            return advanced;
        }

        bool MarkGpuCompletedUpTo(uint64_t completedVal) noexcept
        {
            std::lock_guard lock(timelineTicketMutex);
            if (completedVal > highestGpuCompleted) {
                highestGpuCompleted = completedVal;
            }
            for (auto &t : pendingTimeline) {
                if (t.value <= highestGpuCompleted && t.state == TimelineTicketState::SUBMITTED) {
                    t.state = TimelineTicketState::GPU_COMPLETE;
                }
            }
            return AdvanceTimelineTicketsLocked();
        }

        void InvokeCompletionNotify() noexcept
        {
            std::function<void()> cb;
            {
                std::lock_guard lock(notifyMutex);
                cb = completionNotify;
            }
            if (cb) {
                cb();
            }
        }

        bool AllocateUploadRingBuffer(uint64_t bytes) noexcept
        {
            BackendBufferDesc desc{};
            desc.size   = bytes;
            desc.usage  = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::UNIFORM | BufferUsageFlagBit::STORAGE |
                          BufferUsageFlagBit::VERTEX | BufferUsageFlagBit::INDEX;
            desc.memory = MemoryType::CPU_TO_GPU;

            BufferPtr buffer(backend.GetDevice().CreateBuffer(desc));
            if (!buffer) {
                return false;
            }
            uint8_t *mapped = buffer->Map();
            if (!mapped) {
                return false;
            }
            auto registered = backend.RegisterInternalUploadBuffer(desc, buffer, mapped);
            if (std::holds_alternative<FrameError>(registered)) {
                buffer->UnMap();
                return false;
            }

            // Retire prior ring buffer safely after its last-used timeline value finishes.
            if (uploadRing.buffer) {
                uploadRing.RecordRetiredCurrent();
                BufferPtr    oldBuf    = std::move(uploadRing.buffer);
                BufferHandle oldHandle = uploadRing.registeredHandle;
                RetireSet    retire;
                if (uploadRing.lastUsedValue > 0u) {
                    retire.points.push_back(SyncPoint{timelineId, uploadRing.lastUsedValue});
                }
                RhiRenderBackendBase *backendPtr = &backend;
                backend.EnqueueRetire(std::move(retire), [backendPtr, oldHandle, oldBuf = std::move(oldBuf)]() mutable {
                    backendPtr->UnregisterInternalUploadBuffer(oldHandle);
                    if (oldBuf) {
                        oldBuf->UnMap();
                        oldBuf = {};
                    }
                });
            }

            uploadRing.buffer           = std::move(buffer);
            uploadRing.registeredHandle = std::get<BufferHandle>(registered);
            uploadRing.mapped           = mapped;
            uploadRing.allocator.Init(bytes);
            uploadRing.lastUsedValue    = 0u;
            ++uploadRing.ringId;
            return true;
        }

        bool EnsureReadbackRing(uint64_t initialBytes) noexcept
        {
            if (readbackRing.buffer) {
                return true;
            }
            const uint64_t bytes = std::max<uint64_t>(initialBytes, 4096u);
            Buffer::Descriptor desc{};
            desc.size   = bytes;
            desc.usage  = BufferUsageFlagBit::TRANSFER_DST;
            desc.memory = MemoryType::GPU_TO_CPU;
            BufferPtr buffer(backend.GetDevice().CreateBuffer(desc));
            if (!buffer) {
                return false;
            }
            uint8_t *mapped = buffer->Map();
            if (!mapped) {
                return false;
            }
            readbackRing.buffer      = std::move(buffer);
            readbackRing.mapped      = mapped;
            readbackRing.maxCapacity = bytes;
            readbackRing.allocator.Init(bytes);
            return true;
        }

        void PumpRetiringPresents() noexcept
        {
            if (retiringPresents.empty()) {
                return;
            }
            std::vector<PendingSurfacePresentInfo> stillPending;
            stillPending.reserve(retiringPresents.size());
            for (auto &entry : retiringPresents) {
                SwapChain *sc = entry.swapChainPin ? entry.swapChainPin->Get() : nullptr;
                if (!sc) {
                    continue;
                }
                if (!entry.abandoned && !entry.presented) {
                    PresentationResult pr{};
                    {
                        std::lock_guard glock(backend.GetGraphicsQueueMutex());
                        pr = sc->TryPresentFrame(entry.acquireSerial, true);
                    }
                    if (pr.status == PresentationStatus::BUSY) {
                        stillPending.push_back(std::move(entry));
                        continue;
                    }
                    if (pr.status == PresentationStatus::READY || pr.status == PresentationStatus::OUT_OF_DATE ||
                        pr.status == PresentationStatus::SURFACE_LOST) {
                        entry.presented = true;
                        backend.MarkPresentPresented(entry.surface, entry.acquireSerial);
                    } else {
                        if (pr.error.code == GpuErrorCode::DEVICE_LOST) {
                            backend.MarkDeviceLost();
                        }
                        const auto rr = sc->RetireFrame(entry.acquireSerial, true);
                        if (rr.status == FenceStatus::PENDING) {
                            entry.abandoned = true;
                            stillPending.push_back(std::move(entry));
                            continue;
                        }
                        backend.RetireSurfaceAcquire(entry.surface, entry.acquireSerial, entry.imageHandle);
                        continue;
                    }
                }
                const auto rr = sc->RetireFrame(entry.acquireSerial, entry.abandoned);
                if (rr.status == FenceStatus::PENDING) {
                    stillPending.push_back(std::move(entry));
                    continue;
                }
                if (rr.error.code == GpuErrorCode::DEVICE_LOST) {
                    backend.MarkDeviceLost();
                }
                backend.RetireSurfaceAcquire(entry.surface, entry.acquireSerial, entry.imageHandle);
            }
            retiringPresents.swap(stillPending);
        }

        // Cap readbackRing reclaim below the oldest slot whose CPU readback copy has not finished yet.
        uint64_t SafeReadbackReclaimValue(uint64_t completed) const noexcept
        {
            uint64_t safe = completed;
            for (const auto &s : slots) {
                if (!s.pendingReadbacks.empty() && s.timelineValue > 0u) {
                    safe = std::min(safe, s.timelineValue - 1u);
                }
            }
            return safe;
        }

        void FinalizeReadbacks(std::vector<PendingReadback> &pending, uint64_t serial, bool succeeded, const FrameError &error, bool keepPayload) noexcept
        {
            for (auto &rb : pending) {
                if (!keepPayload) {
                    continue;
                }
                CompletedReadback out;
                out.requestId       = rb.requestId;
                out.completedSerial = serial;
                out.succeeded       = succeeded;
                if (!succeeded) {
                    out.error = error;
                } else if (rb.staging && rb.payloadBytes > 0u) {
                    uint8_t *mapped       = rb.persistentPtr;
                    bool     mustUnmap    = false;
                    if (!mapped) {
                        mapped    = rb.staging->Map();
                        mustUnmap = (mapped != nullptr);
                    }
                    if (!mapped) {
                        out.succeeded = false;
                        out.error     = MakeError(FrameErrorCode::INVALID_STATE, "Failed to map completed readback staging buffer");
                    } else {
                        const uint64_t invalidBytes = rb.stagingBytes > 0u ? rb.stagingBytes : rb.payloadBytes;
                        rb.staging->InvalidateHostRange(rb.stagingOffset, invalidBytes);
                        out.payload.resize(static_cast<size_t>(rb.payloadBytes));
                        const uint8_t *base = mapped + rb.stagingOffset;
                        if (rb.kind == ReadbackKind::BUFFER || rb.tightRowBytes == rb.alignedRowBytes) {
                            std::memcpy(out.payload.data(), base, static_cast<size_t>(rb.payloadBytes));
                        } else {
                            uint8_t       *dst = out.payload.data();
                            const uint8_t *src = base;
                            for (uint32_t z = 0; z < rb.depthSlices; ++z) {
                                for (uint32_t row = 0; row < rb.rowCount; ++row) {
                                    std::memcpy(dst, src, static_cast<size_t>(rb.tightRowBytes));
                                    dst += rb.tightRowBytes;
                                    src += rb.alignedRowBytes;
                                }
                            }
                        }
                        if (mustUnmap) {
                            rb.staging->UnMap();
                        }
                    }
                }
                readyReadbacks.push_back(std::move(out));
            }
            pending.clear();
        }

        void ApplyTrackedCompletions(const SlotRecording &frame, uint64_t serial) noexcept
        {
            if (IsLost() || !frame.states) {
                return;
            }
            for (const auto &bc : frame.states->buffers) {
                const auto it = trackedBuffers.find(bc.handle);
                if (it == trackedBuffers.end()) {
                    continue;
                }
                auto &tracked = it->second;
                if (tracked.pending > 0u) {
                    --tracked.pending;
                }
                if (serial > tracked.snapshot.completedSerial) {
                    tracked.snapshot.completed       = bc.final;
                    tracked.snapshot.completedSerial = serial;
                }
                if (tracked.pending == 0u && tracked.snapshot.acceptedSerial == tracked.snapshot.completedSerial &&
                    (tracked.destroyed || !backend.GetBufferDesc(bc.handle).has_value())) {
                    trackedBuffers.erase(it);
                }
            }
            for (const auto &ic : frame.states->images) {
                const auto it = trackedImages.find(ic.handle);
                if (it == trackedImages.end()) {
                    continue;
                }
                auto &tracked = it->second;
                if (tracked.pending > 0u) {
                    --tracked.pending;
                }
                if (serial > tracked.snapshot.completedSerial) {
                    tracked.snapshot.completed         = ic.final;
                    tracked.snapshot.completedContents = ic.contents;
                    tracked.snapshot.completedSerial   = serial;
                }
                if (tracked.pending == 0u && tracked.snapshot.acceptedSerial == tracked.snapshot.completedSerial &&
                    (tracked.destroyed || !backend.GetImageDesc(ic.handle).has_value())) {
                    trackedImageSubresources -= tracked.subresourceCount;
                    trackedImages.erase(it);
                }
            }
        }

        void PruneDestroyedTracked() noexcept
        {
            for (auto it = trackedBuffers.begin(); it != trackedBuffers.end();) {
                const auto &tracked = it->second;
                const bool  idle    = (tracked.pending == 0u && tracked.snapshot.acceptedSerial == tracked.snapshot.completedSerial);
                if (idle && (tracked.destroyed || !backend.GetBufferDesc(it->first).has_value())) {
                    it = trackedBuffers.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto it = trackedImages.begin(); it != trackedImages.end();) {
                const auto &tracked = it->second;
                const bool  idle    = (tracked.pending == 0u && tracked.snapshot.acceptedSerial == tracked.snapshot.completedSerial);
                if (idle && (tracked.destroyed || !backend.GetImageDesc(it->first).has_value())) {
                    trackedImageSubresources -= tracked.subresourceCount;
                    it = trackedImages.erase(it);
                } else {
                    ++it;
                }
            }
        }

        RhiRenderBackendBase                                                      &backend;
        TimelineId                                                                 timelineId = INVALID_TIMELINE_ID;
        uint16_t                                                                   contextTag = 0;
        FrameContextInit                                                           initInfo;
        Queue                                                                     *graphicsQueue = nullptr;
        bool                                                                       shutDown      = false;
        uint32_t                                                                   cursor        = 0;
        uint64_t                                                                   recordingId   = 0;
        uint64_t                                                                   sessionId     = 0;
        std::vector<Slot>                                                          slots;
        PersistentRing                                                             uploadRing;
        PersistentRing                                                             readbackRing;
        std::unordered_map<BufferHandle, TrackedBufferEntry, BackendHandleHash<BufferHandleTag>> trackedBuffers;
        std::unordered_map<ImageHandle, TrackedImageEntry, BackendHandleHash<ImageHandleTag>>    trackedImages;
        uint32_t                                                                   trackedImageSubresources = 0;
        std::vector<PendingSurfacePresentInfo>                                     retiringPresents;
        std::vector<CompletedReadback>                                             readyReadbacks;

        mutable std::mutex         timelineTicketMutex;
        std::deque<TimelineTicket> pendingTimeline;
        uint64_t                   highestGpuCompleted = 0;

        mutable std::mutex    notifyMutex;
        std::function<void()> completionNotify;
    };

    RhiFrameContextBase::RhiFrameContextBase(RhiRenderBackendBase &backend, TimelineId timelineId) noexcept
        : state(std::make_unique<State>(backend, timelineId))
    {
    }

    RhiFrameContextBase::~RhiFrameContextBase()
    {
        ShutdownContext();
    }

    bool RhiFrameContextBase::InitBase(const FrameContextInit &init) noexcept
    {
        if (ValidateFrameContextInit(init).has_value()) {
            return false;
        }
        Queue *graphics = state->backend.GetDevice().GetQueue(QueueType::GRAPHICS);
        if (!graphics) {
            return false;
        }
        state->initInfo      = init;
        state->graphicsQueue = graphics;

        state->slots.resize(init.inflightFrames);
        for (uint32_t i = 0; i < init.inflightFrames; ++i) {
            state->slots[i].fence = FencePtr(state->backend.GetDevice().CreateFence({true}));
            if (!state->slots[i].fence) {
                return false;
            }
        }

        const uint64_t initialUpload  = std::min<uint64_t>(init.uploadRingBytes, init.maxUploadBytes);
        state->uploadRing.maxCapacity = init.maxUploadBytes;
        if (!state->AllocateUploadRingBuffer(initialUpload)) {
            return false;
        }

        if (!InitContext(init)) {
            return false;
        }
        if (init.gpuProfiling) {
            (void)OnSetGpuProfilingEnabled(true);
        }
        return true;
    }

    void RhiFrameContextBase::ShutdownContext() noexcept
    {
        if (!state || state->shutDown) {
            return;
        }
        state->shutDown = true;

        WaitIdle();
        OnShutdownContext();

        // Retire any remaining presents and release slot GPU objects before unregistering timeline.
        for (auto &slot : state->slots) {
            for (auto &p : slot.pendingPresents) {
                state->retiringPresents.push_back(std::move(p));
            }
            slot.pendingPresents.clear();
            slot.pendingReadbacks.clear();
            slot.retained.reset();
            slot.issuedRecording = nullptr;
            slot.issuedPlan      = nullptr;
            slot.ticket.reset();
            slot.encoded         = FramePending{};
            slot.encodeCancelled = false;
            slot.fence           = {};
        }
        // Abandon unpresented frames during teardown instead of presenting to a closing surface.
        for (auto &entry : state->retiringPresents) {
            if (!entry.presented) {
                entry.abandoned = true;
            }
        }
        state->PumpRetiringPresents();
        if (!state->retiringPresents.empty() && state->graphicsQueue) {
            {
                std::lock_guard glock(state->backend.GetGraphicsQueueMutex());
                state->graphicsQueue->WaitIdle();
            }
            state->PumpRetiringPresents();
        }
        state->retiringPresents.clear();
        state->slots.clear();
        state->trackedBuffers.clear();
        state->trackedImages.clear();
        state->trackedImageSubresources = 0u;
        state->readyReadbacks.clear();

        if (state->uploadRing.buffer) {
            state->backend.UnregisterInternalUploadBuffer(state->uploadRing.registeredHandle);
            state->uploadRing.buffer->UnMap();
            state->uploadRing.buffer = {};
            state->uploadRing.mapped = nullptr;
        }
        if (state->readbackRing.buffer) {
            state->readbackRing.buffer->UnMap();
            state->readbackRing.buffer = {};
            state->readbackRing.mapped = nullptr;
        }

        std::function<void()> droppedNotify;
        {
            std::lock_guard lock(state->notifyMutex);
            droppedNotify = std::move(state->completionNotify);
        }
        droppedNotify = {};

        state->backend.ReleaseFrameContext(state->timelineId);
    }

    BeginBackendSlotResult RhiFrameContextBase::BeginSlot() noexcept
    {
        if (state->IsLost()) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }

        state->PumpRetiringPresents();
        const uint64_t completed = CompletedValue();
        state->uploadRing.Reclaim(completed);
        state->readbackRing.Reclaim(state->SafeReadbackReclaimValue(completed));

        for (uint32_t offset = 0; offset < state->slots.size(); ++offset) {
            const uint32_t index = (state->cursor + offset) % static_cast<uint32_t>(state->slots.size());
            auto          &slot  = state->slots[index];
            if (slot.phase != SlotPhase::IDLE || slot.localGeneration == kMaxLocalSlotGeneration) {
                continue;
            }
            auto resetRes = OnResetSlotResources(index);
            if (auto *error = std::get_if<FrameError>(&resetRes)) {
                ObserveFailure(*error);
                return std::move(*error);
            }

            const uint64_t nextValue = state->backend.GetTimelineRegistry().AllocateValue(state->timelineId);
            if (nextValue == 0u) {
                return MakeError(FrameErrorCode::INVALID_STATE, "Failed to allocate context timeline value");
            }
            state->RecordTimelineTicketBegun(nextValue);

            ++slot.localGeneration;
            slot.generation         = PackSlotGeneration(state->contextTag, slot.localGeneration);
            slot.timelineValue      = nextValue;
            slot.issuedRecording    = nullptr;
            slot.issuedPlan         = nullptr;
            slot.issuedIdentity     = {};
            slot.phase              = SlotPhase::RECORDING;
            slot.issued             = 0u;
            slot.reported           = false;
            slot.usedForPlan        = false;
            slot.uploadPayloadBytes = 0u;
            slot.uploadCopyBytes    = 0u;
            slot.uploadRingGrowths  = 0u;
            slot.ticket.reset();
            slot.encoded         = FramePending{};
            slot.encodeCancelled = false;
            state->cursor        = (index + 1u) % static_cast<uint32_t>(state->slots.size());
            return BackendFrameSlot{index, slot.generation};
        }

        if (std::all_of(state->slots.begin(), state->slots.end(),
                        [](const auto &slot) { return slot.localGeneration == kMaxLocalSlotGeneration; })) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Frame slot generations exhausted");
        }
        return FrameBusy{};
    }

    std::variant<FrameError, BackendUploadSlice>
    RhiFrameContextBase::AllocateFrameUpload(BackendFrameSlot slot, uint64_t size, uint64_t alignment) noexcept
    {
        if (auto err = state->ValidateCompileSlot(slot)) {
            return std::move(*err);
        }
        if (size == 0u || !IsPowerOfTwoU64(alignment)) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Upload allocation requires nonzero size and power-of-two alignment");
        }

        const uint64_t completed = CompletedValue();
        state->uploadRing.Reclaim(completed);
        const uint64_t inFlight = state->uploadRing.InFlightBytes();
        if (inFlight >= state->uploadRing.maxCapacity || size > state->uploadRing.maxCapacity - inFlight) {
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Upload allocation exceeds context maxUploadBytes");
        }

        const uint64_t slotValue = state->slots[slot.slot].timelineValue;
        TimelineRingAllocation alloc{};
        if (!state->uploadRing.TryAllocateAndCommit(size, alignment, slotValue, alloc)) {
            const uint64_t cap         = state->uploadRing.Capacity();
            const uint64_t maxCap      = state->uploadRing.maxCapacity;
            const uint64_t doubled     = (cap > UINT64_MAX / 2u) ? maxCap : (cap * 2u);
            const uint64_t alignedSize = AlignUpU64(size, 4096u);
            const uint64_t minDesired  = (alignedSize <= maxCap) ? alignedSize : size;
            const uint64_t desired     = std::min<uint64_t>(std::max<uint64_t>(doubled, minDesired), maxCap);
            if (desired <= cap || desired < size) {
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Per-context persistent upload ring exhausted");
            }
            if (!state->AllocateUploadRingBuffer(desired)) {
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Failed to grow per-context upload ring");
            }
            ++state->slots[slot.slot].uploadRingGrowths;
            if (!state->uploadRing.TryAllocateAndCommit(size, alignment, slotValue, alloc)) {
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Upload alignment exceeds grown upload ring capacity");
            }
        }

        state->slots[slot.slot].uploadPayloadBytes += size;
        state->slots[slot.slot].uploadCopyBytes += size;
        return BackendUploadSlice{state->uploadRing.registeredHandle, state->uploadRing.mapped + alloc.offset, alloc.offset, size,
                                  state->uploadRing.ringId};
    }

    FrameCompileResult RhiFrameContextBase::Compile(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph) noexcept
    {
        if (!graph) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "FrozenFrameGraph is null");
        }
        if (auto err = state->ValidateCompileSlot(slot)) {
            return std::move(*err);
        }

        auto analyzed = AnalyzeFrameGraph(*graph);
        if (auto *err = std::get_if<FrameError>(&analyzed)) {
            return std::move(*err);
        }
        const auto &analysis = std::get<FrameGraphAnalysis>(analyzed);
        if (analysis.livePasses.empty() && analysis.usedBuffers.empty() && analysis.usedImages.empty()) {
            return FrameNoWork{};
        }

        // Enforce unified depth/stencil MSAA resolve capability contract across all backends.
        const auto &caps = state->backend.GetCapabilities();
        const auto &data = graph->GetData();
        for (const uint32_t passIndex : analysis.livePasses) {
            if (const auto *raster = std::get_if<FrameRasterPass>(&data.passes[passIndex])) {
                if (raster->depth && raster->depth->resolve.has_value()) {
                    if (!caps.supportsDepthStencilResolve ||
                        !IsDepthResolveModeSupported(raster->depth->resolve->mode, caps.supportedDepthResolveModeMask)) {
                        return MakeError(FrameErrorCode::UNSUPPORTED, "Depth/stencil MSAA resolve is not supported by this backend");
                    }
                }
            }
        }

        auto &s = state->slots[slot.slot];
        if (s.ticket && s.encodeCancelled) {
            s.ticket.reset();
            s.encoded         = FramePending{};
            s.encodeCancelled = false;
        }
        if (s.usedForPlan) {
            s.issued = 0u;
        }

        ResolvedFrameGraphHandles resolved;
        if (auto err = state->backend.ResolveGraphHandles(*graph, analysis, state->timelineId, resolved)) {
            return std::move(*err);
        }

        OnBeginCompileTransaction(slot);
        auto compiledResult = OnCompileGraph(slot, std::move(graph), resolved, analysis);
        if (auto *error = std::get_if<FrameError>(&compiledResult)) {
            ObserveFailure(*error);
            if (auto failure = OnRollbackCompileTransaction(slot); failure && !IsDeviceLostError(*error)) {
                return std::move(*failure);
            }
            return std::move(*error);
        }
        if (std::holds_alternative<FrameNoWork>(compiledResult)) {
            if (auto failure = OnRollbackCompileTransaction(slot)) {
                return std::move(*failure);
            }
            return FrameNoWork{};
        }

        auto                      compiled = std::move(std::get<BackendCompilePlan>(compiledResult));
        std::optional<FrameError> reserveError;
        if (auto err = state->ValidateCompileSlot(slot)) {
            reserveError = std::move(*err);
        } else if (!compiled.graph || !compiled.graph->GetId() || state->recordingId == UINT64_MAX ||
                   compiled.imageContents.size() != compiled.graph->GetData().images.size()) {
            reserveError = MakeError(FrameErrorCode::INVALID_STATE, "Compiled plan metadata is inconsistent");
        } else {
            std::shared_ptr<FrameStateChanges> changes;
            if (!state->trackedBuffers.empty() || !state->trackedImages.empty()) {
                changes          = std::make_shared<FrameStateChanges>();
                const auto &gdat = compiled.graph->GetData();
                for (size_t i = 0; i < compiled.resources->buffers.size() && !reserveError; ++i) {
                    if (!compiled.resources->buffers[i] || gdat.buffers[i].transient) {
                        continue;
                    }
                    const auto it = state->trackedBuffers.find(gdat.buffers[i].buffer);
                    if (it == state->trackedBuffers.end()) {
                        continue;
                    }
                    if (it->second.snapshot.accepted != gdat.buffers[i].initial) {
                        reserveError = MakeError(FrameErrorCode::INVALID_STATE, "Buffer initial state differs from accepted queue state");
                        break;
                    }
                    changes->buffers.push_back({gdat.buffers[i].buffer, gdat.buffers[i].final});
                }
                for (size_t i = 0; i < compiled.resources->images.size() && !reserveError; ++i) {
                    if (!compiled.resources->images[i] || gdat.images[i].transient) {
                        continue;
                    }
                    const ImageHandle imgHandle = gdat.images[i].image;
                    const auto        it        = state->trackedImages.find(imgHandle);
                    if (it == state->trackedImages.end()) {
                        continue;
                    }
                    if (it->second.snapshot.acceptedContents) {
                        const auto requested = ResolveInitializedImageContents(gdat.images[i]);
                        if (const auto *err = std::get_if<FrameError>(&requested)) {
                            reserveError = *err;
                            break;
                        }
                        const auto &accepted = *it->second.snapshot.acceptedContents;
                        for (const auto range : std::get<ResolvedImageContents>(requested).ranges) {
                            const auto containing = std::lower_bound(accepted.begin(), accepted.end(), range.begin,
                                                                     [](const auto span, uint64_t start) { return span.end <= start; });
                            if (containing == accepted.end() || containing->begin > range.begin || containing->end < range.end) {
                                reserveError = MakeError(FrameErrorCode::INVALID_STATE, "Image initialized contents exceed accepted queue contents");
                                break;
                            }
                        }
                        if (reserveError) {
                            break;
                        }
                    }
                    if (!compiled.imageContents[i] || it->second.snapshot.accepted != gdat.images[i].initial) {
                        reserveError = MakeError(FrameErrorCode::INVALID_STATE, "Image initial state differs from accepted queue state");
                        break;
                    }
                    changes->images.push_back({imgHandle, gdat.images[i].final, compiled.imageContents[i]});
                }
            }

            if (!reserveError) {
                FramePlanLease lease{
                    {slot, compiled.graph->GetId(), ++state->recordingId}, std::make_shared<const uint8_t>(0), std::move(changes), state.get()};
                s.issuedRecording     = nullptr;
                s.borrower            = lease.borrower;
                s.usedForPlan         = true;
                *compiled.reservation = std::move(lease);
                compiled.plan->SetOwnerToken(state.get());
                s.issuedPlan          = compiled.plan.get();
                s.issuedIdentity      = compiled.plan->GetIdentity();
                return std::move(compiled.plan);
            }
        }

        if (auto failure = OnRollbackCompileTransaction(slot)) {
            return std::move(*failure);
        }
        return std::move(*reserveError);
    }

    FrameDispatchResult RhiFrameContextBase::Dispatch(std::unique_ptr<BackendCompiledFrame> &compiled, const RenderWorkerPool *workerPool) noexcept
    {
        if (!compiled) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Compiled frame is null");
        }
        if (compiled->GetOwnerToken() != state.get()) {
            return MakeError(FrameErrorCode::WRONG_CONTEXT, "Compiled frame belongs to a different IFrameContext");
        }
        if (state->IsLost()) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }
        if (auto err = state->ValidateSlot(compiled->GetIdentity().slot)) {
            return std::move(*err);
        }
        return OnDispatchEncode(compiled, workerPool);
    }

    FrameCollectResult RhiFrameContextBase::TryCollect(const EncodingTicket &ticket) noexcept
    {
        if (auto err = state->ValidateSlot(ticket.frame.slot, /*allowLost=*/true)) {
            return std::move(*err);
        }
        return OnPollEncode(ticket);
    }

    FrameOperationResult RhiFrameContextBase::Cancel(const EncodingTicket &ticket) noexcept
    {
        if (auto err = state->ValidateSlot(ticket.frame.slot, /*allowLost=*/true)) {
            return std::move(*err);
        }
        auto res = OnCancelEncode(ticket);
        if (std::holds_alternative<FrameOperationComplete>(res) && ticket.frame.slot.slot < state->slots.size()) {
            auto &s = state->slots[ticket.frame.slot.slot];
            if (s.ticket && *s.ticket == ticket) {
                s.encodeCancelled = true;
                s.issued          = 0u;
            }
        }
        return res;
    }

    FrameOperationResult RhiFrameContextBase::Discard(BackendFrameSlot slot) noexcept
    {
        if (auto err = state->ValidateSlot(slot, /*allowLost=*/true)) {
            return std::move(*err);
        }
        auto &s = state->slots[slot.slot];
        if (!s.borrower.expired() || (s.ticket && !s.encodeCancelled)) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Cannot discard slot while compiled plan or encoding is active");
        }
        if (s.ticket && s.encodeCancelled) {
            s.ticket.reset();
            s.encoded         = FramePending{};
            s.encodeCancelled = false;
            s.issued          = 0u;
        }
        s.issuedRecording = nullptr;
        s.issuedPlan      = nullptr;
        s.issuedIdentity  = {};
        s.phase           = SlotPhase::IDLE;
        (void)state->MarkTimelineTicketState(s.timelineValue, TimelineTicketState::DISCARDED);
        return FrameOperationComplete{};
    }

    FrameSubmitResult RhiFrameContextBase::Submit(std::unique_ptr<RecordedFrame>     &recorded,
                                                  std::span<const SurfacePresentItem> presents,
                                                  std::span<const ReadbackRequest>    readbacks) noexcept
    {
        if (!recorded) {
            return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "RecordedFrame is null")};
        }
        if (recorded->GetOwnerToken() != state.get()) {
            return SubmissionRejected{MakeError(FrameErrorCode::WRONG_CONTEXT, "RecordedFrame belongs to a different IFrameContext")};
        }
        if (state->IsLost()) {
            return SubmissionRejected{MakeError(FrameErrorCode::DEVICE_LOST, "Device lost")};
        }

        const auto identity = recorded->GetIdentity();
        if (auto err = state->ValidateSlot(identity.slot)) {
            return SubmissionRejected{std::move(*err)};
        }

        auto &slot = state->slots[identity.slot.slot];
        if (recorded.get() != slot.issuedRecording || slot.borrower.expired()) {
            return SubmissionRejected{MakeError(FrameErrorCode::INVALID_STATE, "RecordedFrame does not match active slot")};
        }
        auto *frame = static_cast<SlotRecording *>(recorded.get());
        if (frame->ownerState != state.get()) {
            return SubmissionRejected{MakeError(FrameErrorCode::WRONG_CONTEXT, "RecordedFrame belongs to a different IFrameContext")};
        }
        if (slot.borrower.lock() != frame->borrower) {
            return SubmissionRejected{MakeError(FrameErrorCode::INVALID_STATE, "RecordedFrame borrower mismatch")};
        }
        if (!state->CanSubmitInOrder(slot.timelineValue)) {
            return SubmissionRejected{MakeError(FrameErrorCode::INVALID_STATE, "Frames must be submitted in ascending BeginSlot order")};
        }

        // 1. Validate surface presents and collect acquire/render semaphores.
        std::vector<SwapChain *>              presentSwapChains;
        std::vector<uint64_t>                 presentSerials;
        std::vector<PendingSurfacePresentInfo> pendingPresents;
        std::vector<SemaphoreSubmitInfo>      presentWaits;
        std::vector<SemaphoreSubmitInfo>      presentSignals;
        const FrozenFrameGraph               *receiptGraph = (frame->hasReceipt && frame->receipt.graph) ? frame->receipt.graph.get() : nullptr;
        if (auto err = state->backend.ValidateAndCollectPresents(
                receiptGraph, presents, state->timelineId, presentSwapChains, presentSerials, pendingPresents, presentWaits, presentSignals)) {
            return SubmissionRejected{std::move(*err)};
        }

        // 2. Validate and prepare readbacks (P1-6: tracked fallback, lcm(256, blockSize), TRANSFER_SRC, overflow guards).
        struct PreparedReadback {
            ReadbackRequest   req;
            BufferPtr         srcBuffer;
            FrameImageBacking srcImage;
            BackendImageDesc  imgDesc;
            CopyBufferState   knownBufferState = CopyBufferState::COPY_DESTINATION;
            ImageLayout       knownLayout      = ImageLayout::TRANSFER_SRC;
            bool              hasKnownState    = false;
            AspectFlags       imageAspect      = AspectFlagBit::COLOR_BIT;
            uint32_t          elementBytes     = 0u;
            uint64_t          copySrcOffset    = 0u;
            uint64_t          copyLeadBytes    = 0u;
            bool              needsGpuCopy     = true;
            uint64_t          stagingBytes     = 0;
            PendingReadback   pending;
        };
        std::vector<PreparedReadback> preparedReadbacks;
        bool                          anyNeedsGpuCopy = false;
        if (!readbacks.empty()) {
            preparedReadbacks.reserve(readbacks.size());
            for (const auto &req : readbacks) {
                if (req.kind >= ReadbackKind::END) {
                    return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid readback kind")};
                }
                PreparedReadback prep{};
                prep.req               = req;
                prep.pending.requestId = req.requestId;
                prep.pending.kind      = req.kind;
                if (req.kind == ReadbackKind::BUFFER) {
                    BackendBufferDesc bufDesc{};
                    BufferPtr         nativeBuf;
                    if (auto err = state->backend.LookupBufferForReadback(req.buffer, bufDesc, nativeBuf)) {
                        return SubmissionRejected{std::move(*err)};
                    }
                    if (!req.size || req.offset > bufDesc.size || req.size > bufDesc.size - req.offset) {
                        return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Buffer readback range exceeds buffer bounds")};
                    }
                    prep.srcBuffer               = std::move(nativeBuf);
                    prep.pending.payloadBytes    = req.size;
                    prep.pending.stagingBytes    = req.size;
                    prep.pending.tightRowBytes   = req.size;
                    prep.pending.alignedRowBytes = req.size;
                    prep.pending.rowCount        = 1u;
                    prep.pending.depthSlices     = 1u;
                    prep.stagingBytes            = req.size;
                    if (bufDesc.memory == MemoryType::GPU_TO_CPU || bufDesc.memory == MemoryType::CPU_ONLY) {
                        prep.needsGpuCopy          = false;
                        prep.pending.staging       = prep.srcBuffer;
                        prep.pending.stagingOffset = req.offset;
                    } else {
                        if (!bufDesc.usage.TestBit(BufferUsageFlagBit::TRANSFER_SRC)) {
                            return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "GPU buffer readback requires TRANSFER_SRC usage")};
                        }
                        const uint64_t copyAlign  = std::max<uint64_t>(1u, BufferReadbackCopyAlignment());
                        const uint64_t alignedSrc = (req.offset / copyAlign) * copyAlign;
                        const uint64_t lead       = req.offset - alignedSrc;
                        if (lead > UINT64_MAX - req.size) {
                            return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Buffer readback aligned range overflow")};
                        }
                        const uint64_t alignedCopyBytes = AlignUpU64(req.size + lead, copyAlign);
                        if (alignedCopyBytes == UINT64_MAX || alignedCopyBytes > UINT64_MAX - alignedSrc) {
                            return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Buffer readback aligned byte size overflow")};
                        }
                        prep.copySrcOffset = alignedSrc;
                        prep.copyLeadBytes = lead;
                        prep.stagingBytes  = alignedCopyBytes;
                        prep.needsGpuCopy  = true;
                        anyNeedsGpuCopy    = true;
                        bool foundInGraph  = false;
                        if (receiptGraph) {
                            for (const auto &gBuf : receiptGraph->GetData().buffers) {
                                if (!gBuf.transient && gBuf.buffer == req.buffer) {
                                    prep.knownBufferState = gBuf.final;
                                    prep.hasKnownState    = true;
                                    foundInGraph          = true;
                                    break;
                                }
                            }
                        }
                        if (!foundInGraph) {
                            if (const auto it = state->trackedBuffers.find(req.buffer); it != state->trackedBuffers.end() && !it->second.destroyed) {
                                prep.knownBufferState = it->second.snapshot.accepted;
                                prep.hasKnownState    = true;
                            }
                        }
                    }
                } else {
                    BackendImageDesc  imgDesc{};
                    FrameImageBacking backing;
                    if (auto err = state->backend.LookupImageForReadback(req.image, imgDesc, backing)) {
                        return SubmissionRejected{std::move(*err)};
                    }
                    if (!imgDesc.usage.TestBit(ImageUsageFlagBit::TRANSFER_SRC)) {
                        return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image readback requires TRANSFER_SRC usage")};
                    }
                    if (imgDesc.samples != SampleCount::X1) {
                        return SubmissionRejected{MakeError(FrameErrorCode::UNSUPPORTED, "Image readback does not support multisampled images")};
                    }
                    const uint32_t mip    = req.subRange.baseLevel;
                    const uint32_t layer  = req.subRange.baseLayer;
                    const uint32_t levels = req.subRange.levels ? req.subRange.levels : 1u;
                    const uint32_t layers = req.subRange.layers ? req.subRange.layers : 1u;
                    if (levels != 1u || layers != 1u || mip >= imgDesc.mipLevels || layer >= imgDesc.arrayLayers) {
                        return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image readback subresource out of bounds")};
                    }
                    const uint32_t mipW = std::max(1u, imgDesc.extent.width >> mip);
                    const uint32_t mipH = std::max(1u, imgDesc.extent.height >> mip);
                    const uint32_t mipD = std::max(1u, imgDesc.extent.depth >> mip);
                    Extent3D       ext  = req.extent;
                    if (!ext.width && !ext.height && !ext.depth) {
                        ext = {mipW, mipH, mipD};
                    }
                    if (!ext.width || !ext.height || !ext.depth || ext.width > mipW || ext.height > mipH || ext.depth > mipD) {
                        return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image readback extent exceeds mip bounds")};
                    }
                    const auto    &fmt = GetImageFormatInfo(imgDesc.format);
                    const uint32_t bw  = std::max(1u, fmt.blockWidth);
                    const uint32_t bh  = std::max(1u, fmt.blockHeight);
                    if (!fmt.blockSize) {
                        return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image format has zero block size")};
                    }
                    if ((bw > 1u && ext.width != mipW && (ext.width % bw) != 0u) ||
                        (bh > 1u && ext.height != mipH && (ext.height % bh) != 0u)) {
                        return SubmissionRejected{
                            MakeError(FrameErrorCode::INVALID_ARGUMENT, "Partial compressed image readback extent must be block-aligned")};
                    }
                    AspectFlags copyAspect{};
                    uint32_t    elementBytes = fmt.blockSize;
                    if (fmt.hasDepth || fmt.hasStencil) {
                        const AspectFlags requested = req.subRange.aspectMask;
                        if (!requested) {
                            copyAspect = fmt.hasDepth ? AspectFlagBit::DEPTH_BIT : AspectFlagBit::STENCIL_BIT;
                        } else if (requested == AspectFlags(AspectFlagBit::DEPTH_BIT) && fmt.hasDepth) {
                            copyAspect = AspectFlagBit::DEPTH_BIT;
                        } else if (requested == AspectFlags(AspectFlagBit::STENCIL_BIT) && fmt.hasStencil) {
                            copyAspect = AspectFlagBit::STENCIL_BIT;
                        } else {
                            return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT,
                                                                "Depth/stencil image readback requires a single valid depth or stencil aspect")};
                        }
                        if (copyAspect == AspectFlags(AspectFlagBit::STENCIL_BIT)) {
                            elementBytes = 1u;
                        } else if (fmt.hasDepth && fmt.hasStencil) {
                            elementBytes = 4u;
                        }
                    } else {
                        if (req.subRange.aspectMask && req.subRange.aspectMask != AspectFlags(AspectFlagBit::COLOR_BIT)) {
                            return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Color image readback requires COLOR_BIT aspect")};
                        }
                        copyAspect = AspectFlagBit::COLOR_BIT;
                    }
                    const uint64_t bx       = (static_cast<uint64_t>(ext.width) + bw - 1u) / bw;
                    const uint64_t by       = (static_cast<uint64_t>(ext.height) + bh - 1u) / bh;
                    uint64_t       tightRow = 0u;
                    if (!CheckedMulU64(bx, elementBytes, tightRow)) {
                        return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image readback row size overflow")};
                    }
                    const uint64_t rowAlign = LcmU64(256u, elementBytes);
                    if (rowAlign == 0u || rowAlign == UINT64_MAX) {
                        return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image readback row alignment overflow")};
                    }
                    const uint64_t alignedRow = AlignUpU64(tightRow, rowAlign);
                    if (alignedRow == UINT64_MAX) {
                        return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image readback aligned row size overflow")};
                    }
                    uint64_t totalRows    = 0u;
                    uint64_t payloadBytes = 0u;
                    uint64_t stagingBytes = 0u;
                    if (!CheckedMulU64(by, ext.depth, totalRows) || !CheckedMulU64(tightRow, totalRows, payloadBytes) ||
                        !CheckedMulU64(alignedRow, totalRows, stagingBytes)) {
                        return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image readback byte size overflow")};
                    }
                    prep.req.extent              = ext;
                    prep.srcImage                = std::move(backing);
                    prep.imgDesc                 = imgDesc;
                    prep.imageAspect             = copyAspect;
                    prep.elementBytes            = elementBytes;
                    prep.needsGpuCopy            = true;
                    anyNeedsGpuCopy              = true;
                    prep.stagingBytes            = stagingBytes;
                    prep.pending.tightRowBytes   = tightRow;
                    prep.pending.alignedRowBytes = alignedRow;
                    prep.pending.rowCount        = static_cast<uint32_t>(by);
                    prep.pending.depthSlices     = ext.depth;
                    prep.pending.payloadBytes    = payloadBytes;
                    prep.pending.stagingBytes    = stagingBytes;
                    prep.pending.sourcePin       = prep.srcImage.pin;

                    bool foundInGraph = false;
                    if (receiptGraph) {
                        for (const auto &gImg : receiptGraph->GetData().images) {
                            if (!gImg.transient && gImg.image == req.image) {
                                prep.knownLayout   = gImg.final.At(layer * imgDesc.mipLevels + mip);
                                prep.hasKnownState = true;
                                foundInGraph       = true;
                                break;
                            }
                        }
                    }
                    if (!foundInGraph) {
                        if (const auto it = state->trackedImages.find(req.image); it != state->trackedImages.end() && !it->second.destroyed) {
                            prep.knownLayout   = it->second.snapshot.accepted.At(layer * imgDesc.mipLevels + mip);
                            prep.hasKnownState = true;
                        }
                    }
                }
                preparedReadbacks.push_back(std::move(prep));
            }
        }

        // Allocate staging from persistent readback ring (or overflow buffer) and delegate GPU copies to backend.
        std::vector<PendingReadback>       slotReadbacks;
        std::vector<CounterPtr<RefObject>> extraPins;
        CommandBufferPtr                   tailReadbackCmd = nullptr;
        PersistentRing::Checkpoint         readbackCheckpoint{};
        bool                               hasReadbackCheckpoint = false;
        if (!preparedReadbacks.empty()) {
            slotReadbacks.reserve(preparedReadbacks.size());
            if (anyNeedsGpuCopy) {
                state->readbackRing.Reclaim(state->SafeReadbackReclaimValue(CompletedValue()));
                const bool hasRing    = state->EnsureReadbackRing(state->initInfo.readbackRingBytes);
                readbackCheckpoint    = state->readbackRing.SaveCheckpoint();
                hasReadbackCheckpoint = true;
                for (auto &prep : preparedReadbacks) {
                    if (!prep.needsGpuCopy) {
                        continue;
                    }
                    const uint64_t ringAlign = (prep.req.kind == ReadbackKind::IMAGE) ? 512u : 256u;
                    const uint64_t dstAlign  = (prep.req.kind == ReadbackKind::IMAGE && prep.elementBytes > 0u)
                                                   ? LcmU64(512u, prep.elementBytes)
                                                   : ringAlign;
                    const uint64_t extraPad  = (dstAlign > ringAlign && dstAlign != UINT64_MAX) ? (dstAlign - ringAlign) : 0u;
                    uint64_t       ringReq   = 0u;
                    if (hasRing && prep.stagingBytes > 0u && dstAlign > 0u && dstAlign != UINT64_MAX &&
                        CheckedAddU64(prep.stagingBytes, extraPad, ringReq)) {
                        TimelineRingAllocation alloc{};
                        if (state->readbackRing.TryAllocateAndCommit(ringReq, ringAlign, slot.timelineValue, alloc)) {
                            const uint64_t alignedOffset = (dstAlign > ringAlign) ? AlignUpU64(alloc.offset, dstAlign) : alloc.offset;
                            prep.pending.staging         = state->readbackRing.buffer;
                            prep.pending.persistentPtr   = state->readbackRing.mapped;
                            prep.pending.stagingOffset   = alignedOffset + prep.copyLeadBytes;
                            continue;
                        }
                    }
                    Buffer::Descriptor stDesc{};
                    stDesc.size                = std::max<uint64_t>(1u, prep.stagingBytes);
                    stDesc.usage               = BufferUsageFlagBit::TRANSFER_DST;
                    stDesc.memory              = MemoryType::GPU_TO_CPU;
                    prep.pending.staging       = BufferPtr(state->backend.GetDevice().CreateBuffer(stDesc));
                    prep.pending.persistentPtr = nullptr;
                    prep.pending.stagingOffset = prep.copyLeadBytes;
                    if (!prep.pending.staging) {
                        state->readbackRing.RestoreCheckpoint(readbackCheckpoint);
                        return SubmissionRejected{MakeError(FrameErrorCode::OUT_OF_MEMORY, "Failed to allocate readback staging buffer")};
                    }
                }

                std::vector<PreparedReadbackCopy> copies;
                copies.reserve(preparedReadbacks.size());
                for (const auto &prep : preparedReadbacks) {
                    if (!prep.needsGpuCopy) {
                        continue;
                    }
                    PreparedReadbackCopy copy{};
                    copy.kind       = prep.req.kind;
                    copy.dstStaging = prep.pending.staging.Get();
                    copy.dstOffset  = prep.pending.stagingOffset - prep.copyLeadBytes;
                    if (prep.req.kind == ReadbackKind::BUFFER) {
                        copy.srcBuffer           = prep.srcBuffer.Get();
                        copy.srcOffset           = prep.copySrcOffset;
                        copy.byteSize            = prep.stagingBytes;
                        copy.knownBufferState    = prep.knownBufferState;
                        copy.hasKnownBufferState = prep.hasKnownState;
                        extraPins.emplace_back(prep.srcBuffer.Get());
                    } else {
                        const auto    &fmt         = GetImageFormatInfo(prep.imgDesc.format);
                        const uint32_t bw          = std::max(1u, fmt.blockWidth);
                        const uint64_t rowBlocks   = prep.pending.alignedRowBytes / prep.elementBytes;
                        uint64_t       rowTexels64 = 0u;
                        if (!CheckedMulU64(rowBlocks, bw, rowTexels64) || rowTexels64 > UINT32_MAX) {
                            state->readbackRing.RestoreCheckpoint(readbackCheckpoint);
                            return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image readback row texel length overflow")};
                        }
                        copy.srcImage            = prep.srcImage.Get();
                        copy.byteSize            = prep.stagingBytes;
                        copy.imageDesc           = prep.imgDesc;
                        copy.mipLevel            = prep.req.subRange.baseLevel;
                        copy.arrayLayer          = prep.req.subRange.baseLayer;
                        copy.imageExtent         = prep.req.extent;
                        copy.imageAspect         = prep.imageAspect;
                        copy.alignedRowBytes     = prep.pending.alignedRowBytes;
                        copy.rowTexels           = static_cast<uint32_t>(rowTexels64);
                        copy.rowCount            = prep.pending.rowCount;
                        copy.knownImageLayout    = prep.knownLayout;
                        copy.hasKnownImageLayout = prep.hasKnownState;
                        if (prep.srcImage.owned) {
                            extraPins.emplace_back(prep.srcImage.owned.Get());
                        }
                    }
                    copies.push_back(copy);
                }

                std::vector<RefObject *> hookPins;
                auto                     rbRes = OnRecordReadbacks(identity.slot.slot, copies, tailReadbackCmd, hookPins);
                if (auto *err = std::get_if<FrameError>(&rbRes)) {
                    state->readbackRing.RestoreCheckpoint(readbackCheckpoint);
                    ObserveFailure(*err);
                    return SubmissionRejected{std::move(*err)};
                }
                if (!tailReadbackCmd) {
                    state->readbackRing.RestoreCheckpoint(readbackCheckpoint);
                    return SubmissionRejected{MakeError(FrameErrorCode::INVALID_STATE, "OnRecordReadbacks returned null command buffer")};
                }
                for (RefObject *pin : hookPins) {
                    if (pin != nullptr) {
                        extraPins.emplace_back(pin);
                    }
                }
            }

            for (auto &prep : preparedReadbacks) {
                if (prep.pending.staging) {
                    extraPins.emplace_back(prep.pending.staging.Get());
                }
                slotReadbacks.push_back(std::move(prep.pending));
            }
        }

        // 3. Submit on GraphicsQueue under graphicsQueueMutex only (never touches uploadSubmitMutex).
        SubmitInfo submission = frame->submission;
        if (tailReadbackCmd) {
            submission.commandBuffers.push_back(tailReadbackCmd);
        }
        submission.waitSemaphores.insert(submission.waitSemaphores.end(), presentWaits.begin(), presentWaits.end());
        submission.signalSemaphores.insert(submission.signalSemaphores.end(), presentSignals.begin(), presentSignals.end());

        std::vector<uint8_t> handledPresents(presents.size(), 0u);
        QueueSubmitResult    submitRes{};
        {
            std::lock_guard glock(state->backend.GetGraphicsQueueMutex());
            OnBeforeQueueSubmit(identity.slot.slot, slot.timelineValue, submission, presents, presentSwapChains, presentSerials, extraPins,
                                handledPresents);

            const auto fenceReset = slot.fence->TryReset();
            if (!fenceReset.Succeeded()) {
                OnQueueSubmitOutcome(identity.slot.slot, false);
                if (hasReadbackCheckpoint) {
                    state->readbackRing.RestoreCheckpoint(readbackCheckpoint);
                }
                const bool lost = fenceReset.error.code == GpuErrorCode::DEVICE_LOST;
                if (lost) {
                    state->backend.MarkDeviceLost();
                }
                return SubmissionRejected{MakeError(lost ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::SUBMIT_REJECTED,
                                                    "Failed to reset submission fence", fenceReset.error)};
            }

            submission.fence = slot.fence.Get();
            submitRes        = state->graphicsQueue->TrySubmit(submission);
            if (submitRes.status != QueueSubmitStatus::ACCEPTED) {
                OnQueueSubmitOutcome(identity.slot.slot, false);
                if (hasReadbackCheckpoint) {
                    state->readbackRing.RestoreCheckpoint(readbackCheckpoint);
                }
                const bool lost = submitRes.error.code == GpuErrorCode::DEVICE_LOST;
                if (lost) {
                    state->backend.MarkDeviceLost();
                }
                return SubmissionRejected{MakeError(lost ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::SUBMIT_REJECTED,
                                                    "Native queue submission rejected", submitRes.error)};
            }
            OnQueueSubmitOutcome(identity.slot.slot, true);
        }

        slot.token = {identity.slot, slot.timelineValue};
        for (auto &pin : extraPins) {
            frame->resources.push_back(std::move(pin));
        }
        slot.retained         = std::move(recorded);
        frame->receipt        = {};
        frame->hasReceipt     = false;
        slot.pendingReadbacks = std::move(slotReadbacks);

        if (!pendingPresents.empty()) {
            for (size_t i = 0; i < pendingPresents.size(); ++i) {
                if (i < handledPresents.size() && handledPresents[i]) {
                    pendingPresents[i].presented = true;
                }
            }
        }

        if (!pendingPresents.empty()) {
            // Issue submit-time present for backends like Vulkan; deferred backends return BUSY.
            for (auto &p : pendingPresents) {
                if (p.presented) {
                    continue;
                }
                SwapChain *sc = p.swapChainPin ? p.swapChainPin->Get() : nullptr;
                if (!sc) {
                    continue;
                }
                PresentationResult pr{};
                {
                    std::lock_guard glock(state->backend.GetGraphicsQueueMutex());
                    pr = sc->TryPresentFrame(p.acquireSerial, false);
                }
                if (pr.status == PresentationStatus::READY || pr.status == PresentationStatus::OUT_OF_DATE ||
                    pr.status == PresentationStatus::SURFACE_LOST) {
                    p.presented = true;
                } else if (pr.status == PresentationStatus::FAILED && pr.error.code == GpuErrorCode::DEVICE_LOST) {
                    state->backend.MarkDeviceLost();
                }
            }
            state->backend.MarkPresentsSubmitted(pendingPresents, handledPresents);
        }

        if (frame->states) {
            for (const auto &bc : frame->states->buffers) {
                if (const auto it = state->trackedBuffers.find(bc.handle); it != state->trackedBuffers.end()) {
                    it->second.snapshot.accepted       = bc.final;
                    it->second.snapshot.acceptedSerial = slot.timelineValue;
                    ++it->second.pending;
                }
            }
            for (const auto &ic : frame->states->images) {
                if (const auto it = state->trackedImages.find(ic.handle); it != state->trackedImages.end()) {
                    it->second.snapshot.accepted         = ic.final;
                    it->second.snapshot.acceptedContents = ic.contents;
                    it->second.snapshot.acceptedSerial   = slot.timelineValue;
                    ++it->second.pending;
                }
            }
        }
        if (frame->onAccepted) {
            frame->onAccepted();
            frame->onAccepted = {};
        }
        slot.pendingPresents = std::move(pendingPresents);
        slot.phase           = SlotPhase::SUBMITTED;
        (void)state->MarkTimelineTicketState(slot.timelineValue, TimelineTicketState::SUBMITTED);

        OnPostQueueSubmit(identity.slot.slot, slot.timelineValue, slot.fence.Get());
        return SubmissionAccepted{slot.token};
    }

    size_t RhiFrameContextBase::PollCompleted(std::span<FrameCompletion> destination) noexcept
    {
        state->PumpRetiringPresents();

        size_t written = 0u;
        for (uint32_t i = 0; i < state->slots.size(); ++i) {
            if (written == destination.size()) {
                break;
            }
            auto &slot = state->slots[i];
            if (slot.phase != SlotPhase::SUBMITTED || !slot.retained || slot.reported || !slot.fence) {
                continue;
            }
            const auto query = slot.fence->Query();
            if (query.status == FenceStatus::PENDING) {
                continue;
            }

            auto &completion      = destination[written++];
            completion.token      = slot.token;
            completion.error      = {};
            completion.gpuProfile = {};
            completion.telemetry  = {};
            slot.reported         = true;

            if (query.status == FenceStatus::SIGNALED) {
                completion.status                       = FrameCompletionStatus::COMPLETE;
                const auto &frame                       = static_cast<const SlotRecording &>(*slot.retained);
                completion.telemetry                    = frame.telemetry;
                completion.telemetry.ringHighWaterBytes = std::max(completion.telemetry.ringHighWaterBytes, state->uploadRing.highWaterBytes);
                if (frame.profile) {
                    completion.gpuProfile = frame.profile->Read();
                }

                state->FinalizeReadbacks(slot.pendingReadbacks, slot.token.serial, true, {}, true);
                for (auto &p : slot.pendingPresents) {
                    state->retiringPresents.push_back(std::move(p));
                }
                slot.pendingPresents.clear();
                state->ApplyTrackedCompletions(frame, slot.token.serial);
                (void)state->MarkGpuCompletedUpTo(slot.timelineValue);
                OnSlotCompleted(i, slot.timelineValue);
                slot.retained.reset();
                slot.phase = SlotPhase::IDLE;
            } else {
                const bool lost   = query.error.code == GpuErrorCode::DEVICE_LOST;
                completion.status = lost ? FrameCompletionStatus::DEVICE_LOST : FrameCompletionStatus::FAILED;
                completion.error  = MakeError(lost ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                                              "Submission fence query failed", query.error);
                state->FinalizeReadbacks(slot.pendingReadbacks, slot.token.serial, false, completion.error, true);
                if (lost) {
                    state->backend.MarkDeviceLost();
                }
            }
        }
        state->PumpRetiringPresents();
        if (written > 0u) {
            state->PruneDestroyedTracked();
            (void)state->backend.ReclaimRetired();
        }
        return written;
    }

    std::vector<CompletedReadback> RhiFrameContextBase::ConsumeReadbacks() noexcept
    {
        if (state->IsLost()) {
            const auto lostErr = MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
            for (auto &slot : state->slots) {
                if (slot.phase == SlotPhase::SUBMITTED && !slot.pendingReadbacks.empty()) {
                    state->FinalizeReadbacks(slot.pendingReadbacks, slot.token.serial, false, lostErr, true);
                }
            }
        } else {
            for (auto &slot : state->slots) {
                if (slot.phase != SlotPhase::SUBMITTED || slot.reported || slot.pendingReadbacks.empty() || !slot.fence) {
                    continue;
                }
                if (slot.fence->Query().status == FenceStatus::SIGNALED) {
                    state->FinalizeReadbacks(slot.pendingReadbacks, slot.token.serial, true, {}, true);
                    (void)state->MarkGpuCompletedUpTo(slot.timelineValue);
                }
            }
        }
        std::vector<CompletedReadback> out;
        out.swap(state->readyReadbacks);
        return out;
    }

    TimelineId RhiFrameContextBase::GetTimelineId() const noexcept
    {
        return state->timelineId;
    }

    uint16_t RhiFrameContextBase::GetContextTag() const noexcept
    {
        return state->contextTag;
    }

    uint64_t RhiFrameContextBase::ExpectedValue(BackendFrameSlot slot) const noexcept
    {
        if (!slot.IsValid() || UnpackSlotContextTag(slot.generation) != state->contextTag || slot.slot >= state->slots.size()) {
            return 0u;
        }
        const auto &s = state->slots[slot.slot];
        if (s.generation != slot.generation || s.phase == SlotPhase::IDLE) {
            return 0u;
        }
        return s.timelineValue;
    }

    uint64_t RhiFrameContextBase::CompletedValue() const noexcept
    {
        return state->backend.GetTimelineRegistry().GetCompleted(state->timelineId);
    }

    FrameOperationResult RhiFrameContextBase::TrackBuffer(BufferHandle handle, CopyBufferState initial) noexcept
    {
        if (!state->CanChangeTracking()) {
            return MakeError(state->IsLost() ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                             "Cannot change resource tracking while encoding or device lost");
        }
        if (!IsValidFrameBufferState(initial)) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid initial buffer state");
        }
        if (!state->backend.GetBufferDesc(handle).has_value()) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Invalid or stale buffer handle");
        }
        state->PruneDestroyedTracked();
        if (state->trackedBuffers.contains(handle)) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Buffer is already tracked");
        }
        if (state->trackedBuffers.size() + state->trackedImages.size() >= state->initInfo.trackedResources) {
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Tracked resource limit reached");
        }
        TrackedBufferEntry entry{};
        entry.snapshot.accepted  = initial;
        entry.snapshot.completed = initial;
        state->trackedBuffers.emplace(handle, entry);
        return FrameOperationComplete{};
    }

    FrameOperationResult RhiFrameContextBase::TrackImage(ImageHandle handle, ImageBoundaryState initial) noexcept
    {
        if (!state->CanChangeTracking()) {
            return MakeError(state->IsLost() ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                             "Cannot change resource tracking while encoding or device lost");
        }
        const auto desc = state->backend.GetImageDesc(handle);
        if (!desc.has_value()) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Invalid or stale image handle");
        }
        const uint64_t subresourceCount = static_cast<uint64_t>(desc->mipLevels) * desc->arrayLayers;
        if (auto error = ValidateImageBoundaryState(initial, subresourceCount)) {
            return *error;
        }
        state->PruneDestroyedTracked();
        if (state->trackedImages.contains(handle)) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Image is already tracked");
        }
        if (state->trackedBuffers.size() + state->trackedImages.size() >= state->initInfo.trackedResources ||
            subresourceCount > state->initInfo.trackedImageSubresources - state->trackedImageSubresources) {
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Tracked image or subresource budget exceeded");
        }

        ImageContentSnapshot contents;
        if (initial == ImageLayout::UNDEFINED) {
            contents = std::make_shared<const std::vector<ImageContentSpan>>();
        }
        TrackedImageEntry entry{};
        entry.snapshot.accepted          = initial;
        entry.snapshot.completed         = initial;
        entry.snapshot.acceptedContents  = contents;
        entry.snapshot.completedContents = contents;
        entry.subresourceCount           = static_cast<uint32_t>(subresourceCount);
        state->trackedImages.emplace(handle, std::move(entry));
        state->trackedImageSubresources += static_cast<uint32_t>(subresourceCount);
        return FrameOperationComplete{};
    }

    std::variant<FrameError, TrackedBufferStateSnapshot> RhiFrameContextBase::GetBufferState(BufferHandle handle) const noexcept
    {
        if (state->IsLost()) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }
        const auto it = state->trackedBuffers.find(handle);
        if (it == state->trackedBuffers.end()) {
            if (handle.IsValid() && !state->backend.GetBufferDesc(handle).has_value()) {
                return MakeError(FrameErrorCode::STALE_LEASE, "Tracked resource has been destroyed");
            }
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Buffer handle is not tracked");
        }
        if (it->second.destroyed || !state->backend.GetBufferDesc(handle).has_value()) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Tracked resource has been destroyed");
        }
        return it->second.snapshot;
    }

    std::variant<FrameError, TrackedImageStateSnapshot> RhiFrameContextBase::GetImageState(ImageHandle handle) const noexcept
    {
        if (state->IsLost()) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }
        const auto it = state->trackedImages.find(handle);
        if (it == state->trackedImages.end()) {
            if (handle.IsValid() && !state->backend.GetImageDesc(handle).has_value()) {
                return MakeError(FrameErrorCode::STALE_LEASE, "Tracked resource has been destroyed");
            }
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image handle is not tracked");
        }
        if (it->second.destroyed || !state->backend.GetImageDesc(handle).has_value()) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Tracked resource has been destroyed");
        }
        return it->second.snapshot;
    }

    FrameOperationResult RhiFrameContextBase::UntrackBuffer(BufferHandle handle) noexcept
    {
        if (!state->CanChangeTracking()) {
            return MakeError(state->IsLost() ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                             "Cannot untrack resource while encoding or device lost");
        }
        const auto it = state->trackedBuffers.find(handle);
        if (it == state->trackedBuffers.end() || it->second.destroyed) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Buffer handle is not tracked");
        }
        if (it->second.pending > 0u || it->second.snapshot.acceptedSerial != it->second.snapshot.completedSerial) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Cannot untrack buffer with in-flight GPU work");
        }
        state->trackedBuffers.erase(it);
        return FrameOperationComplete{};
    }

    FrameOperationResult RhiFrameContextBase::UntrackImage(ImageHandle handle) noexcept
    {
        if (!state->CanChangeTracking()) {
            return MakeError(state->IsLost() ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                             "Cannot untrack resource while encoding or device lost");
        }
        const auto it = state->trackedImages.find(handle);
        if (it == state->trackedImages.end() || it->second.destroyed) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image handle is not tracked");
        }
        if (it->second.pending > 0u || it->second.snapshot.acceptedSerial != it->second.snapshot.completedSerial) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Cannot untrack image with in-flight GPU work");
        }
        state->trackedImageSubresources -= it->second.subresourceCount;
        state->trackedImages.erase(it);
        return FrameOperationComplete{};
    }

    void RhiFrameContextBase::SetCompletionNotify(std::function<void()> callback)
    {
        std::function<void()> previous;
        {
            std::lock_guard lock(state->notifyMutex);
            previous                = std::move(state->completionNotify);
            state->completionNotify = std::move(callback);
        }
    }

    bool RhiFrameContextBase::SetGpuProfilingEnabled(bool enabled) noexcept
    {
        return OnSetGpuProfilingEnabled(enabled);
    }

    bool RhiFrameContextBase::IsGpuProfilingEnabled() const noexcept
    {
        return OnIsGpuProfilingEnabled();
    }

    void RhiFrameContextBase::WaitIdle() noexcept
    {
        OnWaitIdleContext();
        const bool anyFailed = std::any_of(state->slots.begin(), state->slots.end(), [](const auto &slot) {
            return slot.phase == SlotPhase::SUBMITTED && slot.reported;
        });
        if ((state->IsLost() || anyFailed) && state->graphicsQueue) {
            std::lock_guard glock(state->backend.GetGraphicsQueueMutex());
            state->graphicsQueue->WaitIdle();
        }
        const bool healthy = !state->IsLost();
        for (uint32_t i = 0; i < state->slots.size(); ++i) {
            auto &slot = state->slots[i];
            if (slot.phase != SlotPhase::SUBMITTED) {
                continue;
            }
            if (healthy && !slot.reported && slot.fence) {
                slot.fence->Wait();
                (void)state->MarkGpuCompletedUpTo(slot.timelineValue);
                if (!slot.pendingReadbacks.empty()) {
                    state->FinalizeReadbacks(slot.pendingReadbacks, slot.token.serial, true, {}, true);
                }
            } else {
                if (state->IsLost() && !slot.pendingReadbacks.empty()) {
                    state->FinalizeReadbacks(slot.pendingReadbacks, slot.token.serial, false,
                                             MakeError(FrameErrorCode::DEVICE_LOST, "Device lost"), true);
                } else {
                    slot.pendingReadbacks.clear();
                }
                slot.reported = true;
                slot.retained.reset();
                slot.phase = SlotPhase::IDLE;
            }
        }
        state->PumpRetiringPresents();
    }

    RhiRenderBackendBase &RhiFrameContextBase::GetBackend() noexcept
    {
        return state->backend;
    }

    const RhiRenderBackendBase &RhiFrameContextBase::GetBackend() const noexcept
    {
        return state->backend;
    }

    Device &RhiFrameContextBase::GetDevice() noexcept
    {
        return state->backend.GetDevice();
    }

    const Device &RhiFrameContextBase::GetDevice() const noexcept
    {
        return state->backend.GetDevice();
    }

    const FrameContextInit &RhiFrameContextBase::GetInitInfo() const noexcept
    {
        return state->initInfo;
    }

    uint32_t RhiFrameContextBase::GetInflightFrames() const noexcept
    {
        return static_cast<uint32_t>(state->slots.size());
    }

    uint32_t RhiFrameContextBase::GetMaxRecordingsPerSlot() const noexcept
    {
        return state->initInfo.maxRecordingsPerSlot;
    }

    uint64_t RhiFrameContextBase::GetSlotUploadPayloadBytes(uint32_t slotIndex) const noexcept
    {
        return slotIndex < state->slots.size() ? state->slots[slotIndex].uploadPayloadBytes : 0u;
    }

    uint64_t RhiFrameContextBase::GetSlotUploadCopyBytes(uint32_t slotIndex) const noexcept
    {
        return slotIndex < state->slots.size() ? state->slots[slotIndex].uploadCopyBytes : 0u;
    }

    bool RhiFrameContextBase::IsDeviceLost() const noexcept
    {
        return state->IsLost();
    }

    void RhiFrameContextBase::ObserveFailure(const FrameError &error) noexcept
    {
        if (IsDeviceLostError(error)) {
            state->backend.MarkDeviceLost();
        }
    }

    void RhiFrameContextBase::NotifyGpuTimelineCompleted(uint64_t completedValue) noexcept
    {
        if (state->MarkGpuCompletedUpTo(completedValue)) {
            state->InvokeCompletionNotify();
        }
    }

    void RhiFrameContextBase::NotifyCompletionCallback() noexcept
    {
        state->InvokeCompletionNotify();
    }

    std::function<void()> RhiFrameContextBase::GetCompletionNotifyCopy() const
    {
        std::lock_guard lock(state->notifyMutex);
        return state->completionNotify;
    }

    std::optional<FrameError> RhiFrameContextBase::ValidateAllocationSlot(BackendFrameSlot slot) const noexcept
    {
        return state->ValidateCompileSlot(slot);
    }

    bool RhiFrameContextBase::MatchesIssuedPlan(const std::unique_ptr<BackendCompiledFrame> &compiled) const noexcept
    {
        if (!compiled || compiled->GetOwnerToken() != state.get()) {
            return false;
        }
        const auto id = compiled->GetIdentity();
        if (id.slot.slot >= state->slots.size()) {
            return false;
        }
        const auto &s = state->slots[id.slot.slot];
        return compiled.get() == s.issuedPlan && id == s.issuedIdentity;
    }

    void RhiFrameContextBase::ClearIssuedPlan(uint32_t slotIndex) noexcept
    {
        if (slotIndex < state->slots.size()) {
            state->slots[slotIndex].issuedPlan     = nullptr;
            state->slots[slotIndex].issuedIdentity = {};
        }
    }

    FrameOperationResult RhiFrameContextBase::ValidateCancelTicket(const EncodingTicket &ticket) const noexcept
    {
        if (auto err = state->ValidateSlot(ticket.frame.slot, /*allowTerminal=*/true)) {
            return std::move(*err);
        }
        const auto &s = state->slots[ticket.frame.slot.slot];
        if (!s.ticket || *s.ticket != ticket) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Encoding ticket does not match active slot");
        }
        return FrameOperationComplete{};
    }

    FrameDispatchResult RhiFrameContextBase::BeginEncoding(const FramePlanLease &plan) noexcept
    {
        if (plan.ownerState != state.get()) {
            return MakeError(FrameErrorCode::WRONG_CONTEXT, "Plan lease belongs to a different IFrameContext");
        }
        if (auto err = state->ValidateSlot(plan.identity.slot)) {
            return std::move(*err);
        }
        auto &s = state->slots[plan.identity.slot.slot];
        if (!plan.borrower || s.borrower.lock() != plan.borrower || s.ticket || s.issued || state->sessionId == UINT64_MAX) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Cannot begin encoding on slot");
        }
        EncodingTicket ticket{plan.identity, ++state->sessionId};
        s.ticket          = ticket;
        s.encoded         = FramePending{};
        s.encodeCancelled = false;
        return ticket;
    }

    FrameRecordResult RhiFrameContextBase::FinishPlanRecording(const FramePlanLease &plan, FrameRecordingInputs inputs) noexcept
    {
        if (plan.ownerState != state.get()) {
            return MakeError(FrameErrorCode::WRONG_CONTEXT, "Plan lease belongs to a different IFrameContext");
        }
        if (auto err = state->ValidateSlot(plan.identity.slot)) {
            return std::move(*err);
        }
        auto &s = state->slots[plan.identity.slot.slot];
        if (!plan.borrower || s.borrower.lock() != plan.borrower) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Plan borrower mismatch during FinishPlanRecording");
        }
        if (s.issued || inputs.commands.empty() || inputs.commands.size() > state->initInfo.maxRecordingsPerSlot ||
            std::any_of(inputs.commands.begin(), inputs.commands.end(), [](const auto *cmd) { return !cmd; })) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Invalid command buffer list in FinishPlanRecording");
        }

        auto frame        = std::make_unique<SlotRecording>();
        frame->identity   = plan.identity;
        frame->ownerState = state.get();
        frame->SetOwnerToken(state.get());
        frame->borrower                    = plan.borrower;
        frame->states                      = plan.states;
        frame->hasReceipt                  = (inputs.receipt.graph != nullptr);
        frame->receipt                     = std::move(inputs.receipt);
        frame->submission.commandBuffers   = std::move(inputs.commands);
        s.issued                           = static_cast<uint32_t>(frame->submission.commandBuffers.size());
        frame->submission.waitSemaphores   = std::move(inputs.waits);
        frame->submission.signalSemaphores = std::move(inputs.signals);
        frame->resources                   = std::move(inputs.resources);
        frame->payload                     = std::move(inputs.payload);
        frame->profile                     = std::move(inputs.profile);
        frame->telemetry                   = inputs.telemetry;
        frame->telemetry.uploadPayloadBytes = std::max(frame->telemetry.uploadPayloadBytes, s.uploadPayloadBytes);
        frame->telemetry.uploadCopyBytes    = std::max(frame->telemetry.uploadCopyBytes, s.uploadCopyBytes);
        if (frame->telemetry.uploadBytes == 0u && s.uploadPayloadBytes > 0u) {
            frame->telemetry.uploadBytes = s.uploadPayloadBytes;
        }
        if (frame->telemetry.uploadPages == 0u && s.uploadPayloadBytes > 0u) {
            frame->telemetry.uploadPages = 1u;
        }
        frame->telemetry.nativeObjectsCreated += s.uploadRingGrowths;
        frame->telemetry.ringHighWaterBytes = std::max(frame->telemetry.ringHighWaterBytes, state->uploadRing.highWaterBytes);
        frame->onAccepted                   = std::move(inputs.onAccepted);
        for (const auto &wait : frame->submission.waitSemaphores) {
            if (wait.semaphore) {
                frame->resources.emplace_back(wait.semaphore);
            }
        }
        for (const auto &signal : frame->submission.signalSemaphores) {
            if (signal.semaphore) {
                frame->resources.emplace_back(signal.semaphore);
            }
        }
        s.borrower        = frame->borrower;
        s.issuedRecording = frame.get();
        return std::unique_ptr<RecordedFrame>(std::move(frame));
    }

    void RhiFrameContextBase::PublishEncoding(const EncodingTicket &ticket, FrameRecordResult result) noexcept
    {
        if (ticket.frame.slot.slot >= state->slots.size()) {
            return;
        }
        auto &s = state->slots[ticket.frame.slot.slot];
        if (auto *err = std::get_if<FrameError>(&result)) {
            ObserveFailure(*err);
            s.encoded = EncodingFailed{std::move(*err)};
        } else {
            s.encoded = std::move(std::get<std::unique_ptr<RecordedFrame>>(result));
        }
    }

    void RhiFrameContextBase::PublishCancelledEncoding(const EncodingTicket &ticket) noexcept
    {
        if (ticket.frame.slot.slot < state->slots.size()) {
            auto &s           = state->slots[ticket.frame.slot.slot];
            s.issuedRecording = nullptr;
            s.encoded         = EncodingCancelled{};
            s.encodeCancelled = true;
        }
    }

    FrameCollectResult RhiFrameContextBase::TryCollectPublishedEncode(const EncodingTicket &ticket) noexcept
    {
        if (auto err = state->ValidateSlot(ticket.frame.slot, /*allowTerminal=*/true)) {
            return std::move(*err);
        }
        auto &s = state->slots[ticket.frame.slot.slot];
        if (!s.ticket || *s.ticket != ticket) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Encoding ticket mismatch");
        }
        if (std::holds_alternative<FramePending>(s.encoded)) {
            return FramePending{};
        }
        auto result       = std::move(s.encoded);
        s.encoded         = FramePending{};
        s.encodeCancelled = false;
        s.ticket.reset();
        if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(result) && s.issued) {
            s.issued = 0u;
        }
        return result;
    }

    FrameOperationResult RhiFrameContextBase::CancelPublishedEncode(const EncodingTicket &ticket) noexcept
    {
        if (auto err = state->ValidateSlot(ticket.frame.slot, /*allowTerminal=*/true)) {
            return std::move(*err);
        }
        auto &s = state->slots[ticket.frame.slot.slot];
        if (!s.ticket || *s.ticket != ticket) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Encoding ticket mismatch");
        }
        if (std::holds_alternative<FramePending>(s.encoded)) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Cannot cancel still-pending encoding via base fallback");
        }
        if (!std::holds_alternative<EncodingFailed>(s.encoded)) {
            s.issuedRecording = nullptr;
            s.encoded         = EncodingCancelled{};
        }
        s.encodeCancelled = true;
        return FrameOperationComplete{};
    }

    uint64_t RhiFrameContextBase::GetUploadRingHighWaterBytes() const noexcept
    {
        return state->uploadRing.highWaterBytes;
    }

} // namespace sky::aurora
