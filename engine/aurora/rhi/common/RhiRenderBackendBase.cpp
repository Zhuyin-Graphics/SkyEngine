#include <common/RhiRenderBackendBase.h>

#include <algorithm>
#include <aurora/rhi/CommandBuffer.h>
#include <aurora/rhi/Encoder.h>
#include <aurora/rhi/Fence.h>
#include <aurora/rhi/Queue.h>
#include <aurora/rhi/Semaphore.h>
#include <aurora/rhi/SwapChain.h>
#include <common/BackendValidationUtils.h>
#include <cstring>
#include <limits>
#include <thread>
#include <unordered_set>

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
        constexpr uint64_t kDefaultScratchBudgetBytes = 16ull * 1024ull * 1024ull;

        FrameError MakeError(FrameErrorCode code, std::string message = {}, GpuError cause = {}) noexcept
        {
            return FrameError{code, std::move(message), cause};
        }

        BackendImageDesc ToBackendImageDesc(const Image::Descriptor &d) noexcept
        {
            BackendImageDesc out{};
            out.imageType   = d.imageType;
            out.format      = d.format;
            out.extent      = d.extent;
            out.mipLevels   = d.mipLevels;
            out.arrayLayers = d.arrayLayers;
            out.samples     = d.samples;
            out.usage       = d.usage;
            out.viewUsage   = d.viewUsage;
            out.memory      = d.memory;
            out.debugName   = nullptr;
            return out;
        }

        Image::Descriptor ToRhiImageDesc(const BackendImageDesc &d) noexcept
        {
            Image::Descriptor out{};
            out.imageType   = d.imageType;
            out.format      = d.format;
            out.extent      = d.extent;
            out.mipLevels   = d.mipLevels;
            out.arrayLayers = d.arrayLayers;
            out.samples     = d.samples;
            out.usage       = d.usage;
            out.viewUsage   = d.viewUsage;
            out.memory      = d.memory;
#if SKY_ENABLE_RESOURCE_NAME
            out.name = d.debugName;
#endif
            return out;
        }

        Buffer::Descriptor ToRhiBufferDesc(const BackendBufferDesc &d) noexcept
        {
            Buffer::Descriptor out{};
            out.size   = d.size;
            out.usage  = d.usage;
            out.memory = d.memory;
#if SKY_ENABLE_RESOURCE_NAME
            out.name = d.debugName;
#endif
            return out;
        }

        Sampler::Descriptor ToRhiSamplerDesc(const BackendSamplerDesc &d) noexcept
        {
            Sampler::Descriptor out{};
            out.magFilter        = d.magFilter;
            out.minFilter        = d.minFilter;
            out.mipmapMode       = d.mipmapMode;
            out.addressModeU     = d.addressModeU;
            out.addressModeV     = d.addressModeV;
            out.addressModeW     = d.addressModeW;
            out.minLod           = d.minLod;
            out.maxLod           = d.maxLod;
            out.maxAnisotropy    = d.maxAnisotropy;
            out.anisotropyEnable = d.anisotropyEnable;
            return out;
        }

        struct BufferRecord {
            BackendBufferDesc desc;
            BufferPtr         native;
            uint8_t          *persistentMapped   = nullptr;
            bool              internalUploadPage = false;
            uint32_t          uploadSlotIndex    = UINT32_MAX;
        };

        struct ImageRecord {
            BackendImageDesc  desc;
            FrameImageBacking backing;
            bool              surfaceOwned         = false;
            SurfaceHandle     surfaceHandle;
            uint64_t          surfaceAcquireSerial = 0;
        };

        struct SamplerRecord {
            BackendSamplerDesc desc;
            SamplerPtr         native;
        };

        struct ShaderRecord {
            ShaderPtr                                   native;
            std::shared_ptr<const ShaderReflection>     reflection;
            std::shared_ptr<const ShaderParameterTable> parameters;
        };

        struct SurfaceAcquireEntry {
            uint64_t    acquireSerial = 0;
            uint32_t    imageIndex    = INVALID_INDEX;
            ImageHandle imageHandle;
            Semaphore  *acquired      = nullptr;
            Semaphore  *rendered      = nullptr;
            bool        submitted     = false;
            bool        presented     = false;
        };

        struct SurfaceRecord {
            BackendSurfaceDesc               desc;
            SwapChainPtr                     swapChain;
            std::shared_ptr<SwapChainPtr>    swapChainPin;
            std::vector<SurfaceAcquireEntry> activeAcquires;
        };

        struct PendingSurfacePresent {
            SurfaceHandle                 surface;
            uint64_t                      acquireSerial = 0;
            ImageHandle                   imageHandle;
            std::shared_ptr<SwapChainPtr> swapChainPin;
            bool                          presented = false;
            bool                          abandoned = false;
        };

        struct PendingReadback {
            uint64_t       requestId         = 0;
            ReadbackKind   kind              = ReadbackKind::BUFFER;
            BufferPtr      staging;
            uint64_t       stagingOffset     = 0;
            uint64_t       tightRowBytes     = 0;
            uint64_t       alignedRowBytes   = 0;
            uint32_t       rowCount          = 0;
            uint32_t       depthSlices       = 1;
            uint64_t       payloadBytes      = 0;
        };

        AccessFlags ImageLayoutToAccessFlags(ImageLayout layout, API api, ImageUsageFlags usage) noexcept
        {
            switch (layout) {
            case ImageLayout::COLOR_ATTACHMENT: return AccessFlagBit::RTV;
            case ImageLayout::DEPTH_STENCIL_ATTACHMENT: return AccessFlagBit::DSV;
            case ImageLayout::DEPTH_STENCIL_READ_ONLY: return AccessFlagBit::DSV_READ;
            case ImageLayout::SHADER_READ_ONLY: return AccessFlagBit::SRV;
            case ImageLayout::TRANSFER_SRC: return AccessFlagBit::COPY_SRC;
            case ImageLayout::TRANSFER_DST: return AccessFlagBit::COPY_DST;
            case ImageLayout::PRESENT: return AccessFlagBit::PRESENT;
            case ImageLayout::GENERAL:
                // DX12 FrameGraph lowers boundary GENERAL to COMMON; Vulkan uses UAV only when STORAGE is declared.
                if (api == API::DX12)
                    return AccessFlagBit::NONE;
                return usage.TestBit(ImageUsageFlagBit::STORAGE) ? AccessFlags(AccessFlagBit::UAV) : AccessFlags(AccessFlagBit::NONE);
            default: return AccessFlagBit::NONE;
            }
        }

        AccessFlags CopyBufferStateToAccessFlags(CopyBufferState state) noexcept
        {
            switch (state) {
            case CopyBufferState::COPY_SOURCE: return AccessFlagBit::COPY_SRC;
            case CopyBufferState::COPY_DESTINATION: return AccessFlagBit::COPY_DST;
            case CopyBufferState::SHADER_READ: return AccessFlagBit::SRV;
            case CopyBufferState::UNORDERED_ACCESS: return AccessFlagBit::UAV;
            default: return AccessFlagBit::NONE;
            }
        }

        PipelineStageFlags AccessFlagsToStageFlags(AccessFlags access) noexcept
        {
            PipelineStageFlags stages{};
            if (access.TestBit(AccessFlagBit::RTV))
                stages |= PipelineStageBit::COLOR_OUTPUT;
            if (access.TestBit(AccessFlagBit::DSV) || access.TestBit(AccessFlagBit::DSV_READ))
                stages |= PipelineStageBit::EARLY_FRAGMENT | PipelineStageBit::LATE_FRAGMENT;
            if (access.TestBit(AccessFlagBit::SRV) || access.TestBit(AccessFlagBit::UAV))
                stages |= PipelineStageBit::VERTEX_SHADER | PipelineStageBit::FRAGMENT_SHADER | PipelineStageBit::COMPUTE_SHADER;
            if (access.TestBit(AccessFlagBit::COPY_SRC) || access.TestBit(AccessFlagBit::COPY_DST))
                stages |= PipelineStageBit::TRANSFER;
            return stages;
        }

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
            std::function<void()>                        onIndeterminate;
        };

        enum class SlotPhase : uint8_t { IDLE, RECORDING, SUBMITTED, QUARANTINED };
    } // namespace

    struct RhiRenderBackendBase::State {
        class SlotUploadAllocator final : public IUploadPageAllocator {
        public:
            SlotUploadAllocator(State &ownerState, uint32_t slotIdx) noexcept : owner(ownerState), slotIndex(slotIdx)
            {
            }

            std::variant<FrameError, UploadPage> AllocatePage(uint64_t minBytes) noexcept override
            {
                if (!minBytes)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Upload page size must be nonzero");
                BackendBufferDesc desc{};
                desc.size   = minBytes;
                desc.usage  = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::UNIFORM | BufferUsageFlagBit::STORAGE |
                              BufferUsageFlagBit::VERTEX | BufferUsageFlagBit::INDEX;
                desc.memory = MemoryType::CPU_TO_GPU;
                BufferPtr buffer(owner.device.CreateBuffer(ToRhiBufferDesc(desc)));
                if (!buffer)
                    return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Failed to allocate frame upload page");
                uint8_t *mapped = buffer->Map();
                if (!mapped)
                    return MakeError(FrameErrorCode::COMPILE_FAILED, "Failed to map frame upload page");
                const uint64_t pageId = nextPageId++;
                BufferHandle   handle;
                {
                    std::lock_guard rlock(owner.resourceMutex);
                    BufferRecord    rec{};
                    rec.desc               = desc;
                    rec.native             = buffer;
                    rec.persistentMapped   = mapped;
                    rec.internalUploadPage = true;
                    rec.uploadSlotIndex    = slotIndex;
                    handle                 = owner.buffers.Allocate(owner.deviceEpoch.load(std::memory_order_acquire), std::move(rec));
                }
                pageHandles[pageId] = handle;
                return UploadPage{std::move(buffer), mapped, minBytes, pageId};
            }

            void ReleasePage(UploadPage &page) noexcept override
            {
                std::optional<BufferRecord> removed;
                if (const auto it = pageHandles.find(page.pageId); it != pageHandles.end()) {
                    const BufferHandle handle = it->second;
                    pageHandles.erase(it);
                    std::lock_guard rlock(owner.resourceMutex);
                    removed = owner.buffers.Take(handle, owner.deviceEpoch.load(std::memory_order_acquire));
                }
                if (page.buffer && page.mapped)
                    page.buffer->UnMap();
                page.mapped   = nullptr;
                page.capacity = 0;
                page.buffer   = {};
                removed.reset();
            }

            BufferHandle FindHandle(uint64_t pageId) const noexcept
            {
                const auto it = pageHandles.find(pageId);
                return it == pageHandles.end() ? BufferHandle{} : it->second;
            }

        private:
            State                                   &owner;
            uint32_t                                 slotIndex  = 0;
            uint64_t                                 nextPageId = 1;
            std::unordered_map<uint64_t, BufferHandle> pageHandles;
        };

        struct Slot {
            std::unique_ptr<CommandPool>         pool;
            std::vector<CommandBuffer *>         commands;
            std::unique_ptr<CommandPool>         readbackPool;
            CommandBuffer                       *readbackCommand = nullptr;
            FencePtr                             fence;
            std::unique_ptr<SlotUploadAllocator> uploadAllocator;
            std::unique_ptr<FrameUploadArena>    uploadArena;
            BufferPtr                            scratchBuffer;
            uint64_t                             scratchCursor   = 0;
            uint64_t                             generation      = 0;
            uint32_t                             issued          = 0;
            SlotPhase                            phase           = SlotPhase::IDLE;
            SubmissionToken                      token;
            std::weak_ptr<const uint8_t>         borrower;
            std::unique_ptr<RecordedFrame>       retained;
            const RecordedFrame                 *issuedRecording = nullptr;
            const BackendCompiledFrame          *issuedPlan      = nullptr;
            CompiledFrameIdentity                issuedIdentity;
            std::optional<EncodingTicket>        ticket;
            FrameCollectResult                   encoded        = FramePending{};
            bool                                 reported          = false;
            bool                                 usedForPlan       = false;
            bool                                 needsPoolReset    = false;
            bool                                 readbackPoolDirty = false;
            std::vector<PendingSurfacePresent>   pendingPresents;
            std::vector<PendingReadback>         pendingReadbacks;
        };

        explicit State(Device &dev) : device(dev)
        {
        }

        std::optional<FrameError> ValidateSlotLocked(BackendFrameSlot slot, bool allowTerminal = false) const noexcept
        {
            if (!allowTerminal) {
                if (deviceLost.load(std::memory_order_acquire))
                    return MakeError(FrameErrorCode::DEVICE_LOST, "Render backend device lost");
                if (terminal.load(std::memory_order_acquire))
                    return MakeError(FrameErrorCode::INVALID_STATE, "Render backend is in a terminal error state");
            }
            const uint32_t epoch = deviceEpoch.load(std::memory_order_acquire);
            if (!slot.IsValid() || slot.epoch != epoch)
                return MakeError(FrameErrorCode::WRONG_CONTEXT, "Frame slot belongs to a different device epoch");
            if (slot.slot >= slots.size() || slots[slot.slot].generation != slot.generation)
                return MakeError(FrameErrorCode::STALE_LEASE, "Frame slot generation is stale");
            if (slots[slot.slot].phase != SlotPhase::RECORDING)
                return MakeError(FrameErrorCode::INVALID_STATE, "Frame slot is not in recording state");
            return std::nullopt;
        }

        std::optional<FrameError> ValidateCompileSlotLocked(BackendFrameSlot slot) const noexcept
        {
            if (auto err = ValidateSlotLocked(slot))
                return err;
            const auto &s = slots[slot.slot];
            if ((s.issued && !s.usedForPlan) || s.ticket || !s.borrower.expired())
                return MakeError(FrameErrorCode::INVALID_STATE, "Frame slot already has active compiled or encoding work");
            return std::nullopt;
        }

        bool CanChangeTrackingLocked() const noexcept
        {
            if (deviceLost.load(std::memory_order_acquire) || terminal.load(std::memory_order_acquire))
                return false;
            for (const auto &s : slots) {
                if (s.phase == SlotPhase::RECORDING && ((s.issued && !s.usedForPlan) || s.ticket || !s.borrower.expired()))
                    return false;
            }
            return true;
        }

        void AdvanceCompletedSerial(uint64_t serial) noexcept
        {
            uint64_t prev = completedSerial.load(std::memory_order_acquire);
            while (serial > prev && !completedSerial.compare_exchange_weak(prev, serial, std::memory_order_acq_rel, std::memory_order_acquire)) {
            }
        }

        void PumpRetiringPresentsLocked() noexcept
        {
            if (retiringPresents.empty())
                return;
            std::vector<PendingSurfacePresent> stillPending;
            stillPending.reserve(retiringPresents.size());
            const uint32_t epoch = deviceEpoch.load(std::memory_order_acquire);
            for (auto &entry : retiringPresents) {
                SwapChain *sc = entry.swapChainPin ? entry.swapChainPin->Get() : nullptr;
                if (!sc)
                    continue;
                if (!entry.abandoned && !entry.presented) {
                    const auto pr = sc->TryPresentFrame(entry.acquireSerial, true);
                    if (pr.status == PresentationStatus::BUSY) {
                        stillPending.push_back(std::move(entry));
                        continue;
                    }
                    if (pr.status == PresentationStatus::READY || pr.status == PresentationStatus::OUT_OF_DATE ||
                        pr.status == PresentationStatus::SURFACE_LOST) {
                        entry.presented = true;
                    } else {
                        if (pr.error.code == GpuErrorCode::DEVICE_LOST) {
                            deviceLost.store(true, std::memory_order_release);
                            terminal.store(true, std::memory_order_release);
                        }
                        const auto rr = sc->RetireFrame(entry.acquireSerial, true);
                        if (rr.status == FenceStatus::PENDING) {
                            entry.abandoned = true;
                            stillPending.push_back(std::move(entry));
                            continue;
                        }
                        // Clean up abandoned/failed presentation image handle.
                        std::lock_guard rlock(resourceMutex);
                        if (entry.imageHandle.IsValid())
                            images.Destroy(entry.imageHandle, epoch);
                        if (auto *surf = surfaces.Find(entry.surface, epoch)) {
                            std::erase_if(surf->activeAcquires,
                                          [&](const SurfaceAcquireEntry &e) { return e.acquireSerial == entry.acquireSerial; });
                        }
                        continue;
                    }
                }
                const auto rr = sc->RetireFrame(entry.acquireSerial, entry.abandoned);
                if (rr.status == FenceStatus::PENDING) {
                    stillPending.push_back(std::move(entry));
                    continue;
                }
                if (rr.error.code == GpuErrorCode::DEVICE_LOST) {
                    deviceLost.store(true, std::memory_order_release);
                    terminal.store(true, std::memory_order_release);
                }
                std::lock_guard rlock(resourceMutex);
                if (entry.imageHandle.IsValid())
                    images.Destroy(entry.imageHandle, epoch);
                if (auto *surf = surfaces.Find(entry.surface, epoch)) {
                    std::erase_if(surf->activeAcquires,
                                  [&](const SurfaceAcquireEntry &e) { return e.acquireSerial == entry.acquireSerial; });
                }
            }
            retiringPresents.swap(stillPending);
        }

        void FinalizeReadbacksLocked(std::vector<PendingReadback> &pending, uint64_t serial, bool succeeded, const FrameError &error) noexcept
        {
            for (auto &rb : pending) {
                CompletedReadback out;
                out.requestId       = rb.requestId;
                out.completedSerial = serial;
                out.succeeded       = succeeded;
                if (!succeeded) {
                    out.error = error;
                } else if (rb.staging && rb.payloadBytes > 0) {
                    uint8_t *mapped = rb.staging->Map();
                    if (!mapped) {
                        out.succeeded = false;
                        out.error     = MakeError(FrameErrorCode::INVALID_STATE, "Failed to map completed readback staging buffer");
                    } else {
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
                        rb.staging->UnMap();
                    }
                }
                readyReadbacks.push_back(std::move(out));
            }
            pending.clear();
        }

        Device                                                                &device;
        RenderBackendInit                                                      initInfo;
        AdapterInfo                                                            adapterInfo;
        BackendCapabilities                                                    capabilities;
        Queue                                                                 *graphicsQueue = nullptr;
        std::atomic_uint32_t                                                   deviceEpoch{1};
        std::atomic_bool                                                       deviceLost{false};
        std::atomic_uint64_t                                                   completedSerial{0};
        std::atomic_uint64_t                                                   submittedSerial{0};
        std::atomic<bool>                                                      terminal{false};
        bool                                                                   shutDown = false;
        uint32_t                                                               cursor   = 0;
        uint64_t                                                               recordingId = 0;
        uint64_t                                                               sessionId   = 0;
        uint64_t                                                               uploadFrameSerial = 0;

        // Lock ordering invariant: always lock frameMutex before resourceMutex.
        mutable std::mutex                                                     frameMutex;
        mutable std::mutex                                                     resourceMutex;
        mutable std::mutex                                                     wakeupMutex;

        std::vector<Slot>                                                      slots;
        BackendSlotTable<BufferHandleTag, BufferRecord>                        buffers;
        BackendSlotTable<ImageHandleTag, ImageRecord>                          images;
        BackendSlotTable<SamplerHandleTag, SamplerRecord>                      samplers;
        BackendSlotTable<ShaderHandleTag, ShaderRecord>                        shaders;
        BackendSlotTable<SurfaceHandleTag, SurfaceRecord>                      surfaces;

        std::unordered_map<BufferHandle, TrackedBufferEntry, BackendHandleHash<BufferHandleTag>> trackedBuffers;
        std::unordered_map<ImageHandle, TrackedImageEntry, BackendHandleHash<ImageHandleTag>>    trackedImages;
        uint32_t                                                                                 trackedImageSubresources = 0;

        std::vector<PendingSurfacePresent>                                     retiringPresents;
        std::vector<CompletedReadback>                                         readyReadbacks;
        std::function<void()>                                                  wakeupCallback;
    };

    RhiRenderBackendBase::RhiRenderBackendBase(Device &device) : state(std::make_unique<State>(device))
    {
    }

    RhiRenderBackendBase::~RhiRenderBackendBase()
    {
        ShutdownBase();
    }

    bool RhiRenderBackendBase::InitBase(const RenderBackendInit &init) noexcept
    {
        if (!init.inflightFrames || !init.maxRecordingsPerSlot || !IsValidTransientAliasingMode(init.transientAliasingMode))
            return false;
        Queue *graphics = state->device.GetQueue(QueueType::GRAPHICS);
        if (!graphics)
            return false;

        state->initInfo      = init;
        state->graphicsQueue = graphics;
        state->deviceEpoch.store(NextBackendDeviceEpoch(), std::memory_order_release);

        // Populate AdapterInfo and BackendCapabilities from Device.
        state->adapterInfo.index = 0;
        state->adapterInfo.name  = state->device.GetDeviceInfo();

        const auto &devCap                             = state->device.GetCapability();
        state->capabilities.maxThreads                 = std::max(1u, devCap.maxThreads);
        state->capabilities.minUniformBufferOffsetAlignment = std::max(1u, devCap.minUniformBufferOffsetAlignment);
        state->capabilities.minStorageBufferOffsetAlignment = std::max(1u, devCap.minStorageBufferOffsetAlignment);
        state->capabilities.maxPushConstantBytes       = BACKEND_MAX_PUSH_CONSTANT_BYTES;
        state->capabilities.maxTileColorBytesPerPixel  = devCap.maxTileColorBytesPerPixel;
        state->capabilities.maxBindlessResources       = devCap.maxBindlessResources;
        state->capabilities.maxBindlessSamplers        = devCap.maxBindlessSamplers;
        state->capabilities.bindless                   = devCap.bindlessCapability;
        state->capabilities.anisotropyEnable           = devCap.anisotropyEnable;
        state->capabilities.isUMA                      = devCap.isUMA;
        state->capabilities.supportsTransientHeapAliasing     = devCap.supportsTransientHeapAliasing;
        state->capabilities.supportsMemoryless                = devCap.supportsMemoryless;
        state->capabilities.supportsTileLocalRead             = devCap.supportsTileLocalRead;
        state->capabilities.supportsDepthTileLocalRead        = devCap.supportsDepthTileLocalRead;
        state->capabilities.tileLocalReadRequiresAlignedSlots = devCap.tileLocalReadRequiresAlignedSlots;
        state->capabilities.supportsAsyncCompute              = state->device.GetQueue(QueueType::COMPUTE) != nullptr;
        state->capabilities.supportsTransferQueue             = state->device.GetQueue(QueueType::TRANSFER) != nullptr;

        state->slots.resize(init.inflightFrames);
        FrameUploadArenaConfig arenaCfg{};
        arenaCfg.defaultPageBytes = std::max<uint64_t>(init.uploadPageBytes, 4096u);
        arenaCfg.maxTotalBytes    = std::max<uint64_t>(init.maxUploadBytes, arenaCfg.defaultPageBytes);
        for (uint32_t i = 0; i < init.inflightFrames; ++i) {
            auto &slot = state->slots[i];
            slot.fence = FencePtr(state->device.CreateFence({true}));
            if (!slot.fence)
                return false;
            slot.uploadAllocator = std::make_unique<State::SlotUploadAllocator>(*state, i);
            slot.uploadArena     = std::make_unique<FrameUploadArena>(*slot.uploadAllocator, arenaCfg);
        }

        if (!InitBackend(init))
            return false;

        (void)SetBackendTransientAliasingMode(init.transientAliasingMode);
        if (init.gpuProfiling)
            (void)SetBackendGpuProfilingEnabled(true);
        return true;
    }

    void RhiRenderBackendBase::ShutdownBase() noexcept
    {
        if (!state || state->shutDown)
            return;
        state->shutDown = true;

        if (state->graphicsQueue)
            state->graphicsQueue->WaitIdle();

        std::vector<std::unique_ptr<RecordedFrame>> retiredFrames;
        std::vector<FrameCollectResult>             retiredEncoded;
        std::vector<BufferRecord>                   droppedBuffers;
        std::vector<ImageRecord>                    droppedImages;
        std::vector<SamplerRecord>                  droppedSamplers;
        std::vector<ShaderRecord>                   droppedShaders;
        std::vector<SurfaceRecord>                  droppedSurfaces;
        {
            std::lock_guard flock(state->frameMutex);
            // Drain pending presents and recordings before tearing down slots and surfaces.
            for (auto &slot : state->slots) {
                if (slot.phase != SlotPhase::QUARANTINED) {
                    for (auto &p : slot.pendingPresents)
                        state->retiringPresents.push_back(std::move(p));
                }
                slot.pendingPresents.clear();
                slot.pendingReadbacks.clear();
                if (slot.retained)
                    retiredFrames.push_back(std::move(slot.retained));
                slot.issuedRecording = nullptr;
                slot.issuedPlan      = nullptr;
                slot.ticket.reset();
                retiredEncoded.push_back(std::move(slot.encoded));
                slot.encoded = FramePending{};
            }
            state->PumpRetiringPresentsLocked();
            if (!state->retiringPresents.empty() && state->graphicsQueue) {
                state->graphicsQueue->WaitIdle();
                state->PumpRetiringPresentsLocked();
            }
            state->retiringPresents.clear();

            // Release upload arenas first so internal upload page buffers are unmapped cleanly.
            for (auto &slot : state->slots) {
                if (slot.uploadArena)
                    slot.uploadArena->Reset();
                slot.uploadArena.reset();
                slot.uploadAllocator.reset();
                slot.scratchBuffer = {};
                slot.commands.clear();
                slot.pool.reset();
                slot.readbackCommand = nullptr;
                slot.readbackPool.reset();
                slot.fence = {};
            }
            state->slots.clear();
            state->trackedBuffers.clear();
            state->trackedImages.clear();
            state->trackedImageSubresources = 0;
            state->readyReadbacks.clear();

            std::lock_guard rlock(state->resourceMutex);
            droppedSurfaces = state->surfaces.TakeAll();
            droppedShaders  = state->shaders.TakeAll();
            droppedSamplers = state->samplers.TakeAll();
            droppedImages   = state->images.TakeAll();
            droppedBuffers  = state->buffers.TakeAll();
        }
        std::function<void()> droppedWakeup;
        {
            std::lock_guard wlock(state->wakeupMutex);
            droppedWakeup = std::move(state->wakeupCallback);
        }
        droppedWakeup = {};

        // Destroy retired recordings and GPU resources in safe order outside mutex locks.
        retiredFrames.clear();
        retiredEncoded.clear();
        for (auto &surf : droppedSurfaces) {
            if (surf.swapChain) {
                for (const auto &acq : surf.activeAcquires)
                    if (!acq.presented)
                        (void)surf.swapChain->RetireFrame(acq.acquireSerial, true);
                (void)surf.swapChain->TryClose();
            }
            surf.swapChainPin.reset();
            surf.swapChain = {};
        }
        droppedSurfaces.clear();
        droppedShaders.clear();
        droppedSamplers.clear();
        droppedImages.clear();
        droppedBuffers.clear();
    }

    API RhiRenderBackendBase::GetAPI() const noexcept
    {
        return state->device.GetAPI();
    }

    const AdapterInfo &RhiRenderBackendBase::GetAdapterInfo() const noexcept
    {
        return state->adapterInfo;
    }

    const BackendCapabilities &RhiRenderBackendBase::GetCapabilities() const noexcept
    {
        return state->capabilities;
    }

    uint32_t RhiRenderBackendBase::GetDeviceEpoch() const noexcept
    {
        return state->deviceEpoch.load(std::memory_order_acquire);
    }

    PixelFormatFeatureFlags RhiRenderBackendBase::GetFormatFeatureFlags(PixelFormat format) const noexcept
    {
        return state->device.GetFormatFeatureFlags(format);
    }

    std::variant<FrameError, BufferHandle> RhiRenderBackendBase::CreateBuffer(const BackendBufferDesc &desc) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        if (!desc.size || !desc.usage || !IsValidMemoryType(desc.memory))
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid buffer descriptor");

        BufferPtr native(state->device.CreateBuffer(ToRhiBufferDesc(desc)));
        if (!native)
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Native buffer creation failed");

        BufferRecord rec{};
        rec.desc           = desc;
        rec.desc.debugName = nullptr;
        rec.native         = std::move(native);

        std::lock_guard rlock(state->resourceMutex);
        return state->buffers.Allocate(state->deviceEpoch.load(std::memory_order_acquire), std::move(rec));
    }

    FrameOperationResult RhiRenderBackendBase::DestroyBuffer(BufferHandle handle) noexcept
    {
        std::optional<BufferRecord> removed;
        {
            std::lock_guard flock(state->frameMutex);
            std::lock_guard rlock(state->resourceMutex);
            const uint32_t  epoch = state->deviceEpoch.load(std::memory_order_acquire);
            const auto     *rec   = state->buffers.Find(handle, epoch);
            if (!rec)
                return MakeError(FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch buffer handle");
            if (rec->internalUploadPage)
                return MakeError(FrameErrorCode::INVALID_STATE, "Cannot destroy backend-owned frame upload buffer");
            if (const auto it = state->trackedBuffers.find(handle); it != state->trackedBuffers.end()) {
                if (it->second.pending == 0 && it->second.snapshot.acceptedSerial == it->second.snapshot.completedSerial)
                    state->trackedBuffers.erase(it);
                else
                    it->second.destroyed = true;
            }
            removed = state->buffers.Take(handle, epoch);
        }
        removed.reset();
        return FrameOperationComplete{};
    }

    FrameOperationResult RhiRenderBackendBase::WriteHostBuffer(BufferHandle handle, uint64_t offset, std::span<const std::byte> data) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");

        // Hold resourceMutex across Map/memcpy/UnMap so concurrent writes or upload page releases cannot race.
        std::lock_guard rlock(state->resourceMutex);
        const auto     *rec = state->buffers.Find(handle, state->deviceEpoch.load(std::memory_order_acquire));
        if (!rec)
            return MakeError(FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch buffer handle");
        if (rec->desc.memory == MemoryType::GPU_ONLY)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "WriteHostBuffer requires host-visible buffer memory");
        if (offset > rec->desc.size || data.size() > rec->desc.size - offset)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "WriteHostBuffer range exceeds buffer bounds");
        if (data.empty())
            return FrameOperationComplete{};
        if (rec->persistentMapped) {
            std::memcpy(rec->persistentMapped + offset, data.data(), data.size());
            return FrameOperationComplete{};
        }
        if (!rec->native)
            return MakeError(FrameErrorCode::INVALID_STATE, "Host-visible buffer native backing is missing");
        uint8_t *mapped = rec->native->Map();
        if (!mapped)
            return MakeError(FrameErrorCode::INVALID_STATE, "Failed to map host-visible buffer");
        std::memcpy(mapped + offset, data.data(), data.size());
        rec->native->UnMap();
        return FrameOperationComplete{};
    }

    std::variant<FrameError, ImageHandle> RhiRenderBackendBase::CreateImage(const BackendImageDesc &desc) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        if (desc.format == PixelFormat::UNDEFINED || desc.format >= PixelFormat::MAX || !IsValidImageType(desc.imageType) ||
            !IsValidMemoryType(desc.memory) || !IsValidSampleCount(desc.samples) || !desc.extent.width || !desc.extent.height ||
            !desc.extent.depth || !desc.mipLevels || !desc.arrayLayers || !desc.usage)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid image descriptor");

        ImagePtr native(state->device.CreateImage(ToRhiImageDesc(desc)));
        if (!native)
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Native image creation failed");

        ImageRecord rec{};
        rec.desc           = desc;
        rec.desc.debugName = nullptr;
        rec.backing        = FrameImageBacking(std::move(native));

        std::lock_guard rlock(state->resourceMutex);
        return state->images.Allocate(state->deviceEpoch.load(std::memory_order_acquire), std::move(rec));
    }

    FrameOperationResult RhiRenderBackendBase::DestroyImage(ImageHandle handle) noexcept
    {
        std::optional<ImageRecord> removed;
        {
            std::lock_guard flock(state->frameMutex);
            std::lock_guard rlock(state->resourceMutex);
            const uint32_t  epoch = state->deviceEpoch.load(std::memory_order_acquire);
            const auto     *rec   = state->images.Find(handle, epoch);
            if (!rec)
                return MakeError(FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch image handle");
            if (rec->surfaceOwned)
                return MakeError(FrameErrorCode::INVALID_STATE, "Surface-owned image must be retired via SubmitFrame or AbandonSurface");
            if (const auto it = state->trackedImages.find(handle); it != state->trackedImages.end()) {
                if (it->second.pending == 0 && it->second.snapshot.acceptedSerial == it->second.snapshot.completedSerial) {
                    state->trackedImageSubresources -= it->second.subresourceCount;
                    state->trackedImages.erase(it);
                } else {
                    it->second.destroyed = true;
                }
            }
            removed = state->images.Take(handle, epoch);
        }
        removed.reset();
        return FrameOperationComplete{};
    }

    std::variant<FrameError, SamplerHandle> RhiRenderBackendBase::CreateSampler(const BackendSamplerDesc &desc) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        if (!IsValidSamplerDesc(desc))
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid sampler descriptor");

        SamplerPtr native(state->device.CreateSampler(ToRhiSamplerDesc(desc)));
        if (!native)
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Native sampler creation failed");

        SamplerRecord rec{desc, std::move(native)};
        std::lock_guard rlock(state->resourceMutex);
        return state->samplers.Allocate(state->deviceEpoch.load(std::memory_order_acquire), std::move(rec));
    }

    FrameOperationResult RhiRenderBackendBase::DestroySampler(SamplerHandle handle) noexcept
    {
        std::optional<SamplerRecord> removed;
        {
            std::lock_guard rlock(state->resourceMutex);
            removed = state->samplers.Take(handle, state->deviceEpoch.load(std::memory_order_acquire));
            if (!removed)
                return MakeError(FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch sampler handle");
        }
        removed.reset();
        return FrameOperationComplete{};
    }

    std::variant<FrameError, ShaderHandle> RhiRenderBackendBase::CreateShader(const BackendShaderDesc &desc) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        if (desc.stages.empty() || desc.stages.size() > 2)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Shader requires 1 compute stage or 2 graphics stages (VS+FS)");

        ShaderFunctionPtr vs, ps, cs;
        for (const auto &artifact : desc.stages) {
            if (!artifact)
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Shader stage artifact is null");
            ShaderFunction::Descriptor fnDesc{};
            fnDesc.stage    = artifact->identity.stage;
            fnDesc.entry    = artifact->identity.nativeEntry;
            fnDesc.artifact = artifact;
            ShaderFunctionPtr fn(state->device.CreateShaderFunction(fnDesc));
            if (!fn)
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Failed to create native shader stage function");
            if (fnDesc.stage == ShaderStageFlagBit::VS) {
                if (vs)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Duplicate VS stage artifact");
                vs = std::move(fn);
            } else if (fnDesc.stage == ShaderStageFlagBit::FS) {
                if (ps)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Duplicate FS stage artifact");
                ps = std::move(fn);
            } else if (fnDesc.stage == ShaderStageFlagBit::CS) {
                if (cs)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Duplicate CS stage artifact");
                cs = std::move(fn);
            } else {
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Unsupported shader stage in CreateShader");
            }
        }
        const bool isGraphics = (vs && ps && !cs);
        const bool isCompute  = (cs && !vs && !ps);
        if (!isGraphics && !isCompute)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Shader stages must be either {VS, FS} or {CS}");

        Shader::Descriptor shaderDesc{};
        if (isGraphics) {
            shaderDesc.vs = vs.Get();
            shaderDesc.ps = ps.Get();
        } else {
            shaderDesc.cs = cs.Get();
        }
        if (HasExplicitReflection(desc.reflection))
            shaderDesc.reflection = &desc.reflection;
        if (desc.specialization)
            shaderDesc.specialization = &*desc.specialization;
        shaderDesc.bindingPolicies  = desc.bindingPolicies;
        shaderDesc.parameterAliases = desc.parameterAliases;

        ShaderPtr native(state->device.CreateShader(shaderDesc));
        if (!native)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Native shader program creation failed");

        ShaderRecord rec{};
        rec.reflection = std::make_shared<const ShaderReflection>(native->GetReflection());
        rec.parameters = std::make_shared<const ShaderParameterTable>(native->GetParameterTable());
        rec.native     = std::move(native);

        std::lock_guard rlock(state->resourceMutex);
        return state->shaders.Allocate(state->deviceEpoch.load(std::memory_order_acquire), std::move(rec));
    }

    FrameOperationResult RhiRenderBackendBase::DestroyShader(ShaderHandle handle) noexcept
    {
        std::optional<ShaderRecord> removed;
        {
            std::lock_guard rlock(state->resourceMutex);
            removed = state->shaders.Take(handle, state->deviceEpoch.load(std::memory_order_acquire));
            if (!removed)
                return MakeError(FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch shader handle");
        }
        removed.reset();
        return FrameOperationComplete{};
    }

    std::optional<BackendBufferDesc> RhiRenderBackendBase::GetBufferDesc(BufferHandle handle) const noexcept
    {
        std::lock_guard rlock(state->resourceMutex);
        const auto     *rec = state->buffers.Find(handle, state->deviceEpoch.load(std::memory_order_acquire));
        return rec ? std::optional<BackendBufferDesc>(rec->desc) : std::nullopt;
    }

    std::optional<BackendImageDesc> RhiRenderBackendBase::GetImageDesc(ImageHandle handle) const noexcept
    {
        std::lock_guard rlock(state->resourceMutex);
        const auto     *rec = state->images.Find(handle, state->deviceEpoch.load(std::memory_order_acquire));
        return rec ? std::optional<BackendImageDesc>(rec->desc) : std::nullopt;
    }

    std::optional<BackendSamplerDesc> RhiRenderBackendBase::GetSamplerDesc(SamplerHandle handle) const noexcept
    {
        std::lock_guard rlock(state->resourceMutex);
        const auto     *rec = state->samplers.Find(handle, state->deviceEpoch.load(std::memory_order_acquire));
        return rec ? std::optional<BackendSamplerDesc>(rec->desc) : std::nullopt;
    }

    std::shared_ptr<const ShaderReflection> RhiRenderBackendBase::GetShaderReflection(ShaderHandle handle) const noexcept
    {
        std::lock_guard rlock(state->resourceMutex);
        const auto     *rec = state->shaders.Find(handle, state->deviceEpoch.load(std::memory_order_acquire));
        return rec ? rec->reflection : nullptr;
    }

    std::shared_ptr<const ShaderParameterTable> RhiRenderBackendBase::GetShaderParameterTable(ShaderHandle handle) const noexcept
    {
        std::lock_guard rlock(state->resourceMutex);
        const auto     *rec = state->shaders.Find(handle, state->deviceEpoch.load(std::memory_order_acquire));
        return rec ? rec->parameters : nullptr;
    }

    std::variant<FrameError, SurfaceHandle> RhiRenderBackendBase::CreateSurface(const BackendSurfaceDesc &desc) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        if (!desc.windowHandle || !desc.width || !desc.height || !desc.imageCount || desc.preferredFormat == PixelFormat::UNDEFINED ||
            desc.preferredFormat >= PixelFormat::MAX)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid surface descriptor");

        SwapChain::Descriptor scDesc{};
        scDesc.window          = desc.windowHandle;
        scDesc.width           = desc.width;
        scDesc.height          = desc.height;
        scDesc.preferredFormat = desc.preferredFormat;
        scDesc.preferredMode   = desc.vsync ? PresentMode::VSYNC : PresentMode::IMMEDIATE;

        SwapChainPtr sc(state->device.CreateSwapChain(scDesc));
        if (!sc)
            return MakeError(FrameErrorCode::INVALID_STATE, "Native swapchain creation failed");

        SurfaceRecord rec{};
        rec.desc         = desc;
        rec.swapChain    = sc;
        rec.swapChainPin = std::make_shared<SwapChainPtr>(std::move(sc));

        std::lock_guard rlock(state->resourceMutex);
        return state->surfaces.Allocate(state->deviceEpoch.load(std::memory_order_acquire), std::move(rec));
    }

    SurfaceQueryResult RhiRenderBackendBase::QuerySurface(SurfaceHandle handle) const noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire))
            return {{PresentationStatus::SURFACE_LOST, {GpuErrorCode::DEVICE_LOST}}, {}};
        SwapChainPtr sc;
        {
            std::lock_guard rlock(state->resourceMutex);
            const auto     *rec = state->surfaces.Find(handle, state->deviceEpoch.load(std::memory_order_acquire));
            if (!rec || !rec->swapChain)
                return {{PresentationStatus::FAILED, {GpuErrorCode::INVALID_ARGUMENT}}, {}};
            sc = rec->swapChain;
        }
        return sc->QuerySurface();
    }

    SurfaceAcquireResult RhiRenderBackendBase::AcquireSurface(SurfaceHandle handle, uint64_t timeoutNs) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire))
            return {{PresentationStatus::SURFACE_LOST, {GpuErrorCode::DEVICE_LOST}}, {}};
        std::lock_guard flock(state->frameMutex);
        state->PumpRetiringPresentsLocked();

        SwapChainPtr                  sc;
        std::shared_ptr<SwapChainPtr> scPin;
        {
            std::lock_guard rlock(state->resourceMutex);
            const auto     *rec = state->surfaces.Find(handle, state->deviceEpoch.load(std::memory_order_acquire));
            if (!rec || !rec->swapChain)
                return {{PresentationStatus::FAILED, {GpuErrorCode::INVALID_ARGUMENT}}, {}};
            sc    = rec->swapChain;
            scPin = rec->swapChainPin;
        }

        const auto acq = sc->TryAcquireFrame(timeoutNs);
        if (acq.status != PresentationStatus::READY) {
            if (acq.error.code == GpuErrorCode::DEVICE_LOST) {
                state->deviceLost.store(true, std::memory_order_release);
                state->terminal.store(true, std::memory_order_release);
            }
            return {{acq.status, acq.error}, {}};
        }

        Image *rawImage = sc->GetImage(acq.frame.imageIndex);
        if (!rawImage) {
            (void)sc->RetireFrame(acq.frame.serial, true);
            return {{PresentationStatus::FAILED, {GpuErrorCode::NATIVE_ERROR}}, {}};
        }

        const auto        queried = sc->QuerySurface();
        const Extent2D    extent  = sc->GetExtent();
        const PixelFormat format  = sc->GetFormat();
        if (queried.status != PresentationStatus::READY || queried.configuration.extent.width != extent.width ||
            queried.configuration.extent.height != extent.height || queried.configuration.format != format) {
            const auto rr = sc->RetireFrame(acq.frame.serial, true);
            if (rr.status == FenceStatus::PENDING)
                state->retiringPresents.push_back(PendingSurfacePresent{handle, acq.frame.serial, {}, scPin, false, true});
            if (queried.error.code == GpuErrorCode::DEVICE_LOST || rr.error.code == GpuErrorCode::DEVICE_LOST) {
                state->deviceLost.store(true, std::memory_order_release);
                state->terminal.store(true, std::memory_order_release);
            }
            const PresentationStatus outStatus =
                queried.status != PresentationStatus::READY ? queried.status : PresentationStatus::OUT_OF_DATE;
            return {{outStatus, queried.error}, {}};
        }

        Image::Descriptor imgDesc = rawImage->GetDescriptor();
        imgDesc.format            = format;
        imgDesc.extent            = {extent.width, extent.height, 1};
        imgDesc.usage |= ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_DST;

        ImageRecord imgRec{};
        imgRec.desc                 = ToBackendImageDesc(imgDesc);
        imgRec.backing              = FrameImageBacking(rawImage, scPin);
        imgRec.surfaceOwned         = true;
        imgRec.surfaceHandle        = handle;
        imgRec.surfaceAcquireSerial = acq.frame.serial;

        ImageHandle imgHandle;
        {
            std::lock_guard rlock(state->resourceMutex);
            const uint32_t  epoch = state->deviceEpoch.load(std::memory_order_acquire);
            auto           *surf  = state->surfaces.Find(handle, epoch);
            if (!surf) {
                (void)sc->RetireFrame(acq.frame.serial, true);
                return {{PresentationStatus::SURFACE_LOST, {GpuErrorCode::INVALID_ARGUMENT}}, {}};
            }
            imgHandle = state->images.Allocate(epoch, std::move(imgRec));
            surf->activeAcquires.push_back(SurfaceAcquireEntry{
                acq.frame.serial, acq.frame.imageIndex, imgHandle, acq.frame.acquired, acq.frame.rendered, false, false});
        }

        AcquiredSurfaceImage out{};
        out.acquireSerial = acq.frame.serial;
        out.image         = imgHandle;
        out.descriptor    = imgDesc;
        out.extent        = extent;
        out.format        = format;
        out.transform     = queried.configuration.transform;
        out.revision      = queried.configuration.revision;
        return {{PresentationStatus::READY, {}}, out};
    }

    FrameOperationResult RhiRenderBackendBase::AbandonSurface(SurfaceHandle handle, uint64_t acquireSerial) noexcept
    {
        if (!acquireSerial)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Acquire serial must be nonzero");
        std::lock_guard flock(state->frameMutex);
        state->PumpRetiringPresentsLocked();

        SwapChainPtr                  sc;
        std::shared_ptr<SwapChainPtr> scPin;
        ImageHandle                   imgHandle;
        {
            std::lock_guard rlock(state->resourceMutex);
            const uint32_t  epoch = state->deviceEpoch.load(std::memory_order_acquire);
            auto           *surf  = state->surfaces.Find(handle, epoch);
            if (!surf || !surf->swapChain)
                return MakeError(FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch surface handle");
            auto it = std::find_if(surf->activeAcquires.begin(), surf->activeAcquires.end(),
                                   [&](const SurfaceAcquireEntry &e) { return e.acquireSerial == acquireSerial; });
            if (it == surf->activeAcquires.end())
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Unknown surface acquire serial");
            if (it->submitted)
                return MakeError(FrameErrorCode::INVALID_STATE, "Cannot abandon an already submitted surface acquire");
            sc        = surf->swapChain;
            scPin     = surf->swapChainPin;
            imgHandle = it->imageHandle;
            surf->activeAcquires.erase(it);
            if (imgHandle.IsValid())
                state->images.Destroy(imgHandle, epoch);
        }

        const auto retired = sc->RetireFrame(acquireSerial, true);
        if (retired.status == FenceStatus::PENDING) {
            state->retiringPresents.push_back(PendingSurfacePresent{handle, acquireSerial, {}, std::move(scPin), false, true});
            return FrameOperationComplete{};
        }
        if (retired.status == FenceStatus::FAILED)
            return MakeError(retired.error.code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                             "Failed to abandon surface frame", retired.error);
        return FrameOperationComplete{};
    }

    FrameOperationResult RhiRenderBackendBase::ResizeSurface(SurfaceHandle handle, uint32_t width, uint32_t height) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        if (!width || !height)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Surface dimensions must be nonzero");

        std::lock_guard flock(state->frameMutex);
        state->PumpRetiringPresentsLocked();

        SwapChainPtr sc;
        {
            std::lock_guard rlock(state->resourceMutex);
            const uint32_t  epoch = state->deviceEpoch.load(std::memory_order_acquire);
            auto           *surf  = state->surfaces.Find(handle, epoch);
            if (!surf || !surf->swapChain)
                return MakeError(FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch surface handle");
            if (!surf->activeAcquires.empty())
                return MakeError(FrameErrorCode::INVALID_STATE, "Cannot resize surface while acquired images are active");
            sc = surf->swapChain;
        }

        const auto res = sc->TryResize(width, height);
        if (res.status == PresentationStatus::READY) {
            std::lock_guard rlock(state->resourceMutex);
            if (auto *surf = state->surfaces.Find(handle, state->deviceEpoch.load(std::memory_order_acquire))) {
                surf->desc.width  = width;
                surf->desc.height = height;
            }
            return FrameOperationComplete{};
        }
        if (res.error.code == GpuErrorCode::DEVICE_LOST) {
            state->deviceLost.store(true, std::memory_order_release);
            state->terminal.store(true, std::memory_order_release);
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost during surface resize", res.error);
        }
        return MakeError(FrameErrorCode::INVALID_STATE, "Surface resize rejected", res.error);
    }

    FrameOperationResult RhiRenderBackendBase::DestroySurface(SurfaceHandle handle) noexcept
    {
        auto drainSurfacePresentsLocked = [this, handle]() {
            for (auto &slot : state->slots) {
                auto it = slot.pendingPresents.begin();
                while (it != slot.pendingPresents.end()) {
                    if (it->surface == handle) {
                        state->retiringPresents.push_back(std::move(*it));
                        it = slot.pendingPresents.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            state->PumpRetiringPresentsLocked();
            std::vector<PendingSurfacePresent> remaining;
            remaining.reserve(state->retiringPresents.size());
            const uint32_t epoch = state->deviceEpoch.load(std::memory_order_acquire);
            for (auto &entry : state->retiringPresents) {
                if (entry.surface != handle) {
                    remaining.push_back(std::move(entry));
                    continue;
                }
                if (entry.swapChainPin && *entry.swapChainPin)
                    (void)(*entry.swapChainPin)->RetireFrame(entry.acquireSerial, true);
                std::lock_guard rlock(state->resourceMutex);
                if (entry.imageHandle.IsValid())
                    state->images.Destroy(entry.imageHandle, epoch);
                if (auto *surf = state->surfaces.Find(handle, epoch)) {
                    std::erase_if(surf->activeAcquires,
                                  [&](const SurfaceAcquireEntry &e) { return e.acquireSerial == entry.acquireSerial; });
                }
            }
            state->retiringPresents.swap(remaining);
        };

        // Drain GPU work if this surface has submitted frames or pending presents still in flight.
        bool needsWait = false;
        {
            std::lock_guard flock(state->frameMutex);
            state->PumpRetiringPresentsLocked();
            std::lock_guard rlock(state->resourceMutex);
            const auto     *surf = state->surfaces.Find(handle, state->deviceEpoch.load(std::memory_order_acquire));
            if (!surf)
                return MakeError(FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch surface handle");
            needsWait = std::any_of(surf->activeAcquires.begin(), surf->activeAcquires.end(),
                                    [](const SurfaceAcquireEntry &e) { return e.submitted; }) ||
                        std::any_of(state->retiringPresents.begin(), state->retiringPresents.end(),
                                    [handle](const PendingSurfacePresent &p) { return p.surface == handle; }) ||
                        std::any_of(state->slots.begin(), state->slots.end(), [handle](const State::Slot &s) {
                            return std::any_of(s.pendingPresents.begin(), s.pendingPresents.end(),
                                               [handle](const PendingSurfacePresent &p) { return p.surface == handle; });
                        });
        }
        if (needsWait)
            WaitIdle();

        std::optional<SurfaceRecord> removed;
        {
            std::lock_guard flock(state->frameMutex);
            drainSurfacePresentsLocked();
            std::lock_guard rlock(state->resourceMutex);
            const uint32_t  epoch = state->deviceEpoch.load(std::memory_order_acquire);
            removed               = state->surfaces.Take(handle, epoch);
            if (!removed)
                return MakeError(FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch surface handle");
            for (const auto &acq : removed->activeAcquires) {
                if (acq.imageHandle.IsValid())
                    state->images.Destroy(acq.imageHandle, epoch);
            }
        }
        if (removed->swapChain) {
            for (const auto &acq : removed->activeAcquires)
                (void)removed->swapChain->RetireFrame(acq.acquireSerial, !acq.presented);
            (void)removed->swapChain->TryClose();
        }
        removed->swapChainPin.reset();
        removed.reset();
        return FrameOperationComplete{};
    }

    std::variant<FrameError, BindlessHandle> RhiRenderBackendBase::RegisterBindlessImage(ImageHandle image, BindlessResourceKind kind) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        if (kind != BindlessResourceKind::SAMPLED_IMAGE && kind != BindlessResourceKind::STORAGE_IMAGE)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Bindless image requires SAMPLED_IMAGE or STORAGE_IMAGE kind");

        FrameImageBacking backing;
        {
            std::lock_guard rlock(state->resourceMutex);
            const auto     *rec = state->images.Find(image, state->deviceEpoch.load(std::memory_order_acquire));
            if (!rec)
                return MakeError(FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch image handle");
            if (rec->surfaceOwned)
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Surface-owned swapchain image cannot be registered in bindless table");
            backing = rec->backing;
        }
        return state->device.RegisterBindlessImage(backing.Get(), kind);
    }

    std::variant<FrameError, BindlessHandle>
    RhiRenderBackendBase::RegisterBindlessBuffer(BufferHandle buffer, BindlessResourceKind kind, uint64_t offset, uint64_t range) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        if (kind != BindlessResourceKind::STORAGE_BUFFER && kind != BindlessResourceKind::UNIFORM_BUFFER)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer requires STORAGE_BUFFER or UNIFORM_BUFFER kind");

        BufferPtr native;
        uint64_t  effectiveRange = range;
        {
            std::lock_guard rlock(state->resourceMutex);
            const auto     *rec = state->buffers.Find(buffer, state->deviceEpoch.load(std::memory_order_acquire));
            if (!rec)
                return MakeError(FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch buffer handle");
            if (offset > rec->desc.size || (range != 0 && range > rec->desc.size - offset) || (range == 0 && offset == rec->desc.size))
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer offset/range exceeds buffer bounds");
            effectiveRange = range == 0 ? (rec->desc.size - offset) : range;
            native         = rec->native;
        }
        return state->device.RegisterBindlessBuffer(native.Get(), kind, offset, effectiveRange);
    }

    std::variant<FrameError, BindlessHandle> RhiRenderBackendBase::RegisterBindlessSampler(SamplerHandle sampler) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");

        SamplerPtr native;
        {
            std::lock_guard rlock(state->resourceMutex);
            const auto     *rec = state->samplers.Find(sampler, state->deviceEpoch.load(std::memory_order_acquire));
            if (!rec)
                return MakeError(FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch sampler handle");
            native = rec->native;
        }
        return state->device.RegisterBindlessSampler(native.Get());
    }

    FrameOperationResult RhiRenderBackendBase::UnregisterBindless(BindlessHandle handle) noexcept
    {
        return state->device.UnregisterBindless(handle);
    }

    FrameOperationResult RhiRenderBackendBase::TrackBuffer(BufferHandle handle, CopyBufferState initial) noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (!state->CanChangeTrackingLocked())
            return MakeError(state->deviceLost.load(std::memory_order_acquire) ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                             "Cannot change resource tracking during active frame encoding or device loss");
        if (!IsValidFrameBufferState(initial))
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid initial buffer state");

        std::lock_guard rlock(state->resourceMutex);
        const auto     *rec = state->buffers.Find(handle, state->deviceEpoch.load(std::memory_order_acquire));
        if (!rec)
            return MakeError(FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch buffer handle");
        if (state->trackedBuffers.contains(handle))
            return MakeError(FrameErrorCode::INVALID_STATE, "Buffer is already tracked");
        if (state->trackedBuffers.size() + state->trackedImages.size() >= state->initInfo.trackedResources)
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Tracked resource limit reached");

        TrackedBufferEntry entry{};
        entry.snapshot.accepted  = initial;
        entry.snapshot.completed = initial;
        state->trackedBuffers.emplace(handle, entry);
        return FrameOperationComplete{};
    }

    FrameOperationResult RhiRenderBackendBase::TrackImage(ImageHandle handle, ImageBoundaryState initial) noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (!state->CanChangeTrackingLocked())
            return MakeError(state->deviceLost.load(std::memory_order_acquire) ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                             "Cannot change resource tracking during active frame encoding or device loss");

        std::lock_guard rlock(state->resourceMutex);
        const auto     *rec = state->images.Find(handle, state->deviceEpoch.load(std::memory_order_acquire));
        if (!rec)
            return MakeError(FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch image handle");
        const uint64_t subresourceCount = uint64_t(rec->desc.mipLevels) * rec->desc.arrayLayers;
        if (auto error = ValidateImageBoundaryState(initial, subresourceCount))
            return *error;
        if (state->trackedImages.contains(handle))
            return MakeError(FrameErrorCode::INVALID_STATE, "Image is already tracked");
        if (state->trackedBuffers.size() + state->trackedImages.size() >= state->initInfo.trackedResources ||
            subresourceCount > state->initInfo.trackedImageSubresources - state->trackedImageSubresources)
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Tracked image or subresource budget exceeded");

        ImageContentSnapshot contents;
        if (initial == ImageLayout::UNDEFINED)
            contents = std::make_shared<const std::vector<ImageContentSpan>>();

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

    std::variant<FrameError, TrackedBufferStateSnapshot> RhiRenderBackendBase::GetBufferState(BufferHandle handle) const noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (state->deviceLost.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        if (state->terminal.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::INVALID_STATE, "Backend is in terminal error state");
        const auto it = state->trackedBuffers.find(handle);
        if (it == state->trackedBuffers.end() || it->second.destroyed)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Buffer handle is not tracked");
        return it->second.snapshot;
    }

    std::variant<FrameError, TrackedImageStateSnapshot> RhiRenderBackendBase::GetImageState(ImageHandle handle) const noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (state->deviceLost.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        if (state->terminal.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::INVALID_STATE, "Backend is in terminal error state");
        const auto it = state->trackedImages.find(handle);
        if (it == state->trackedImages.end() || it->second.destroyed)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image handle is not tracked");
        return it->second.snapshot;
    }

    FrameOperationResult RhiRenderBackendBase::UntrackBuffer(BufferHandle handle) noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (!state->CanChangeTrackingLocked())
            return MakeError(state->deviceLost.load(std::memory_order_acquire) ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                             "Cannot untrack resource during active encoding or device loss");
        const auto it = state->trackedBuffers.find(handle);
        if (it == state->trackedBuffers.end() || it->second.destroyed)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Buffer handle is not tracked");
        if (it->second.pending > 0 || it->second.snapshot.acceptedSerial != it->second.snapshot.completedSerial)
            return MakeError(FrameErrorCode::INVALID_STATE, "Cannot untrack buffer with in-flight GPU work");
        state->trackedBuffers.erase(it);
        return FrameOperationComplete{};
    }

    FrameOperationResult RhiRenderBackendBase::UntrackImage(ImageHandle handle) noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (!state->CanChangeTrackingLocked())
            return MakeError(state->deviceLost.load(std::memory_order_acquire) ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                             "Cannot untrack resource during active encoding or device loss");
        const auto it = state->trackedImages.find(handle);
        if (it == state->trackedImages.end() || it->second.destroyed)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image handle is not tracked");
        if (it->second.pending > 0 || it->second.snapshot.acceptedSerial != it->second.snapshot.completedSerial)
            return MakeError(FrameErrorCode::INVALID_STATE, "Cannot untrack image with in-flight GPU work");
        state->trackedImageSubresources -= it->second.subresourceCount;
        state->trackedImages.erase(it);
        return FrameOperationComplete{};
    }

    BeginBackendSlotResult RhiRenderBackendBase::BeginFrameSlot() noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (state->deviceLost.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        if (state->terminal.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::INVALID_STATE, "Backend is in terminal error state");

        state->PumpRetiringPresentsLocked();

        for (uint32_t offset = 0; offset < state->slots.size(); ++offset) {
            const uint32_t index = (state->cursor + offset) % static_cast<uint32_t>(state->slots.size());
            auto          &slot  = state->slots[index];
            if (slot.phase != SlotPhase::IDLE || slot.generation == UINT64_MAX)
                continue;
            if (slot.pool) {
                const auto reset = slot.pool->TryReset();
                if (!reset.Succeeded()) {
                    if (reset.error.code == GpuErrorCode::DEVICE_LOST)
                        state->deviceLost.store(true, std::memory_order_release);
                    state->terminal.store(true, std::memory_order_release);
                    return MakeError(reset.error.code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                                     "Failed to reset primary command pool", reset.error);
                }
            }
            if (slot.readbackPool) {
                const auto reset = slot.readbackPool->TryReset();
                if (!reset.Succeeded()) {
                    if (reset.error.code == GpuErrorCode::DEVICE_LOST)
                        state->deviceLost.store(true, std::memory_order_release);
                    state->terminal.store(true, std::memory_order_release);
                    return MakeError(reset.error.code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                                     "Failed to reset readback command pool", reset.error);
                }
            }
            auto resetRes = ResetSlotResources(index);
            if (auto *error = std::get_if<FrameError>(&resetRes)) {
                ObserveFailure(*error);
                return std::move(*error);
            }
            slot.uploadArena->BeginFrame(++state->uploadFrameSerial);
            slot.scratchCursor     = 0;
            ++slot.generation;
            slot.issuedRecording   = nullptr;
            slot.issuedPlan        = nullptr;
            slot.issuedIdentity    = {};
            slot.phase             = SlotPhase::RECORDING;
            slot.issued            = 0;
            slot.reported          = false;
            slot.usedForPlan       = false;
            slot.needsPoolReset    = false;
            slot.readbackPoolDirty = false;
            slot.ticket.reset();
            slot.encoded = FramePending{};
            state->cursor = (index + 1) % static_cast<uint32_t>(state->slots.size());
            return BackendFrameSlot{index, slot.generation, state->deviceEpoch.load(std::memory_order_acquire)};
        }

        if (std::all_of(state->slots.begin(), state->slots.end(), [](const auto &slot) { return slot.generation == UINT64_MAX; }))
            return MakeError(FrameErrorCode::INVALID_STATE, "Frame slot generations exhausted");
        return FrameBusy{};
    }

    std::variant<FrameError, BackendUploadSlice>
    RhiRenderBackendBase::AllocateFrameUpload(BackendFrameSlot slot, uint64_t size, uint64_t alignment) noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (auto err = state->ValidateCompileSlotLocked(slot))
            return std::move(*err);
        auto &s         = state->slots[slot.slot];
        auto  allocated = s.uploadArena->Allocate(size, alignment);
        if (auto *err = std::get_if<FrameError>(&allocated))
            return std::move(*err);
        const auto        &slice  = std::get<FrameUploadSlice>(allocated);
        const BufferHandle handle = s.uploadAllocator->FindHandle(slice.pageId);
        if (!handle.IsValid())
            return MakeError(FrameErrorCode::INVALID_STATE, "Internal upload page handle missing");
        return BackendUploadSlice{handle, slice.cpuPtr, slice.offset, slice.size, slice.pageId};
    }

    FrameOperationResult RhiRenderBackendBase::DiscardFrameSlot(BackendFrameSlot slot) noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (auto err = state->ValidateSlotLocked(slot, /*allowTerminal=*/true))
            return std::move(*err);
        auto &s = state->slots[slot.slot];
        if (!s.borrower.expired() || s.ticket)
            return MakeError(FrameErrorCode::INVALID_STATE, "Cannot discard slot while compiled plan or encoding is active");
        s.issuedRecording = nullptr;
        s.issuedPlan      = nullptr;
        s.issuedIdentity  = {};
        s.phase           = SlotPhase::IDLE;
        return FrameOperationComplete{};
    }

    FrameCompileResult RhiRenderBackendBase::CompileFrame(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph) noexcept
    {
        if (!graph)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "FrozenFrameGraph is null");

        ResolvedFrameGraphHandles resolved;
        {
            std::lock_guard flock(state->frameMutex);
            if (auto err = state->ValidateCompileSlotLocked(slot))
                return std::move(*err);

            auto analyzed = AnalyzeFrameGraph(*graph);
            if (auto *err = std::get_if<FrameError>(&analyzed))
                return std::move(*err);
            const auto &analysis = std::get<FrameGraphAnalysis>(analyzed);
            if (analysis.livePasses.empty() && analysis.usedBuffers.empty() && analysis.usedImages.empty())
                return FrameNoWork{};

            auto &s = state->slots[slot.slot];
            if (s.usedForPlan) {
                if ((s.issued || s.needsPoolReset) && s.pool) {
                    const auto reset = s.pool->TryReset();
                    if (!reset.Succeeded()) {
                        if (reset.error.code == GpuErrorCode::DEVICE_LOST)
                            state->deviceLost.store(true, std::memory_order_release);
                        state->terminal.store(true, std::memory_order_release);
                        return MakeError(reset.error.code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                                         "Failed to reset command pool on slot recompile", reset.error);
                    }
                }
                s.issued         = 0;
                s.needsPoolReset = false;
                s.scratchCursor  = 0;
                if (auto resetRes = ResetSlotResources(slot.slot); auto *err = std::get_if<FrameError>(&resetRes)) {
                    ObserveFailure(*err);
                    return std::move(*err);
                }
                s.usedForPlan = false;
            }

            // Resolve and validate live graph handles atomically under resourceMutex.
            std::lock_guard rlock(state->resourceMutex);
            const uint32_t  epoch = state->deviceEpoch.load(std::memory_order_acquire);
            const auto     &data  = graph->GetData();
            resolved.buffers.resize(data.buffers.size());
            resolved.images.resize(data.images.size());

            for (const uint32_t i : analysis.usedBuffers) {
                const auto &input = data.buffers[i];
                if (input.transient)
                    continue;
                const auto *rec = state->buffers.Find(input.buffer, epoch);
                if (!rec)
                    return MakeError(FrameErrorCode::STALE_LEASE, "Graph references invalid, stale, or foreign-epoch buffer handle");
                if (rec->native->GetDevice() != &state->device)
                    return MakeError(FrameErrorCode::WRONG_CONTEXT, "Buffer belongs to another device");
                if (input.size != rec->desc.size)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Graph buffer size does not match native buffer");
                if ((input.usage.value & ~rec->desc.usage.value) != 0)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Graph buffer declares usage bits unsupported by native buffer");
                resolved.buffers[i] = rec->native;
            }

            for (const uint32_t i : analysis.usedImages) {
                const auto &input = data.images[i];
                if (input.transient)
                    continue;
                if (input.surface.IsValid()) {
                    const auto *surf = state->surfaces.Find(input.surface, epoch);
                    if (!surf)
                        return MakeError(FrameErrorCode::STALE_LEASE, "Graph references invalid or stale surface handle");
                    const auto acqIt = std::find_if(surf->activeAcquires.begin(), surf->activeAcquires.end(), [&](const SurfaceAcquireEntry &e) {
                        return e.acquireSerial == input.surfaceAcquireSerial && !e.submitted;
                    });
                    if (acqIt == surf->activeAcquires.end())
                        return MakeError(FrameErrorCode::STALE_LEASE, "Graph references inactive or already-submitted surface acquire serial");
                    if (input.image.IsValid() && input.image != acqIt->imageHandle)
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Graph image handle does not match acquired surface image");
                    const auto *imgRec = state->images.Find(acqIt->imageHandle, epoch);
                    if (!imgRec)
                        return MakeError(FrameErrorCode::STALE_LEASE, "Acquired surface image handle is no longer alive");
                    if (imgRec->desc.format != input.descriptor.format || imgRec->desc.extent.width != input.descriptor.extent.width ||
                        imgRec->desc.extent.height != input.descriptor.extent.height || imgRec->desc.extent.depth != input.descriptor.extent.depth)
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Graph surface image descriptor does not match acquired image");
                    resolved.images[i] = imgRec->backing;
                    if (surf->swapChainPin)
                        resolved.pins.push_back(surf->swapChainPin);
                } else {
                    const auto *rec = state->images.Find(input.image, epoch);
                    if (!rec)
                        return MakeError(FrameErrorCode::STALE_LEASE, "Graph references invalid, stale, or foreign-epoch image handle");
                    if (rec->surfaceOwned) {
                        const auto *surf = state->surfaces.Find(rec->surfaceHandle, epoch);
                        if (!surf ||
                            std::none_of(surf->activeAcquires.begin(), surf->activeAcquires.end(), [&](const SurfaceAcquireEntry &e) {
                                return e.acquireSerial == rec->surfaceAcquireSerial && !e.submitted;
                            }))
                            return MakeError(FrameErrorCode::STALE_LEASE, "Surface-backed image acquire is no longer active");
                    }
                    const auto &nativeDesc = rec->backing->GetDescriptor();
                    if (nativeDesc.imageType != input.descriptor.imageType || nativeDesc.format != input.descriptor.format ||
                        nativeDesc.extent.width != input.descriptor.extent.width || nativeDesc.extent.height != input.descriptor.extent.height ||
                        nativeDesc.extent.depth != input.descriptor.extent.depth || nativeDesc.mipLevels != input.descriptor.mipLevels ||
                        nativeDesc.arrayLayers != input.descriptor.arrayLayers || nativeDesc.samples != input.descriptor.samples ||
                        (input.descriptor.usage.value & ~nativeDesc.usage.value) != 0)
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Graph image descriptor does not match native image");
                    resolved.images[i] = rec->backing;
                }
            }

            auto resolveShader = [&](ShaderHandle sh) -> std::optional<FrameError> {
                if (!sh.IsValid())
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Pass references invalid shader handle");
                if (resolved.shaders.contains(sh))
                    return std::nullopt;
                const auto *rec = state->shaders.Find(sh, epoch);
                if (!rec)
                    return MakeError(FrameErrorCode::STALE_LEASE, "Pass references invalid, stale, or foreign-epoch shader handle");
                if (const auto *metaRefl = data.FindShaderReflection(sh);
                    metaRefl && ShaderReflectionFingerprint(*metaRefl) != ShaderReflectionFingerprint(*rec->reflection))
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Graph shader reflection metadata does not match native shader");
                resolved.shaders.emplace(sh, rec->native);
                return std::nullopt;
            };
            auto resolveGroups = [&](const FrameBindingGroups &groups) -> std::optional<FrameError> {
                for (const auto &use : groups) {
                    if (!use.group)
                        continue;
                    const auto &gdata = use.group->GetData();
                    if (auto err = resolveShader(gdata.layoutOwner))
                        return err;
                    for (const auto &smp : gdata.samplers) {
                        if (resolved.samplers.contains(smp.sampler))
                            continue;
                        const auto *rec = state->samplers.Find(smp.sampler, epoch);
                        if (!rec)
                            return MakeError(FrameErrorCode::STALE_LEASE, "Binding group references invalid, stale, or foreign-epoch sampler handle");
                        if (const auto *metaDesc = data.FindSamplerDesc(smp.sampler); metaDesc && !(*metaDesc == rec->desc))
                            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Graph sampler metadata does not match native sampler");
                        resolved.samplers.emplace(smp.sampler, rec->native);
                    }
                }
                return std::nullopt;
            };

            for (const uint32_t passIndex : analysis.livePasses) {
                const auto &pass = data.passes[passIndex];
                if (const auto *raster = std::get_if<FrameRasterPass>(&pass)) {
                    for (const auto &draw : raster->draws) {
                        if (auto err = resolveShader(draw.shader))
                            return std::move(*err);
                        if (auto err = resolveGroups(draw.groups))
                            return std::move(*err);
                    }
                } else if (const auto *compute = std::get_if<FrameComputePass>(&pass)) {
                    if (auto err = resolveShader(compute->shader))
                        return std::move(*err);
                    if (auto err = resolveGroups(compute->groups))
                        return std::move(*err);
                }
            }
        }

        BeginCompileTransaction(slot);
        auto compiledResult = CompileGraph(slot, std::move(graph), resolved);
        if (auto *error = std::get_if<FrameError>(&compiledResult)) {
            ObserveFailure(*error);
            if (auto failure = RollbackCompileTransaction(slot); failure && !IsDeviceLostError(*error))
                return std::move(*failure);
            return std::move(*error);
        }
        if (std::holds_alternative<FrameNoWork>(compiledResult)) {
            if (auto failure = RollbackCompileTransaction(slot))
                return std::move(*failure);
            return FrameNoWork{};
        }

        auto compiled = std::move(std::get<BackendCompilePlan>(compiledResult));

        // Reserve plan & validate tracked persistent resource boundary states.
        // Release frameMutex before RollbackCompileTransaction to preserve lock order.
        std::optional<FrameError> reserveError;
        {
            std::lock_guard flock(state->frameMutex);
            if (auto err = state->ValidateCompileSlotLocked(slot)) {
                reserveError = std::move(*err);
            } else if (!compiled.graph || !compiled.graph->GetId() || state->recordingId == UINT64_MAX ||
                       compiled.imageContents.size() != compiled.graph->GetData().images.size()) {
                reserveError = MakeError(FrameErrorCode::INVALID_STATE, "Compiled plan metadata is inconsistent");
            } else {
                std::shared_ptr<FrameStateChanges> changes;
                if (!state->trackedBuffers.empty() || !state->trackedImages.empty()) {
                    changes          = std::make_shared<FrameStateChanges>();
                    const auto &data = compiled.graph->GetData();
                    for (size_t i = 0; i < compiled.resources->buffers.size() && !reserveError; ++i) {
                        if (!compiled.resources->buffers[i] || data.buffers[i].transient)
                            continue;
                        const auto it = state->trackedBuffers.find(data.buffers[i].buffer);
                        if (it == state->trackedBuffers.end())
                            continue;
                        if (it->second.snapshot.accepted != data.buffers[i].initial) {
                            reserveError = MakeError(FrameErrorCode::INVALID_STATE, "Buffer initial state differs from accepted queue state");
                            break;
                        }
                        changes->buffers.push_back({data.buffers[i].buffer, data.buffers[i].final});
                    }
                    for (size_t i = 0; i < compiled.resources->images.size() && !reserveError; ++i) {
                        if (!compiled.resources->images[i] || data.images[i].transient)
                            continue;
                        const ImageHandle imgHandle = data.images[i].image;
                        const auto        it        = state->trackedImages.find(imgHandle);
                        if (it == state->trackedImages.end())
                            continue;
                        if (it->second.snapshot.acceptedContents) {
                            const auto requested = ResolveInitializedImageContents(data.images[i]);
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
                            if (reserveError)
                                break;
                        }
                        if (!compiled.imageContents[i] || it->second.snapshot.accepted != data.images[i].initial) {
                            reserveError = MakeError(FrameErrorCode::INVALID_STATE, "Image initial state differs from accepted queue state");
                            break;
                        }
                        changes->images.push_back({imgHandle, data.images[i].final, compiled.imageContents[i]});
                    }
                }

                if (!reserveError) {
                    auto          &s = state->slots[slot.slot];
                    FramePlanLease lease{{slot, compiled.graph->GetId(), ++state->recordingId}, std::make_shared<const uint8_t>(0), std::move(changes)};
                    s.issuedRecording     = nullptr;
                    s.borrower            = lease.borrower;
                    s.usedForPlan         = true;
                    *compiled.reservation = std::move(lease);
                    s.issuedPlan          = compiled.plan.get();
                    s.issuedIdentity      = compiled.plan->GetIdentity();
                    return std::move(compiled.plan);
                }
            }
        }
        if (auto failure = RollbackCompileTransaction(slot))
            return std::move(*failure);
        return std::move(*reserveError);
    }

    FrameDispatchResult RhiRenderBackendBase::DispatchEncode(std::unique_ptr<BackendCompiledFrame> &compiled, ThreadPool *framePool) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        if (!compiled)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Compiled frame is null");
        return DispatchBackendEncode(compiled, framePool);
    }

    FrameCollectResult RhiRenderBackendBase::TryCollectEncode(const EncodingTicket &ticket) noexcept
    {
        return PollBackendEncode(ticket);
    }

    FrameOperationResult RhiRenderBackendBase::CancelEncode(const EncodingTicket &ticket) noexcept
    {
        return CancelBackendEncode(ticket);
    }

    FrameSubmitResult RhiRenderBackendBase::SubmitFrame(std::unique_ptr<RecordedFrame>     &recorded,
                                                        std::span<const SurfacePresentItem> presents,
                                                        std::span<const ReadbackRequest>    readbacks) noexcept
    {
        if (!recorded)
            return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "RecordedFrame is null")};
        if (state->deviceLost.load(std::memory_order_acquire))
            return SubmissionRejected{MakeError(FrameErrorCode::DEVICE_LOST, "Device lost")};

        std::lock_guard flock(state->frameMutex);
        if (state->terminal.load(std::memory_order_acquire))
            return SubmissionRejected{MakeError(FrameErrorCode::INVALID_STATE, "Backend is in terminal error state")};

        const auto identity = recorded->GetIdentity();
        if (auto err = state->ValidateSlotLocked(identity.slot))
            return SubmissionRejected{std::move(*err)};

        auto &slot = state->slots[identity.slot.slot];
        if (recorded.get() != slot.issuedRecording || slot.borrower.expired())
            return SubmissionRejected{MakeError(FrameErrorCode::INVALID_STATE, "RecordedFrame does not match active slot")};
        auto *frame = static_cast<SlotRecording *>(recorded.get());
        if (slot.borrower.lock() != frame->borrower)
            return SubmissionRejected{MakeError(FrameErrorCode::INVALID_STATE, "RecordedFrame borrower mismatch")};

        // 1. Validate surface presents and collect acquire/render semaphores.
        std::vector<SwapChain *>                  presentSwapChains;
        std::vector<uint64_t>                     presentSerials;
        std::vector<PendingSurfacePresent>        pendingPresents;
        std::vector<SemaphoreSubmitInfo>          presentWaits;
        std::vector<SemaphoreSubmitInfo>          presentSignals;
        std::vector<std::pair<SurfaceHandle, uint64_t>> seenPresents;
        {
            std::lock_guard rlock(state->resourceMutex);
            const uint32_t  epoch = state->deviceEpoch.load(std::memory_order_acquire);

            // Ensure any surface-backed image imported into the recorded graph is accounted for in presents.
            if (frame->hasReceipt && frame->receipt.graph) {
                for (const auto &img : frame->receipt.graph->GetData().images) {
                    SurfaceHandle surfH = img.surface;
                    uint64_t      acqS  = img.surfaceAcquireSerial;
                    if (!surfH.IsValid() && !img.transient && img.image.IsValid()) {
                        if (const auto *rec = state->images.Find(img.image, epoch); rec && rec->surfaceOwned) {
                            surfH = rec->surfaceHandle;
                            acqS  = rec->surfaceAcquireSerial;
                        }
                    }
                    if (surfH.IsValid()) {
                        const bool listed = std::any_of(presents.begin(), presents.end(), [&](const SurfacePresentItem &p) {
                            return p.surface == surfH && p.acquireSerial == acqS;
                        });
                        if (!listed)
                            return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT,
                                                                "Graph references acquired surface image missing from SubmitFrame presents")};
                    }
                }
            }

            presentSwapChains.reserve(presents.size());
            presentSerials.reserve(presents.size());
            pendingPresents.reserve(presents.size());
            for (const auto &item : presents) {
                if (std::any_of(seenPresents.begin(), seenPresents.end(),
                                [&](const auto &p) { return p.first == item.surface && p.second == item.acquireSerial; }))
                    return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Duplicate surface present item")};
                seenPresents.emplace_back(item.surface, item.acquireSerial);

                auto *surf = state->surfaces.Find(item.surface, epoch);
                if (!surf || !surf->swapChain)
                    return SubmissionRejected{MakeError(FrameErrorCode::STALE_LEASE, "Present references invalid or stale surface handle")};
                auto acqIt = std::find_if(surf->activeAcquires.begin(), surf->activeAcquires.end(), [&](const SurfaceAcquireEntry &e) {
                    return e.acquireSerial == item.acquireSerial && !e.submitted;
                });
                if (acqIt == surf->activeAcquires.end())
                    return SubmissionRejected{MakeError(FrameErrorCode::INVALID_STATE, "Present references unknown or already-submitted acquire serial")};
                if (acqIt->acquired)
                    presentWaits.push_back({acqIt->acquired, 0, PipelineStageBit::TOP});
                if (acqIt->rendered)
                    presentSignals.push_back({acqIt->rendered, 0, PipelineStageBit::BOTTOM});
                presentSwapChains.push_back(surf->swapChain.Get());
                presentSerials.push_back(item.acquireSerial);
                pendingPresents.push_back({item.surface, item.acquireSerial, acqIt->imageHandle, surf->swapChainPin, false});
            }
        }

        // 2. Validate and prepare readbacks.
        struct PreparedReadback {
            ReadbackRequest   req;
            BufferPtr         srcBuffer;
            FrameImageBacking srcImage;
            BackendImageDesc  imgDesc;
            CopyBufferState   knownBufferState = CopyBufferState::COPY_DESTINATION;
            ImageLayout       knownLayout      = ImageLayout::TRANSFER_SRC;
            bool              needsGpuCopy     = true;
            PendingReadback   pending;
        };
        std::vector<PreparedReadback> preparedReadbacks;
        bool                          anyNeedsGpuCopy = false;
        if (!readbacks.empty()) {
            preparedReadbacks.reserve(readbacks.size());
            std::lock_guard rlock(state->resourceMutex);
            const uint32_t  epoch = state->deviceEpoch.load(std::memory_order_acquire);
            for (const auto &req : readbacks) {
                if (req.kind >= ReadbackKind::END)
                    return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid readback kind")};
                PreparedReadback prep{};
                prep.req               = req;
                prep.pending.requestId = req.requestId;
                prep.pending.kind      = req.kind;
                if (req.kind == ReadbackKind::BUFFER) {
                    const auto *rec = state->buffers.Find(req.buffer, epoch);
                    if (!rec)
                        return SubmissionRejected{MakeError(FrameErrorCode::STALE_LEASE, "Readback references invalid or stale buffer handle")};
                    if (!req.size || req.offset > rec->desc.size || req.size > rec->desc.size - req.offset)
                        return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Buffer readback range exceeds buffer bounds")};
                    prep.srcBuffer               = rec->native;
                    prep.pending.payloadBytes    = req.size;
                    prep.pending.tightRowBytes   = req.size;
                    prep.pending.alignedRowBytes = req.size;
                    prep.pending.rowCount        = 1;
                    prep.pending.depthSlices     = 1;
                    // Host-readable buffers are read directly once the submission fence signals without an extra GPU copy.
                    if (rec->desc.memory == MemoryType::GPU_TO_CPU || rec->desc.memory == MemoryType::CPU_ONLY) {
                        prep.needsGpuCopy          = false;
                        prep.pending.staging       = rec->native;
                        prep.pending.stagingOffset = req.offset;
                    } else {
                        if (!rec->desc.usage.TestBit(BufferUsageFlagBit::TRANSFER_SRC))
                            return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT,
                                                                "GPU buffer readback requires TRANSFER_SRC usage")};
                        prep.needsGpuCopy = true;
                        anyNeedsGpuCopy   = true;
                        if (frame->hasReceipt && frame->receipt.graph) {
                            for (const auto &gBuf : frame->receipt.graph->GetData().buffers) {
                                if (!gBuf.transient && gBuf.buffer == req.buffer) {
                                    prep.knownBufferState = gBuf.final;
                                    break;
                                }
                            }
                        } else if (const auto it = state->trackedBuffers.find(req.buffer); it != state->trackedBuffers.end()) {
                            prep.knownBufferState = it->second.snapshot.accepted;
                        }
                    }
                } else {
                    const auto *rec = state->images.Find(req.image, epoch);
                    if (!rec)
                        return SubmissionRejected{MakeError(FrameErrorCode::STALE_LEASE, "Readback references invalid or stale image handle")};
                    const uint32_t mip    = req.subRange.baseLevel;
                    const uint32_t layer  = req.subRange.baseLayer;
                    const uint32_t levels = req.subRange.levels ? req.subRange.levels : 1u;
                    const uint32_t layers = req.subRange.layers ? req.subRange.layers : 1u;
                    if (levels != 1u || layers != 1u || mip >= rec->desc.mipLevels || layer >= rec->desc.arrayLayers)
                        return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image readback subresource out of bounds")};
                    const uint32_t mipW = std::max(1u, rec->desc.extent.width >> mip);
                    const uint32_t mipH = std::max(1u, rec->desc.extent.height >> mip);
                    const uint32_t mipD = std::max(1u, rec->desc.extent.depth >> mip);
                    Extent3D       ext  = req.extent;
                    if (!ext.width && !ext.height && !ext.depth)
                        ext = {mipW, mipH, mipD};
                    if (!ext.width || !ext.height || !ext.depth || ext.width > mipW || ext.height > mipH || ext.depth > mipD)
                        return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image readback extent exceeds mip bounds")};
                    const auto    &fmt = GetImageFormatInfo(rec->desc.format);
                    const uint32_t bw  = std::max(1u, fmt.blockWidth);
                    const uint32_t bh  = std::max(1u, fmt.blockHeight);
                    if (!fmt.blockSize)
                        return SubmissionRejected{MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image format has zero block size")};
                    const uint64_t bx           = (ext.width + bw - 1) / bw;
                    const uint64_t by           = (ext.height + bh - 1) / bh;
                    const uint64_t tightRow     = bx * fmt.blockSize;
                    const uint64_t alignedRow   = AlignUpU64(tightRow, 256u);
                    prep.req.extent             = ext;
                    prep.srcImage               = rec->backing;
                    prep.imgDesc                = rec->desc;
                    prep.needsGpuCopy           = true;
                    anyNeedsGpuCopy             = true;
                    prep.pending.tightRowBytes  = tightRow;
                    prep.pending.alignedRowBytes = alignedRow;
                    prep.pending.rowCount       = static_cast<uint32_t>(by);
                    prep.pending.depthSlices    = ext.depth;
                    prep.pending.payloadBytes   = tightRow * by * ext.depth;
                    // Infer known post-graph layout from graph final layout or tracked image state.
                    if (frame->hasReceipt && frame->receipt.graph) {
                        for (const auto &gImg : frame->receipt.graph->GetData().images) {
                            if (!gImg.transient && gImg.image == req.image) {
                                prep.knownLayout = gImg.final.At(layer * rec->desc.mipLevels + mip);
                                break;
                            }
                        }
                    } else if (const auto it = state->trackedImages.find(req.image); it != state->trackedImages.end()) {
                        prep.knownLayout = it->second.snapshot.accepted.At(layer * rec->desc.mipLevels + mip);
                    }
                }
                preparedReadbacks.push_back(std::move(prep));
            }
        }

        // Allocate staging buffers and record tail readback CommandBuffer when GPU copies are needed.
        std::vector<PendingReadback>       slotReadbacks;
        std::vector<CounterPtr<RefObject>> extraPins;
        CommandBuffer                     *tailReadbackCmd = nullptr;
        if (!preparedReadbacks.empty()) {
            slotReadbacks.reserve(preparedReadbacks.size());
            if (anyNeedsGpuCopy) {
                if (!slot.readbackPool) {
                    slot.readbackPool.reset(state->device.CreateCommandPool(QueueType::GRAPHICS));
                    if (!slot.readbackPool)
                        return SubmissionRejected{MakeError(FrameErrorCode::OUT_OF_MEMORY, "Failed to create readback command pool")};
                    slot.readbackPoolDirty = false;
                } else if (slot.readbackPoolDirty) {
                    const auto reset = slot.readbackPool->TryReset();
                    if (!reset.Succeeded()) {
                        const bool lost = reset.error.code == GpuErrorCode::DEVICE_LOST;
                        if (lost)
                            state->deviceLost.store(true, std::memory_order_release);
                        state->terminal.store(true, std::memory_order_release);
                        return SubmissionRejected{MakeError(lost ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::SUBMIT_REJECTED,
                                                            "Failed to reset readback command pool before retry", reset.error)};
                    }
                    slot.readbackPoolDirty = false;
                }
                if (!slot.readbackCommand) {
                    slot.readbackCommand = slot.readbackPool->Allocate();
                    if (!slot.readbackCommand)
                        return SubmissionRejected{MakeError(FrameErrorCode::OUT_OF_MEMORY, "Failed to allocate readback command buffer")};
                }
                for (auto &prep : preparedReadbacks) {
                    if (!prep.needsGpuCopy)
                        continue;
                    Buffer::Descriptor stDesc{};
                    stDesc.size          = prep.pending.alignedRowBytes * prep.pending.rowCount * prep.pending.depthSlices;
                    stDesc.usage         = BufferUsageFlagBit::TRANSFER_DST;
                    stDesc.memory        = MemoryType::GPU_TO_CPU;
                    prep.pending.staging = BufferPtr(state->device.CreateBuffer(stDesc));
                    if (!prep.pending.staging)
                        return SubmissionRejected{MakeError(FrameErrorCode::OUT_OF_MEMORY, "Failed to allocate readback staging buffer")};
                }

                slot.readbackPoolDirty = true;
                slot.readbackCommand->Begin();
                {
                    BarrierInfo preBarrier{};
                    preBarrier.srcStage = PipelineStageBit::NONE;
                    preBarrier.dstStage = PipelineStageBit::TRANSFER;
                    for (const auto &prep : preparedReadbacks) {
                        if (!prep.needsGpuCopy)
                            continue;
                        if (prep.req.kind == ReadbackKind::BUFFER) {
                            const AccessFlags srcAcc = CopyBufferStateToAccessFlags(prep.knownBufferState);
                            if (srcAcc != AccessFlagBit::COPY_SRC) {
                                preBarrier.srcStage |= AccessFlagsToStageFlags(srcAcc);
                                BufferBarrierInfo bb{};
                                bb.buffer    = prep.srcBuffer.Get();
                                bb.offset    = prep.req.offset;
                                bb.range     = prep.req.size;
                                bb.srcAccess = srcAcc;
                                bb.dstAccess = AccessFlagBit::COPY_SRC;
                                preBarrier.bufferBarriers.push_back(bb);
                            }
                        } else if (prep.knownLayout != ImageLayout::TRANSFER_SRC) {
                            const AccessFlags srcAcc = ImageLayoutToAccessFlags(prep.knownLayout, state->device.GetAPI(), prep.imgDesc.usage);
                            preBarrier.srcStage |=
                                (srcAcc == AccessFlagBit::NONE ? PipelineStageFlags(PipelineStageBit::BOTTOM) : AccessFlagsToStageFlags(srcAcc));
                            const auto       aspect = GetImageFormatInfo(prep.imgDesc.format).hasDepth ? AspectFlagBit::DEPTH_BIT : AspectFlagBit::COLOR_BIT;
                            ImageBarrierInfo ib{};
                            ib.image     = prep.srcImage.Get();
                            ib.oldLayout = prep.knownLayout;
                            ib.newLayout = ImageLayout::TRANSFER_SRC;
                            ib.srcAccess = srcAcc;
                            ib.dstAccess = AccessFlagBit::COPY_SRC;
                            ib.subRange  = {prep.req.subRange.baseLevel, 1, prep.req.subRange.baseLayer, 1, aspect};
                            preBarrier.imageBarriers.push_back(ib);
                        }
                    }
                    if (!preBarrier.bufferBarriers.empty() || !preBarrier.imageBarriers.empty()) {
                        if (preBarrier.srcStage == PipelineStageFlags{})
                            preBarrier.srcStage = PipelineStageBit::TOP;
                        slot.readbackCommand->PipelineBarrier(preBarrier);
                    }

                    auto blit = slot.readbackCommand->CreateBlitEncoder();
                    for (const auto &prep : preparedReadbacks) {
                        if (!prep.needsGpuCopy)
                            continue;
                        if (prep.req.kind == ReadbackKind::BUFFER) {
                            blit->CopyBuffer(prep.srcBuffer.Get(), prep.pending.staging.Get(), prep.req.size, prep.req.offset, 0);
                            extraPins.emplace_back(prep.srcBuffer.Get());
                        } else {
                            const auto      &fmt       = GetImageFormatInfo(prep.imgDesc.format);
                            const uint32_t   bw        = std::max(1u, fmt.blockWidth);
                            const uint32_t   rowTexels = static_cast<uint32_t>((prep.pending.alignedRowBytes / fmt.blockSize) * bw);
                            const auto       aspect    = fmt.hasDepth ? AspectFlagBit::DEPTH_BIT : AspectFlagBit::COLOR_BIT;
                            BufferImageCopy  region{};
                            region.bufferOffset      = 0;
                            region.bufferRowLength   = rowTexels;
                            region.bufferImageHeight = prep.req.extent.height;
                            region.imageOffset       = {0, 0, 0};
                            region.imageExtent       = prep.req.extent;
                            region.subRange          = {prep.req.subRange.baseLevel, prep.req.subRange.baseLayer, 1, aspect};
                            blit->CopyImageToBuffer(prep.srcImage.Get(), prep.pending.staging.Get(), {region});
                            if (prep.srcImage.owned)
                                extraPins.emplace_back(prep.srcImage.owned.Get());
                        }
                    }

                    // Restore resource states back to known post-graph states if changed.
                    BarrierInfo postBarrier{};
                    postBarrier.srcStage = PipelineStageBit::TRANSFER;
                    postBarrier.dstStage = PipelineStageBit::NONE;
                    for (const auto &prep : preparedReadbacks) {
                        if (!prep.needsGpuCopy)
                            continue;
                        if (prep.req.kind == ReadbackKind::BUFFER) {
                            const AccessFlags dstAcc = CopyBufferStateToAccessFlags(prep.knownBufferState);
                            if (dstAcc != AccessFlagBit::COPY_SRC) {
                                postBarrier.dstStage |= AccessFlagsToStageFlags(dstAcc);
                                BufferBarrierInfo bb{};
                                bb.buffer    = prep.srcBuffer.Get();
                                bb.offset    = prep.req.offset;
                                bb.range     = prep.req.size;
                                bb.srcAccess = AccessFlagBit::COPY_SRC;
                                bb.dstAccess = dstAcc;
                                postBarrier.bufferBarriers.push_back(bb);
                            }
                        } else if (prep.knownLayout != ImageLayout::TRANSFER_SRC && prep.knownLayout != ImageLayout::UNDEFINED) {
                            const AccessFlags dstAcc = ImageLayoutToAccessFlags(prep.knownLayout, state->device.GetAPI(), prep.imgDesc.usage);
                            postBarrier.dstStage |=
                                (dstAcc == AccessFlagBit::NONE ? PipelineStageFlags(PipelineStageBit::TOP) : AccessFlagsToStageFlags(dstAcc));
                            const auto       aspect = GetImageFormatInfo(prep.imgDesc.format).hasDepth ? AspectFlagBit::DEPTH_BIT : AspectFlagBit::COLOR_BIT;
                            ImageBarrierInfo ib{};
                            ib.image     = prep.srcImage.Get();
                            ib.oldLayout = ImageLayout::TRANSFER_SRC;
                            ib.newLayout = prep.knownLayout;
                            ib.srcAccess = AccessFlagBit::COPY_SRC;
                            ib.dstAccess = dstAcc;
                            ib.subRange  = {prep.req.subRange.baseLevel, 1, prep.req.subRange.baseLayer, 1, aspect};
                            postBarrier.imageBarriers.push_back(ib);
                        }
                    }
                    if (!postBarrier.bufferBarriers.empty() || !postBarrier.imageBarriers.empty()) {
                        if (postBarrier.dstStage == PipelineStageFlags{})
                            postBarrier.dstStage = PipelineStageBit::BOTTOM;
                        slot.readbackCommand->PipelineBarrier(postBarrier);
                    }
                }
                slot.readbackCommand->End();
                tailReadbackCmd = slot.readbackCommand;
            }

            for (auto &prep : preparedReadbacks) {
                if (prep.pending.staging)
                    extraPins.emplace_back(prep.pending.staging.Get());
                slotReadbacks.push_back(std::move(prep.pending));
            }
        }

        // 3. Build SubmitInfo, invoke backend pre-submit hook (async upload sync + Metal presentDrawable), and submit.
        SubmitInfo submission = frame->submission;
        if (tailReadbackCmd)
            submission.commandBuffers.push_back(tailReadbackCmd);
        submission.waitSemaphores.insert(submission.waitSemaphores.end(), presentWaits.begin(), presentWaits.end());
        submission.signalSemaphores.insert(submission.signalSemaphores.end(), presentSignals.begin(), presentSignals.end());

        std::vector<uint8_t> handledPresents(presents.size(), 0u);
        OnBeforeQueueSubmit(submission, presents, presentSwapChains, presentSerials, extraPins, handledPresents);

        const auto fenceReset = slot.fence->TryReset();
        if (!fenceReset.Succeeded()) {
            OnQueueSubmitOutcome(false);
            const bool lost = fenceReset.error.code == GpuErrorCode::DEVICE_LOST;
            if (lost) {
                state->deviceLost.store(true, std::memory_order_release);
                state->terminal.store(true, std::memory_order_release);
            }
            return SubmissionRejected{MakeError(lost ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::SUBMIT_REJECTED,
                                                "Failed to reset submission fence", fenceReset.error)};
        }

        submission.fence      = slot.fence.Get();
        const auto submitRes  = state->graphicsQueue->TrySubmit(submission);
        if (submitRes.status == QueueSubmitStatus::REJECTED) {
            OnQueueSubmitOutcome(false);
            const bool lost = submitRes.error.code == GpuErrorCode::DEVICE_LOST;
            if (lost) {
                state->deviceLost.store(true, std::memory_order_release);
                state->terminal.store(true, std::memory_order_release);
            }
            return SubmissionRejected{MakeError(lost ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::SUBMIT_REJECTED,
                                                "Native queue submission rejected", submitRes.error)};
        }
        OnQueueSubmitOutcome(true);

        const uint64_t newSerial = AllocateSubmissionSerial();
        slot.token               = {identity.slot, newSerial};
        for (auto &pin : extraPins)
            frame->resources.push_back(std::move(pin));
        slot.retained         = std::move(recorded);
        frame->receipt        = {};
        frame->hasReceipt     = false;
        slot.pendingReadbacks = std::move(slotReadbacks);

        // Mark acquired surfaces as submitted under resourceMutex.
        if (!pendingPresents.empty()) {
            std::lock_guard rlock(state->resourceMutex);
            const uint32_t  epoch = state->deviceEpoch.load(std::memory_order_acquire);
            for (size_t i = 0; i < pendingPresents.size(); ++i) {
                if (auto *surf = state->surfaces.Find(pendingPresents[i].surface, epoch)) {
                    for (auto &acq : surf->activeAcquires) {
                        if (acq.acquireSerial == pendingPresents[i].acquireSerial) {
                            acq.submitted = true;
                            if (handledPresents[i]) {
                                acq.presented              = true;
                                pendingPresents[i].presented = true;
                            }
                            break;
                        }
                    }
                }
            }
        }

        if (submitRes.status == QueueSubmitStatus::INDETERMINATE) {
            if (frame->onIndeterminate) {
                frame->onIndeterminate();
                frame->onIndeterminate = {};
            }
            frame->onAccepted = {};
            slot.pendingPresents.clear();
            slot.phase = SlotPhase::QUARANTINED;
            state->terminal.store(true, std::memory_order_release);
            return SubmissionIndeterminate{slot.token, MakeError(FrameErrorCode::SUBMIT_UNCERTAIN, "Queue submission indeterminate", submitRes.error)};
        }

        // Advance tracked resource accepted states.
        if (frame->states) {
            for (const auto &bc : frame->states->buffers) {
                if (const auto it = state->trackedBuffers.find(bc.handle); it != state->trackedBuffers.end()) {
                    it->second.snapshot.accepted       = bc.final;
                    it->second.snapshot.acceptedSerial = newSerial;
                    ++it->second.pending;
                }
            }
            for (const auto &ic : frame->states->images) {
                if (const auto it = state->trackedImages.find(ic.handle); it != state->trackedImages.end()) {
                    it->second.snapshot.accepted         = ic.final;
                    it->second.snapshot.acceptedContents = ic.contents;
                    it->second.snapshot.acceptedSerial   = newSerial;
                    ++it->second.pending;
                }
            }
        }

        // Issue immediate presentation for backends that present on submission (e.g. Vulkan).
        for (auto &p : pendingPresents) {
            if (!p.presented && p.swapChainPin && *p.swapChainPin) {
                const auto pr = (*p.swapChainPin)->TryPresentFrame(p.acquireSerial, false);
                if (pr.status == PresentationStatus::READY || pr.status == PresentationStatus::OUT_OF_DATE ||
                    pr.status == PresentationStatus::SURFACE_LOST) {
                    p.presented = true;
                } else if (pr.status == PresentationStatus::FAILED && pr.error.code == GpuErrorCode::DEVICE_LOST) {
                    state->deviceLost.store(true, std::memory_order_release);
                    state->terminal.store(true, std::memory_order_release);
                }
            }
        }
        {
            std::lock_guard rlock(state->resourceMutex);
            const uint32_t  epoch = state->deviceEpoch.load(std::memory_order_acquire);
            for (const auto &p : pendingPresents) {
                if (!p.presented)
                    continue;
                if (auto *surf = state->surfaces.Find(p.surface, epoch)) {
                    for (auto &acq : surf->activeAcquires) {
                        if (acq.acquireSerial == p.acquireSerial) {
                            acq.presented = true;
                            break;
                        }
                    }
                }
            }
        }
        slot.pendingPresents = std::move(pendingPresents);

        if (frame->onAccepted) {
            frame->onAccepted();
            frame->onAccepted = {};
        }
        frame->onIndeterminate = {};
        slot.phase             = SlotPhase::SUBMITTED;

        OnPostQueueSubmit(identity.slot.slot, newSerial, slot.fence.Get());
        return SubmissionAccepted{slot.token};
    }

    std::variant<FrameError, uint64_t>
    RhiRenderBackendBase::ExecuteFrame(const std::shared_ptr<const FrozenFrameGraph> &graph, std::span<const ReadbackRequest> readbacks) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");

        // Acquire a slot, draining completed frames (or waiting on oldest in-flight slot) if full.
        BackendFrameSlot slot{};
        for (int attempt = 0; attempt < 3; ++attempt) {
            auto began = BeginFrameSlot();
            if (const auto *err = std::get_if<FrameError>(&began))
                return *err;
            if (const auto *leased = std::get_if<BackendFrameSlot>(&began)) {
                slot = *leased;
                break;
            }
            std::array<FrameCompletion, 8> comps{};
            if (PollCompletedFrames(comps) == 0 && attempt == 1) {
                // Wait for oldest submitted fence so synchronous ExecuteFrame never spuriously starves.
                FencePtr waitFence;
                {
                    std::lock_guard flock(state->frameMutex);
                    uint64_t        minSerial = UINT64_MAX;
                    for (const auto &s : state->slots) {
                        if (s.phase == SlotPhase::SUBMITTED && s.fence && s.token.serial < minSerial) {
                            minSerial = s.token.serial;
                            waitFence = s.fence;
                        }
                    }
                }
                if (waitFence)
                    waitFence->Wait();
                (void)PollCompletedFrames(comps);
            }
        }
        if (!slot.IsValid())
            return MakeError(FrameErrorCode::INVALID_STATE, "No frame slot available for ExecuteFrame");

        if (graph) {
            auto compiled = CompileFrame(slot, graph);
            if (auto *err = std::get_if<FrameError>(&compiled)) {
                (void)DiscardFrameSlot(slot);
                return std::move(*err);
            }
            if (auto *planPtr = std::get_if<std::unique_ptr<BackendCompiledFrame>>(&compiled)) {
                auto dispatched = DispatchEncode(*planPtr, nullptr);
                if (auto *err = std::get_if<FrameError>(&dispatched)) {
                    planPtr->reset();
                    (void)DiscardFrameSlot(slot);
                    return std::move(*err);
                }
                const auto ticket = std::get<EncodingTicket>(dispatched);
                std::unique_ptr<RecordedFrame> recorded;
                for (;;) {
                    auto collected = TryCollectEncode(ticket);
                    if (std::holds_alternative<FramePending>(collected)) {
                        std::this_thread::yield();
                        continue;
                    }
                    if (auto *err = std::get_if<FrameError>(&collected)) {
                        (void)DiscardFrameSlot(slot);
                        return std::move(*err);
                    }
                    if (auto *failed = std::get_if<EncodingFailed>(&collected)) {
                        (void)DiscardFrameSlot(slot);
                        return std::move(failed->error);
                    }
                    if (std::holds_alternative<EncodingCancelled>(collected)) {
                        (void)DiscardFrameSlot(slot);
                        return MakeError(FrameErrorCode::ENCODE_FAILED, "ExecuteFrame encoding cancelled");
                    }
                    recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
                    break;
                }
                auto submitted = SubmitFrame(recorded, {}, readbacks);
                if (auto *accepted = std::get_if<SubmissionAccepted>(&submitted))
                    return accepted->token.serial;
                if (auto *rejected = std::get_if<SubmissionRejected>(&submitted)) {
                    recorded.reset();
                    (void)DiscardFrameSlot(slot);
                    return std::move(rejected->error);
                }
                return std::move(std::get<SubmissionIndeterminate>(submitted).error);
            }
            // FrameNoWork falls through to minimal empty/readback submission below.
        }

        // Empty or FrameNoWork submission (with optional readbacks).
        std::unique_ptr<RecordedFrame> emptyRecorded;
        {
            std::lock_guard flock(state->frameMutex);
            if (auto err = state->ValidateSlotLocked(slot)) {
                return std::move(*err);
            }
            auto &s              = state->slots[slot.slot];
            auto  rec            = std::make_unique<SlotRecording>();
            rec->identity        = {slot, graph ? graph->GetId() : 0u, ++state->recordingId};
            rec->borrower        = std::make_shared<const uint8_t>(0);
            s.borrower           = rec->borrower;
            s.issuedRecording    = rec.get();
            emptyRecorded        = std::move(rec);
        }
        auto submitted = SubmitFrame(emptyRecorded, {}, readbacks);
        if (auto *accepted = std::get_if<SubmissionAccepted>(&submitted))
            return accepted->token.serial;
        if (auto *rejected = std::get_if<SubmissionRejected>(&submitted)) {
            emptyRecorded.reset();
            (void)DiscardFrameSlot(slot);
            return std::move(rejected->error);
        }
        return std::move(std::get<SubmissionIndeterminate>(submitted).error);
    }

    std::variant<FrameError, uint64_t> RhiRenderBackendBase::SubmitUploadBatch(const StreamingUploadBatch &batch) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire))
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        if (batch.queue >= QueueClass::END)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid upload queue class");

        ResolvedUploadBatch resolved{};
        resolved.queue = batch.queue;
        {
            std::lock_guard rlock(state->resourceMutex);
            const uint32_t  epoch = state->deviceEpoch.load(std::memory_order_acquire);

            resolved.buffers.reserve(batch.buffers.size());
            for (const auto &span : batch.buffers) {
                const auto *rec = state->buffers.Find(span.destination, epoch);
                if (!rec)
                    return MakeError(FrameErrorCode::STALE_LEASE, "Upload references invalid or stale buffer handle");
                if (!rec->desc.usage.TestBit(BufferUsageFlagBit::TRANSFER_DST))
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Buffer upload destination lacks TRANSFER_DST usage");
                if (span.dstOffset > rec->desc.size || span.data.size() > rec->desc.size - span.dstOffset)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Buffer upload span exceeds buffer bounds");
                resolved.buffers.push_back({rec->native, span.dstOffset, span.data});
            }

            resolved.images.reserve(batch.images.size());
            for (const auto &span : batch.images) {
                const auto *rec = state->images.Find(span.destination, epoch);
                if (!rec)
                    return MakeError(FrameErrorCode::STALE_LEASE, "Upload references invalid or stale image handle");
                if (rec->surfaceOwned || !rec->backing.owned)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Cannot upload streaming texture data into swapchain image");
                if (!rec->desc.usage.TestBit(ImageUsageFlagBit::TRANSFER_DST))
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload destination lacks TRANSFER_DST usage");
                const auto &desc = rec->desc;
                if (span.mipLevel >= desc.mipLevels || span.arrayLayer >= desc.arrayLayers || !span.imageExtent.width ||
                    !span.imageExtent.height || !span.imageExtent.depth)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload subresource or extent is invalid");
                const uint32_t mipW = std::max(1u, desc.extent.width >> span.mipLevel);
                const uint32_t mipH = std::max(1u, desc.extent.height >> span.mipLevel);
                const uint32_t mipD = std::max(1u, desc.extent.depth >> span.mipLevel);
                if (span.imageOffset.x < 0 || span.imageOffset.y < 0 || span.imageOffset.z < 0 || uint32_t(span.imageOffset.x) >= mipW ||
                    uint32_t(span.imageOffset.y) >= mipH || uint32_t(span.imageOffset.z) >= mipD ||
                    span.imageExtent.width > mipW - uint32_t(span.imageOffset.x) ||
                    span.imageExtent.height > mipH - uint32_t(span.imageOffset.y) ||
                    span.imageExtent.depth > mipD - uint32_t(span.imageOffset.z))
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload rectangle exceeds mip dimensions");
                const auto    &fmt = GetImageFormatInfo(desc.format);
                if (!fmt.blockSize)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload format has zero block size");
                const uint32_t bw  = std::max(1u, fmt.blockWidth);
                const uint32_t bh  = std::max(1u, fmt.blockHeight);
                if (bw > 1 || bh > 1) {
                    const bool badX = (uint32_t(span.imageOffset.x) % bw != 0) ||
                                      ((span.imageExtent.width % bw != 0) && (uint32_t(span.imageOffset.x) + span.imageExtent.width != mipW));
                    const bool badY = (uint32_t(span.imageOffset.y) % bh != 0) ||
                                      ((span.imageExtent.height % bh != 0) && (uint32_t(span.imageOffset.y) + span.imageExtent.height != mipH));
                    if (badX || badY)
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Compressed image upload requires block-aligned offset and extent");
                }
                const uint64_t bx         = (uint64_t(span.imageExtent.width) + bw - 1u) / bw;
                const uint64_t by         = (uint64_t(span.imageExtent.height) + bh - 1u) / bh;
                const uint64_t tightRow   = bx * fmt.blockSize;
                const uint64_t totalRows  = by * span.imageExtent.depth;
                if (span.rowPitch != 0u && span.rowPitch < tightRow)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload rowPitch is smaller than tight row bytes");
                if (tightRow > 0u && totalRows > UINT64_MAX / tightRow)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload size overflows");
                const uint64_t tightBytes = tightRow * totalRows;
                const uint64_t srcPitch   = span.rowPitch ? uint64_t(span.rowPitch) : tightRow;
                if (totalRows > 1u && srcPitch > (UINT64_MAX - tightRow) / (totalRows - 1u))
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload strided size overflows");
                const uint64_t neededBytes = totalRows > 0u ? ((totalRows - 1u) * srcPitch + tightRow) : 0u;
                if (span.data.size() < tightBytes || span.data.size() < neededBytes)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload payload is smaller than required image extent");
                resolved.images.push_back({rec->backing.owned, desc, span.mipLevel, span.arrayLayer, span.imageOffset, span.imageExtent,
                                           span.rowPitch, span.data, span.preserveContents});
            }
        }

        const uint64_t uploadSerial = AllocateSubmissionSerial();
        if (resolved.buffers.empty() && resolved.images.empty()) {
            OnUploadSerialCompleted(uploadSerial);
            return uploadSerial;
        }

        auto res = SubmitNativeUploadBatch(resolved, uploadSerial);
        if (auto *err = std::get_if<FrameError>(&res)) {
            ObserveFailure(*err);
            return std::move(*err);
        }
        return uploadSerial;
    }

    FrameOperationResult RhiRenderBackendBase::SubmitNativeUploadBatch(const ResolvedUploadBatch &batch, uint64_t uploadSerial) noexcept
    {
        // Generic graphics-queue staging fallback if a backend does not override async transfer/copy queue upload.
        std::unique_ptr<CommandPool> pool(state->device.CreateCommandPool(QueueType::GRAPHICS));
        if (!pool)
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Failed to create upload command pool");
        CommandBuffer *cmd = pool->Allocate();
        if (!cmd)
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Failed to allocate upload command buffer");
        FencePtr fence(state->device.CreateFence({false}));
        if (!fence)
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Failed to create upload fence");

        uint64_t totalStagingBytes = 0;
        for (const auto &b : batch.buffers) {
            const uint64_t aligned = AlignUpU64(totalStagingBytes, 16u);
            if (aligned == UINT64_MAX || b.data.size() > UINT64_MAX - aligned)
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Upload staging buffer size overflow");
            totalStagingBytes = aligned + b.data.size();
        }
        for (const auto &img : batch.images) {
            const auto &fmt = GetImageFormatInfo(img.desc.format);
            if (!fmt.blockSize || !img.imageExtent.width || !img.imageExtent.height || !img.imageExtent.depth)
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid image upload format or extent");
            const uint32_t bw         = std::max(1u, fmt.blockWidth);
            const uint32_t bh         = std::max(1u, fmt.blockHeight);
            const uint64_t tightRow   = ((uint64_t(img.imageExtent.width) + bw - 1u) / bw) * fmt.blockSize;
            const uint64_t aligned    = AlignUpU64(tightRow, 256u);
            const uint64_t rows       = (uint64_t(img.imageExtent.height) + bh - 1u) / bh;
            const uint64_t totalRows  = rows * img.imageExtent.depth;
            if (tightRow > 0u && totalRows > UINT64_MAX / tightRow)
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Upload staging buffer size overflow");
            const uint64_t tightBytes = tightRow * totalRows;
            const uint64_t srcPitch   = img.rowPitch ? uint64_t(img.rowPitch) : tightRow;
            if (totalRows > 1u && srcPitch > (UINT64_MAX - tightRow) / (totalRows - 1u))
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload strided size overflows");
            const uint64_t needed = totalRows > 0u ? ((totalRows - 1u) * srcPitch + tightRow) : 0u;
            if ((img.rowPitch != 0u && img.rowPitch < tightRow) || img.data.size() < tightBytes || img.data.size() < needed)
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload payload is smaller than required image extent");
            if (aligned == UINT64_MAX || (aligned > 0u && totalRows > UINT64_MAX / aligned))
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Upload staging buffer size overflow");
            const uint64_t sliceBytes = aligned * totalRows;
            const uint64_t base       = AlignUpU64(totalStagingBytes, 512u);
            if (base == UINT64_MAX || sliceBytes > UINT64_MAX - base)
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Upload staging buffer size overflow");
            totalStagingBytes = base + sliceBytes;
        }
        if (totalStagingBytes == 0u) {
            if (!batch.images.empty())
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload requires nonzero staging size");
            OnUploadSerialCompleted(uploadSerial);
            return FrameOperationComplete{};
        }

        Buffer::Descriptor stDesc{};
        stDesc.size   = totalStagingBytes;
        stDesc.usage  = BufferUsageFlagBit::TRANSFER_SRC;
        stDesc.memory = MemoryType::CPU_TO_GPU;
        BufferPtr staging(state->device.CreateBuffer(stDesc));
        if (!staging)
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Failed to create upload staging buffer");

        uint8_t *mapped = staging->Map();
        if (!mapped)
            return MakeError(FrameErrorCode::INVALID_STATE, "Failed to map upload staging buffer");

        std::vector<uint64_t> bufOffsets(batch.buffers.size(), 0);
        std::vector<uint64_t> imgOffsets(batch.images.size(), 0);
        std::vector<uint32_t> imgRowTexels(batch.images.size(), 0);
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
            const uint64_t aligned  = AlignUpU64(tightRow, 256u);
            const uint64_t rows     = (img.imageExtent.height + bh - 1) / bh;
            const uint64_t srcPitch = img.rowPitch ? img.rowPitch : tightRow;
            cursor                  = AlignUpU64(cursor, 512u);
            imgOffsets[i]           = cursor;
            imgRowTexels[i]         = static_cast<uint32_t>((aligned / fmt.blockSize) * bw);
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

        cmd->Begin();
        {
            if (!batch.images.empty()) {
                BarrierInfo pre{};
                pre.srcStage = PipelineStageBit::TOP;
                pre.dstStage = PipelineStageBit::TRANSFER;
                for (const auto &img : batch.images) {
                    const auto       aspect = GetImageFormatInfo(img.desc.format).hasDepth ? AspectFlagBit::DEPTH_BIT : AspectFlagBit::COLOR_BIT;
                    ImageBarrierInfo ib{};
                    ib.image     = img.image.Get();
                    ib.oldLayout = img.preserveContents ? ImageLayout::SHADER_READ_ONLY : ImageLayout::UNDEFINED;
                    ib.newLayout = ImageLayout::TRANSFER_DST;
                    ib.srcAccess = img.preserveContents ? AccessFlagBit::SRV : AccessFlagBit::NONE;
                    ib.dstAccess = AccessFlagBit::COPY_DST;
                    ib.subRange  = {img.mipLevel, 1, img.arrayLayer, 1, aspect};
                    if (img.preserveContents) {
                        pre.srcStage |= PipelineStageBit::VERTEX_SHADER | PipelineStageBit::FRAGMENT_SHADER | PipelineStageBit::COMPUTE_SHADER;
                    }
                    pre.imageBarriers.push_back(ib);
                }
                cmd->PipelineBarrier(pre);
            }
            auto blit = cmd->CreateBlitEncoder();
            for (size_t i = 0; i < batch.buffers.size(); ++i) {
                if (!batch.buffers[i].data.empty())
                    blit->CopyBuffer(staging.Get(), batch.buffers[i].buffer.Get(), batch.buffers[i].data.size(), bufOffsets[i],
                                     batch.buffers[i].dstOffset);
            }
            for (size_t i = 0; i < batch.images.size(); ++i) {
                const auto      &img    = batch.images[i];
                const auto       aspect = GetImageFormatInfo(img.desc.format).hasDepth ? AspectFlagBit::DEPTH_BIT : AspectFlagBit::COLOR_BIT;
                BufferImageCopy  region{};
                region.bufferOffset      = imgOffsets[i];
                region.bufferRowLength   = imgRowTexels[i];
                region.bufferImageHeight = img.imageExtent.height;
                region.imageOffset       = img.imageOffset;
                region.imageExtent       = img.imageExtent;
                region.subRange          = {img.mipLevel, img.arrayLayer, 1, aspect};
                blit->CopyBufferToImage(staging.Get(), img.image.Get(), {region});
            }
            if (!batch.images.empty()) {
                BarrierInfo post{};
                post.srcStage = PipelineStageBit::TRANSFER;
                post.dstStage = PipelineStageBit::VERTEX_SHADER | PipelineStageBit::FRAGMENT_SHADER | PipelineStageBit::COMPUTE_SHADER;
                for (const auto &img : batch.images) {
                    const auto       aspect = GetImageFormatInfo(img.desc.format).hasDepth ? AspectFlagBit::DEPTH_BIT : AspectFlagBit::COLOR_BIT;
                    ImageBarrierInfo ib{};
                    ib.image     = img.image.Get();
                    ib.oldLayout = ImageLayout::TRANSFER_DST;
                    ib.newLayout = ImageLayout::SHADER_READ_ONLY;
                    ib.srcAccess = AccessFlagBit::COPY_DST;
                    ib.dstAccess = AccessFlagBit::SRV;
                    ib.subRange  = {img.mipLevel, 1, img.arrayLayer, 1, aspect};
                    post.imageBarriers.push_back(ib);
                }
                cmd->PipelineBarrier(post);
            }
        }
        cmd->End();

        SubmitInfo info{};
        info.commandBuffers = {cmd};
        info.fence          = fence.Get();
        const auto res      = state->graphicsQueue->TrySubmit(info);
        if (res.status != QueueSubmitStatus::ACCEPTED)
            return MakeError(res.error.code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::SUBMIT_REJECTED,
                             "Fallback upload batch submission failed", res.error);
        fence->Wait();
        OnUploadSerialCompleted(uploadSerial);
        return FrameOperationComplete{};
    }

    size_t RhiRenderBackendBase::PollCompletedFrames(std::span<FrameCompletion> destination) noexcept
    {
        size_t                                      written = 0;
        std::vector<std::unique_ptr<RecordedFrame>> retiredFrames;
        {
            std::lock_guard flock(state->frameMutex);
            state->PumpRetiringPresentsLocked();

            for (auto &slot : state->slots) {
                if (written == destination.size())
                    break;
                if (!slot.retained || slot.reported)
                    continue;
                const auto query = slot.fence->Query();
                if (query.status == FenceStatus::PENDING)
                    continue;

                auto &completion      = destination[written++];
                completion.token      = slot.token;
                completion.error      = {};
                completion.gpuProfile = {};
                completion.telemetry  = {};
                slot.reported         = true;

                if (query.status == FenceStatus::SIGNALED) {
                    completion.status    = FrameCompletionStatus::COMPLETE;
                    const auto &frame    = static_cast<const SlotRecording &>(*slot.retained);
                    completion.telemetry = frame.telemetry;
                    if (frame.profile)
                        completion.gpuProfile = frame.profile->Read();

                    state->FinalizeReadbacksLocked(slot.pendingReadbacks, slot.token.serial, true, {});
                    for (auto &p : slot.pendingPresents)
                        state->retiringPresents.push_back(std::move(p));
                    slot.pendingPresents.clear();

                    if (!state->terminal.load(std::memory_order_acquire) && frame.states) {
                        for (const auto &bc : frame.states->buffers) {
                            const auto it = state->trackedBuffers.find(bc.handle);
                            if (it == state->trackedBuffers.end())
                                continue;
                            auto &tracked = it->second;
                            if (tracked.pending > 0)
                                --tracked.pending;
                            if (slot.token.serial > tracked.snapshot.completedSerial) {
                                tracked.snapshot.completed       = bc.final;
                                tracked.snapshot.completedSerial = slot.token.serial;
                            }
                            if (tracked.destroyed && tracked.pending == 0 &&
                                tracked.snapshot.acceptedSerial == tracked.snapshot.completedSerial)
                                state->trackedBuffers.erase(it);
                        }
                        for (const auto &ic : frame.states->images) {
                            const auto it = state->trackedImages.find(ic.handle);
                            if (it == state->trackedImages.end())
                                continue;
                            auto &tracked = it->second;
                            if (tracked.pending > 0)
                                --tracked.pending;
                            if (slot.token.serial > tracked.snapshot.completedSerial) {
                                tracked.snapshot.completed         = ic.final;
                                tracked.snapshot.completedContents = ic.contents;
                                tracked.snapshot.completedSerial   = slot.token.serial;
                            }
                            if (tracked.destroyed && tracked.pending == 0 &&
                                tracked.snapshot.acceptedSerial == tracked.snapshot.completedSerial) {
                                state->trackedImageSubresources -= tracked.subresourceCount;
                                state->trackedImages.erase(it);
                            }
                        }
                    }

                    state->AdvanceCompletedSerial(slot.token.serial);
                    if (slot.retained)
                        retiredFrames.push_back(std::move(slot.retained));
                    slot.phase = SlotPhase::IDLE;
                } else {
                    const bool lost = query.error.code == GpuErrorCode::DEVICE_LOST;
                    completion.status = lost ? FrameCompletionStatus::DEVICE_LOST : FrameCompletionStatus::FAILED;
                    completion.error  = MakeError(lost ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                                                  "Submission fence query failed", query.error);
                    state->FinalizeReadbacksLocked(slot.pendingReadbacks, slot.token.serial, false, completion.error);
                    slot.phase = SlotPhase::QUARANTINED;
                    if (lost)
                        state->deviceLost.store(true, std::memory_order_release);
                    state->terminal.store(true, std::memory_order_release);
                }
            }

            state->PumpRetiringPresentsLocked();
        }
        return written;
    }

    uint64_t RhiRenderBackendBase::PollCompletedSerial() const noexcept
    {
        return state->completedSerial.load(std::memory_order_acquire);
    }

    std::vector<CompletedReadback> RhiRenderBackendBase::ConsumeCompletedReadbacks() noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (!state->deviceLost.load(std::memory_order_acquire) && !state->terminal.load(std::memory_order_acquire)) {
            for (auto &slot : state->slots) {
                if (slot.phase != SlotPhase::SUBMITTED || slot.reported || slot.pendingReadbacks.empty() || !slot.fence)
                    continue;
                if (slot.fence->Query().status == FenceStatus::SIGNALED) {
                    state->FinalizeReadbacksLocked(slot.pendingReadbacks, slot.token.serial, true, {});
                    state->AdvanceCompletedSerial(slot.token.serial);
                }
            }
        }
        std::vector<CompletedReadback> out;
        out.swap(state->readyReadbacks);
        return out;
    }

    void RhiRenderBackendBase::SetWakeupCallback(std::function<void()> callback)
    {
        std::function<void()> previous;
        {
            std::lock_guard wlock(state->wakeupMutex);
            previous              = std::move(state->wakeupCallback);
            state->wakeupCallback = std::move(callback);
        }
    }

    bool RhiRenderBackendBase::SetGpuProfilingEnabled(bool enabled) noexcept
    {
        return SetBackendGpuProfilingEnabled(enabled);
    }

    bool RhiRenderBackendBase::IsGpuProfilingEnabled() const noexcept
    {
        return IsBackendGpuProfilingEnabled();
    }

    bool RhiRenderBackendBase::SetTransientAliasingMode(TransientAliasingMode mode) noexcept
    {
        if (!IsValidTransientAliasingMode(mode))
            return false;
        return SetBackendTransientAliasingMode(mode);
    }

    TransientAliasingMode RhiRenderBackendBase::GetTransientAliasingMode() const noexcept
    {
        return GetBackendTransientAliasingMode();
    }

    void RhiRenderBackendBase::WaitIdle() noexcept
    {
        OnWaitIdle();
        if (state->graphicsQueue)
            state->graphicsQueue->WaitIdle();

        bool                                        hasPendingPresents = false;
        std::vector<std::unique_ptr<RecordedFrame>> retiredFrames;
        {
            std::lock_guard flock(state->frameMutex);
            state->PumpRetiringPresentsLocked();
            hasPendingPresents = !state->retiringPresents.empty();
            const bool healthy = !state->deviceLost.load(std::memory_order_acquire) && !state->terminal.load(std::memory_order_acquire);
            for (auto &slot : state->slots) {
                if (slot.phase == SlotPhase::QUARANTINED && slot.retained) {
                    slot.reported = true;
                    slot.pendingReadbacks.clear();
                    retiredFrames.push_back(std::move(slot.retained));
                } else if (healthy && slot.phase == SlotPhase::SUBMITTED && slot.retained && !slot.reported) {
                    // Promote readbacks and serial once GPU is idle while preserving single-delivery PollCompletedFrames.
                    state->AdvanceCompletedSerial(slot.token.serial);
                    if (!slot.pendingReadbacks.empty())
                        state->FinalizeReadbacksLocked(slot.pendingReadbacks, slot.token.serial, true, {});
                }
            }
        }
        if (hasPendingPresents && state->graphicsQueue) {
            state->graphicsQueue->WaitIdle();
            std::lock_guard flock(state->frameMutex);
            state->PumpRetiringPresentsLocked();
        }
    }

    bool RhiRenderBackendBase::SetBackendTransientAliasingMode(TransientAliasingMode mode) noexcept
    {
        return state->device.SetTransientAliasingMode(mode);
    }

    TransientAliasingMode RhiRenderBackendBase::GetBackendTransientAliasingMode() const noexcept
    {
        return state->device.GetTransientAliasingMode();
    }

    Device &RhiRenderBackendBase::GetDevice() noexcept
    {
        return state->device;
    }

    const Device &RhiRenderBackendBase::GetDevice() const noexcept
    {
        return state->device;
    }

    const RenderBackendInit &RhiRenderBackendBase::GetInitInfo() const noexcept
    {
        return state->initInfo;
    }

    uint32_t RhiRenderBackendBase::GetInflightFrames() const noexcept
    {
        return static_cast<uint32_t>(state->slots.size());
    }

    uint32_t RhiRenderBackendBase::GetMaxRecordingsPerSlot() const noexcept
    {
        return state->initInfo.maxRecordingsPerSlot;
    }

    AdapterInfo &RhiRenderBackendBase::MutableAdapterInfo() noexcept
    {
        return state->adapterInfo;
    }

    BackendCapabilities &RhiRenderBackendBase::MutableCapabilities() noexcept
    {
        return state->capabilities;
    }

    bool RhiRenderBackendBase::IsDeviceLostFlag() const noexcept
    {
        return state->deviceLost.load(std::memory_order_acquire);
    }

    void RhiRenderBackendBase::ObserveFailure(const FrameError &error) noexcept
    {
        if (IsDeviceLostError(error)) {
            state->deviceLost.store(true, std::memory_order_release);
            state->terminal.store(true, std::memory_order_release);
        }
    }

    void RhiRenderBackendBase::NotifyWakeup() noexcept
    {
        // Hold wakeupMutex across invocation so SetWakeupCallback({}) drains any in-flight wakeup before returning.
        std::lock_guard wlock(state->wakeupMutex);
        if (state->wakeupCallback)
            state->wakeupCallback();
    }

    std::function<void()> RhiRenderBackendBase::GetWakeupCallback() const
    {
        std::lock_guard wlock(state->wakeupMutex);
        return state->wakeupCallback;
    }

    void RhiRenderBackendBase::AdvanceCompletedUploadSerial(uint64_t serial) noexcept
    {
        state->AdvanceCompletedSerial(serial);
    }

    void RhiRenderBackendBase::OnUploadSerialCompleted(uint64_t serial) noexcept
    {
        AdvanceCompletedUploadSerial(serial);
        NotifyWakeup();
    }

    uint64_t RhiRenderBackendBase::AllocateSubmissionSerial() noexcept
    {
        return state->submittedSerial.fetch_add(1, std::memory_order_acq_rel) + 1;
    }

    std::optional<FrameError> RhiRenderBackendBase::ValidateAllocationSlot(BackendFrameSlot slot) const noexcept
    {
        std::lock_guard flock(state->frameMutex);
        return state->ValidateCompileSlotLocked(slot);
    }

    bool RhiRenderBackendBase::MatchesIssuedPlan(const std::unique_ptr<BackendCompiledFrame> &compiled) const noexcept
    {
        if (!compiled)
            return false;
        const auto      id = compiled->GetIdentity();
        std::lock_guard flock(state->frameMutex);
        if (id.slot.slot >= state->slots.size())
            return false;
        const auto &s = state->slots[id.slot.slot];
        return compiled.get() == s.issuedPlan && id == s.issuedIdentity;
    }

    void RhiRenderBackendBase::ClearIssuedPlan(uint32_t slotIndex) noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (slotIndex < state->slots.size()) {
            state->slots[slotIndex].issuedPlan     = nullptr;
            state->slots[slotIndex].issuedIdentity = {};
        }
    }

    FrameOperationResult RhiRenderBackendBase::ValidatePlan(const FramePlanLease &plan) const noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (auto err = state->ValidateSlotLocked(plan.identity.slot))
            return std::move(*err);
        if (!plan.borrower || state->slots[plan.identity.slot.slot].borrower.lock() != plan.borrower)
            return MakeError(FrameErrorCode::INVALID_STATE, "Plan lease does not match active slot borrower");
        return FrameOperationComplete{};
    }

    FrameOperationResult RhiRenderBackendBase::ValidateCancelTicket(const EncodingTicket &ticket) const noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (auto err = state->ValidateSlotLocked(ticket.frame.slot, /*allowTerminal=*/true))
            return std::move(*err);
        const auto &s = state->slots[ticket.frame.slot.slot];
        if (!s.ticket || *s.ticket != ticket)
            return MakeError(FrameErrorCode::INVALID_STATE, "Encoding ticket does not match active slot");
        return FrameOperationComplete{};
    }

    FrameDispatchResult RhiRenderBackendBase::BeginEncoding(const FramePlanLease &plan) noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (auto err = state->ValidateSlotLocked(plan.identity.slot))
            return std::move(*err);
        auto &s = state->slots[plan.identity.slot.slot];
        if (!plan.borrower || s.borrower.lock() != plan.borrower || s.ticket || s.issued || state->sessionId == UINT64_MAX)
            return MakeError(FrameErrorCode::INVALID_STATE, "Cannot begin encoding on slot");
        EncodingTicket ticket{plan.identity, ++state->sessionId};
        s.ticket  = ticket;
        s.encoded = FramePending{};
        return ticket;
    }

    CommandAllocationResult RhiRenderBackendBase::AllocatePlanCommand(const FramePlanLease &plan, uint32_t ordinal) noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (auto err = state->ValidateSlotLocked(plan.identity.slot))
            return std::move(*err);
        auto &s = state->slots[plan.identity.slot.slot];
        if (!plan.borrower || s.borrower.lock() != plan.borrower)
            return MakeError(FrameErrorCode::INVALID_STATE, "Plan borrower mismatch during command allocation");
        if (ordinal != s.issued || ordinal >= state->initInfo.maxRecordingsPerSlot || ordinal > s.commands.size())
            return MakeError(FrameErrorCode::INVALID_STATE, "Invalid command ordinal");
        if (!s.pool) {
            s.pool.reset(state->device.CreateCommandPool(QueueType::GRAPHICS));
            if (!s.pool)
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Failed to create slot command pool");
        }
        if (ordinal == s.commands.size()) {
            s.commands.reserve(s.commands.size() + 1);
            auto *command = s.pool->Allocate();
            if (!command)
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Failed to allocate primary command buffer");
            s.commands.push_back(command);
        }
        ++s.issued;
        return s.commands[ordinal];
    }

    FrameRecordResult RhiRenderBackendBase::FinishPlanRecording(const FramePlanLease &plan, FrameRecordingInputs inputs) noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (auto err = state->ValidateSlotLocked(plan.identity.slot))
            return std::move(*err);
        auto &s = state->slots[plan.identity.slot.slot];
        if (!plan.borrower || s.borrower.lock() != plan.borrower)
            return MakeError(FrameErrorCode::INVALID_STATE, "Plan borrower mismatch during FinishPlanRecording");
        if ((!s.issued && inputs.commands.empty()) || (inputs.commands.empty() && s.issued > s.commands.size()) ||
            (!inputs.commands.empty() &&
             (s.issued || inputs.commands.size() > state->initInfo.maxRecordingsPerSlot ||
              std::any_of(inputs.commands.begin(), inputs.commands.end(), [](const auto *cmd) { return !cmd; }))))
            return MakeError(FrameErrorCode::INVALID_STATE, "Invalid command buffer list in FinishPlanRecording");

        auto frame        = std::make_unique<SlotRecording>();
        frame->identity   = plan.identity;
        frame->borrower   = plan.borrower;
        frame->states     = plan.states;
        frame->hasReceipt = (inputs.receipt.graph != nullptr);
        frame->receipt    = std::move(inputs.receipt);
        if (inputs.commands.empty()) {
            frame->submission.commandBuffers.assign(s.commands.begin(), s.commands.begin() + s.issued);
        } else {
            frame->submission.commandBuffers = std::move(inputs.commands);
            s.issued                         = static_cast<uint32_t>(frame->submission.commandBuffers.size());
        }
        frame->submission.waitSemaphores   = std::move(inputs.waits);
        frame->submission.signalSemaphores = std::move(inputs.signals);
        frame->resources                   = std::move(inputs.resources);
        frame->payload                     = std::move(inputs.payload);
        frame->profile                     = std::move(inputs.profile);
        frame->telemetry                   = inputs.telemetry;
        frame->onAccepted                  = std::move(inputs.onAccepted);
        frame->onIndeterminate             = std::move(inputs.onIndeterminate);
        for (const auto &wait : frame->submission.waitSemaphores)
            if (wait.semaphore)
                frame->resources.emplace_back(wait.semaphore);
        for (const auto &signal : frame->submission.signalSemaphores)
            if (signal.semaphore)
                frame->resources.emplace_back(signal.semaphore);
        s.borrower        = frame->borrower;
        s.issuedRecording = frame.get();
        return std::unique_ptr<RecordedFrame>(std::move(frame));
    }

    void RhiRenderBackendBase::PublishEncoding(const EncodingTicket &ticket, FrameRecordResult result) noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (ticket.frame.slot.slot >= state->slots.size())
            return;
        auto &s = state->slots[ticket.frame.slot.slot];
        if (auto *err = std::get_if<FrameError>(&result)) {
            ObserveFailure(*err);
            s.encoded = EncodingFailed{std::move(*err)};
        } else {
            s.encoded = std::move(std::get<std::unique_ptr<RecordedFrame>>(result));
        }
    }

    void RhiRenderBackendBase::PublishCancelledEncoding(const EncodingTicket &ticket) noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (ticket.frame.slot.slot < state->slots.size())
            state->slots[ticket.frame.slot.slot].encoded = EncodingCancelled{};
    }

    FrameCollectResult RhiRenderBackendBase::TryCollectPublishedEncode(const EncodingTicket &ticket) noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (auto err = state->ValidateSlotLocked(ticket.frame.slot, /*allowTerminal=*/true))
            return std::move(*err);
        auto &s = state->slots[ticket.frame.slot.slot];
        if (!s.ticket || *s.ticket != ticket)
            return MakeError(FrameErrorCode::INVALID_STATE, "Encoding ticket mismatch");
        if (std::holds_alternative<FramePending>(s.encoded))
            return FramePending{};
        auto result = std::move(s.encoded);
        s.encoded   = FramePending{};
        s.ticket.reset();
        if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(result) && s.issued) {
            s.needsPoolReset = true;
            s.issued         = 0;
        }
        return result;
    }

    FrameOperationResult RhiRenderBackendBase::CancelPublishedEncode(const EncodingTicket &ticket) noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (auto err = state->ValidateSlotLocked(ticket.frame.slot, /*allowTerminal=*/true))
            return std::move(*err);
        auto &s = state->slots[ticket.frame.slot.slot];
        if (!s.ticket || *s.ticket != ticket)
            return MakeError(FrameErrorCode::INVALID_STATE, "Encoding ticket mismatch");
        if (std::holds_alternative<FramePending>(s.encoded))
            return MakeError(FrameErrorCode::INVALID_STATE, "Cannot cancel still-pending encoding via base fallback");
        if (!std::holds_alternative<EncodingFailed>(s.encoded)) {
            s.issuedRecording = nullptr;
            s.encoded         = EncodingCancelled{};
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, RhiRenderBackendBase::ScratchSlice>
    RhiRenderBackendBase::AllocateScratchBuffer(BackendFrameSlot slot, uint64_t size, uint64_t alignment) noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (auto err = state->ValidateSlotLocked(slot))
            return std::move(*err);
        auto      &s      = state->slots[slot.slot];
        const auto offset = FrameRangeOffset(s.scratchCursor, kDefaultScratchBudgetBytes, size, alignment);
        if (!offset)
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Per-slot scratch buffer budget exhausted");
        if (!s.scratchBuffer) {
            Buffer::Descriptor desc{};
            desc.size       = kDefaultScratchBudgetBytes;
            desc.usage      = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::TRANSFER_DST;
            desc.memory     = MemoryType::GPU_ONLY;
            s.scratchBuffer = BufferPtr(state->device.CreateBuffer(desc));
            if (!s.scratchBuffer)
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Failed to allocate per-slot scratch buffer");
        }
        s.scratchCursor = *offset + size;
        return ScratchSlice{s.scratchBuffer, *offset, size};
    }

    uint64_t RhiRenderBackendBase::GetScratchCursor(BackendFrameSlot slot) const noexcept
    {
        std::lock_guard flock(state->frameMutex);
        return slot.slot < state->slots.size() ? state->slots[slot.slot].scratchCursor : 0;
    }

    void RhiRenderBackendBase::RestoreScratchCursor(BackendFrameSlot slot, uint64_t cursor) noexcept
    {
        std::lock_guard flock(state->frameMutex);
        if (slot.slot < state->slots.size())
            state->slots[slot.slot].scratchCursor = cursor;
    }

    uint64_t RhiRenderBackendBase::GetScratchBudgetBytes() const noexcept
    {
        return kDefaultScratchBudgetBytes;
    }

} // namespace sky::aurora
