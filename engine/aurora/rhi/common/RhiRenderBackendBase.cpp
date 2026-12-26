#include <common/RhiRenderBackendBase.h>

#include <aurora/rhi/CommandBuffer.h>
#include <aurora/rhi/Fence.h>
#include <aurora/rhi/Queue.h>
#include <aurora/rhi/Semaphore.h>
#include <aurora/rhi/SwapChain.h>
#include <common/BackendValidationUtils.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace sky::aurora {

    namespace {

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
            BackendBufferDesc  desc;
            BufferPtr          native;
            uint8_t           *persistentMapped   = nullptr;
            bool               internalUploadPage = false;
            mutable std::mutex writeMutex;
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
            mutable std::mutex               mutex;
            BackendSurfaceDesc               desc;
            SwapChainPtr                     swapChain;
            std::shared_ptr<SwapChainPtr>    swapChainPin;
            std::vector<SurfaceAcquireEntry> activeAcquires;
            std::atomic<TimelineId>          ownerTimeline{INVALID_TIMELINE_ID};
        };

        struct DeviceStagingEntry {
            BufferPtr buffer;
            uint8_t  *cpuPtr      = nullptr;
            uint64_t  offset      = 0;
            uint64_t  size        = 0;
            uint64_t  alignment   = 1;
            bool      isOverflow  = false;
            bool      inFlight    = false;
            uint64_t  ringSpanId  = 0;
        };

        struct DeviceRingSpan {
            uint64_t id            = 0;
            uint64_t startOffset   = 0;
            uint64_t endOffset     = 0;
            uint64_t timelineValue = 0; // 0 while unsubmitted, >0 once submitted
            bool     released      = false;
        };

    } // namespace

    struct RhiRenderBackendBase::State {
        explicit State(Device &dev) : device(dev)
        {
        }

        bool EnsureDeviceUploadRingLocked() noexcept
        {
            if (uploadRingBuffer) {
                return true;
            }
            const uint64_t bytes = std::max<uint64_t>(initInfo.deviceUploadRingBytes, 4096u);
            Buffer::Descriptor desc{};
            desc.size        = bytes;
            desc.usage       = BufferUsageFlagBit::TRANSFER_SRC;
            desc.memory      = MemoryType::CPU_TO_GPU;
            uploadRingBuffer = BufferPtr(device.CreateBuffer(desc));
            if (!uploadRingBuffer) {
                return false;
            }
            uploadRingMapped = uploadRingBuffer->Map();
            if (!uploadRingMapped) {
                uploadRingBuffer = {};
                return false;
            }
            uploadRingCapacity = bytes;
            uploadRingHead     = 0u;
            uploadRingTail     = 0u;
            return true;
        }

        void ReclaimDeviceUploadRingLocked() noexcept
        {
            const uint64_t completed = timelines.GetCompleted(uploadTimelineId);
            while (!uploadRingSpans.empty()) {
                const auto &front = uploadRingSpans.front();
                const bool  done  = front.released || (front.timelineValue > 0u && front.timelineValue <= completed);
                if (!done) {
                    break;
                }
                uploadRingSpans.pop_front();
            }
            if (uploadRingSpans.empty()) {
                uploadRingHead = 0u;
                uploadRingTail = 0u;
            } else {
                uploadRingHead = uploadRingSpans.front().startOffset;
            }
        }

        std::optional<uint64_t> TryPlaceDeviceUploadLocked(uint64_t size, uint64_t alignment) const noexcept
        {
            if (size > uploadRingCapacity) {
                return std::nullopt;
            }
            if (uploadRingSpans.empty()) {
                const uint64_t off = AlignUpU64(0u, alignment);
                return (off <= uploadRingCapacity && size <= uploadRingCapacity - off) ? std::optional<uint64_t>(off) : std::nullopt;
            }
            if (uploadRingTail >= uploadRingHead) {
                const uint64_t alignedTail = AlignUpU64(uploadRingTail, alignment);
                if (alignedTail <= uploadRingCapacity && size <= uploadRingCapacity - alignedTail) {
                    return alignedTail;
                }
                const uint64_t wrapped = AlignUpU64(0u, alignment);
                if (wrapped <= uploadRingHead && size <= uploadRingHead - wrapped) {
                    return wrapped;
                }
                return std::nullopt;
            }
            const uint64_t alignedTail = AlignUpU64(uploadRingTail, alignment);
            if (alignedTail <= uploadRingHead && size <= uploadRingHead - alignedTail) {
                return alignedTail;
            }
            return std::nullopt;
        }

        std::optional<FrameError> ClaimSurfaceOwner(SurfaceRecord &surf, TimelineId contextTimeline) const noexcept
        {
            if (contextTimeline == INVALID_TIMELINE_ID) {
                return std::nullopt;
            }
            TimelineId expected = INVALID_TIMELINE_ID;
            if (surf.ownerTimeline.compare_exchange_strong(expected, contextTimeline, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return std::nullopt;
            }
            if (expected == contextTimeline) {
                return std::nullopt;
            }
            // Allow re-claiming only if prior owner context was destroyed and no acquires remain.
            if (timelines.IsTerminated(expected)) {
                std::lock_guard slock(surf.mutex);
                if (surf.activeAcquires.empty()) {
                    surf.ownerTimeline.store(contextTimeline, std::memory_order_release);
                    return std::nullopt;
                }
            }
            return MakeError(FrameErrorCode::WRONG_CONTEXT, "Surface is owned by a different IFrameContext");
        }

        Device             &device;
        RenderBackendInit   initInfo;
        AdapterInfo         adapterInfo;
        BackendCapabilities capabilities;
        Queue              *graphicsQueue = nullptr;
        std::atomic_bool    deviceLost{false};
        std::atomic_bool    shutDown{false};
        std::atomic_uint32_t activeFrameContexts{0u};

        // Lock-free-lookup paged generational handle tables.
        PagedHandleTable<BufferHandleTag, BufferRecord>   buffers;
        PagedHandleTable<ImageHandleTag, ImageRecord>     images;
        PagedHandleTable<SamplerHandleTag, SamplerRecord> samplers;
        PagedHandleTable<ShaderHandleTag, ShaderRecord>   shaders;
        PagedHandleTable<SurfaceHandleTag, SurfaceRecord> surfaces;

        // Device-scope timelines and out-of-lock deferred retirement queue.
        TimelineRegistry timelines;
        RetireQueue      retireQueue;
        TimelineId       uploadTimelineId = INVALID_TIMELINE_ID;

        // Acyclic submit lock DAG: uploadSubmitMutex -> (copyQueueMutex | graphicsQueueMutex).
        std::mutex uploadSubmitMutex;
        std::mutex graphicsQueueMutex;
        std::mutex copyQueueMutex;

        // Persistent device upload staging ring and active staging tokens.
        std::mutex                                         uploadStagingMutex;
        BufferPtr                                          uploadRingBuffer;
        uint8_t                                           *uploadRingMapped   = nullptr;
        uint64_t                                           uploadRingCapacity = 0u;
        uint64_t                                           uploadRingHead     = 0u;
        uint64_t                                           uploadRingTail     = 0u;
        uint64_t                                           nextStagingToken   = 1u;
        uint64_t                                           nextRingSpanId     = 1u;
        std::deque<DeviceRingSpan>                         uploadRingSpans;
        std::unordered_map<uint64_t, DeviceStagingEntry>   stagingEntries;

        mutable std::mutex           uploadStatusMutex;
        std::unordered_set<uint64_t> failedUploadValues;

        mutable std::mutex                                      uploadNotifyMutex;
        uint64_t                                                nextUploadListenerId = 1u;
        std::vector<std::pair<uint64_t, std::function<void()>>> uploadCompletionListeners;
    };

    RhiRenderBackendBase::RhiRenderBackendBase(Device &device) : state(std::make_unique<State>(device))
    {
    }

    RhiRenderBackendBase::~RhiRenderBackendBase()
    {
        ShutdownBase();
    }

    std::optional<FrameError> ValidateRenderBackendInit(const RenderBackendInit &init) noexcept
    {
        if (!IsValidTransientAliasingMode(init.transientAliasingMode)) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "RenderBackendInit transientAliasingMode is out of range");
        }
        if (!IsValidUploadQueuePolicy(init.uploadQueuePolicy)) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "RenderBackendInit uploadQueuePolicy is out of range");
        }
        if (init.inflightFrames == 0u || init.maxRecordingsPerSlot == 0u || init.maxFrameContexts == 0u) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT,
                             "RenderBackendInit requires nonzero inflightFrames, maxRecordingsPerSlot, and maxFrameContexts");
        }
        if (init.uploadPageBytes == 0u || init.maxUploadBytes == 0u || init.deviceUploadRingBytes == 0u) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT,
                             "RenderBackendInit requires nonzero uploadPageBytes, maxUploadBytes, and deviceUploadRingBytes");
        }
        return std::nullopt;
    }

    std::optional<FrameError> ValidateFrameContextInit(const FrameContextInit &init) noexcept
    {
        if (init.inflightFrames == 0u || init.maxRecordingsPerSlot == 0u) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "FrameContextInit requires nonzero inflightFrames and maxRecordingsPerSlot");
        }
        if (init.uploadRingBytes == 0u || init.maxUploadBytes == 0u) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "FrameContextInit requires nonzero uploadRingBytes and maxUploadBytes");
        }
        return std::nullopt;
    }

    bool RhiRenderBackendBase::InitBase(const RenderBackendInit &init) noexcept
    {
        if (ValidateRenderBackendInit(init).has_value()) {
            return false;
        }
        Queue *graphics = state->device.GetQueue(QueueType::GRAPHICS);
        if (!graphics) {
            return false;
        }

        state->initInfo      = init;
        state->graphicsQueue = graphics;

        state->uploadTimelineId = state->timelines.RegisterTimeline();
        if (state->uploadTimelineId == INVALID_TIMELINE_ID) {
            return false;
        }

        state->adapterInfo.index = 0u;
        state->adapterInfo.name  = state->device.GetDeviceInfo();

        const auto &devCap                                    = state->device.GetCapability();
        state->capabilities.maxThreads                        = std::max(1u, devCap.maxThreads);
        state->capabilities.minUniformBufferOffsetAlignment   = std::max(1u, devCap.minUniformBufferOffsetAlignment);
        state->capabilities.minStorageBufferOffsetAlignment   = std::max(1u, devCap.minStorageBufferOffsetAlignment);
        state->capabilities.maxPushConstantBytes              = BACKEND_MAX_PUSH_CONSTANT_BYTES;
        state->capabilities.maxTileColorBytesPerPixel         = devCap.maxTileColorBytesPerPixel;
        state->capabilities.maxBindlessResources              = devCap.maxBindlessResources;
        state->capabilities.maxBindlessSamplers               = devCap.maxBindlessSamplers;
        state->capabilities.bindless                          = devCap.bindlessCapability;
        state->capabilities.anisotropyEnable                  = devCap.anisotropyEnable;
        state->capabilities.isUMA                             = devCap.isUMA;
        state->capabilities.supportsTransientHeapAliasing     = devCap.supportsTransientHeapAliasing;
        state->capabilities.supportsMemoryless                = devCap.supportsMemoryless;
        state->capabilities.supportsTileLocalRead             = devCap.supportsTileLocalRead;
        state->capabilities.supportsDepthTileLocalRead        = devCap.supportsDepthTileLocalRead;
        state->capabilities.tileLocalReadRequiresAlignedSlots = devCap.tileLocalReadRequiresAlignedSlots;
        state->capabilities.supportsAsyncCompute              = state->device.GetQueue(QueueType::COMPUTE) != nullptr;
        state->capabilities.supportsTransferQueue             = state->device.GetQueue(QueueType::TRANSFER) != nullptr;

        if (!InitBackend(init)) {
            return false;
        }

        // Apply desktop force-downgrade test switches after backend probing so overrides always win.
        if (init.forceDisableBindless) {
            state->capabilities.bindless             = BindlessCapability::NONE;
            state->capabilities.maxBindlessResources = 0u;
            state->capabilities.maxBindlessSamplers  = 0u;
        }
        if (init.forceDisableDepthStencilResolve) {
            state->capabilities.supportsDepthStencilResolve   = false;
            state->capabilities.supportedDepthResolveModeMask = 0u;
        }
        if (init.forceDisableResidencySet) {
            state->capabilities.supportsResidencySet = false;
        }

        (void)SetBackendTransientAliasingMode(init.transientAliasingMode);
        return true;
    }

    void RhiRenderBackendBase::ShutdownBase() noexcept
    {
        if (!state || state->shutDown.exchange(true, std::memory_order_acq_rel)) {
            return;
        }

        WaitIdle();

        // Drain deferred retirement callbacks strictly outside locks.
        for (int pass = 0; pass < 8; ++pass) {
            if (state->retireQueue.DrainAll() == 0u) {
                break;
            }
        }

        std::vector<DeviceStagingEntry> droppedStaging;
        BufferPtr                       droppedUploadRing;
        {
            std::lock_guard ulock(state->uploadStagingMutex);
            for (auto &kv : state->stagingEntries) {
                droppedStaging.push_back(std::move(kv.second));
            }
            state->stagingEntries.clear();
            state->uploadRingSpans.clear();
            if (state->uploadRingBuffer && state->uploadRingMapped) {
                state->uploadRingBuffer->UnMap();
            }
            state->uploadRingMapped   = nullptr;
            state->uploadRingCapacity = 0u;
            droppedUploadRing         = std::move(state->uploadRingBuffer);
        }
        for (auto &entry : droppedStaging) {
            if (entry.isOverflow && entry.buffer && entry.cpuPtr) {
                entry.buffer->UnMap();
            }
        }
        droppedStaging.clear();
        droppedUploadRing = {};

        std::vector<std::pair<uint64_t, std::function<void()>>> droppedListeners;
        {
            std::lock_guard nlock(state->uploadNotifyMutex);
            droppedListeners.swap(state->uploadCompletionListeners);
        }
        droppedListeners.clear();

        auto droppedSurfaces = state->surfaces.TakeAll();
        auto droppedShaders  = state->shaders.TakeAll();
        auto droppedSamplers = state->samplers.TakeAll();
        auto droppedImages   = state->images.TakeAll();
        auto droppedBuffers  = state->buffers.TakeAll();

        for (auto &surf : droppedSurfaces) {
            if (surf && surf->swapChain) {
                for (const auto &acq : surf->activeAcquires) {
                    if (!acq.presented) {
                        (void)surf->swapChain->RetireFrame(acq.acquireSerial, true);
                    }
                }
                (void)surf->swapChain->TryClose();
                surf->swapChainPin.reset();
                surf->swapChain = {};
            }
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

    PixelFormatFeatureFlags RhiRenderBackendBase::GetFormatFeatureFlags(PixelFormat format) const noexcept
    {
        return state->device.GetFormatFeatureFlags(format);
    }

    std::variant<FrameError, BufferHandle> RhiRenderBackendBase::CreateBuffer(const BackendBufferDesc &desc) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire)) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }
        if (!desc.size || !desc.usage || !IsValidMemoryType(desc.memory)) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid buffer descriptor");
        }

        BufferPtr native(state->device.CreateBuffer(ToRhiBufferDesc(desc)));
        if (!native) {
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Native buffer creation failed");
        }

        auto rec            = std::make_shared<BufferRecord>();
        rec->desc           = desc;
        rec->desc.debugName = nullptr;
        rec->native         = std::move(native);
        const auto handle   = state->buffers.AllocateShared(std::move(rec));
        if (!handle.IsValid()) {
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Buffer handle table exhausted");
        }
        return handle;
    }

    FrameOperationResult RhiRenderBackendBase::DestroyBuffer(BufferHandle handle) noexcept
    {
        bool rejectedInternal = false;
        auto removed          = state->buffers.TakeIf(
            handle, [](const BufferRecord &rec) noexcept { return !rec.internalUploadPage; }, &rejectedInternal);
        if (rejectedInternal) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Cannot destroy backend-owned frame upload buffer");
        }
        if (!removed) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Invalid or stale buffer handle");
        }
        auto retire = CaptureRetireSet();
        if (IsRetired(retire)) {
            removed.reset();
        } else {
            EnqueueRetire(std::move(retire), [rec = std::move(removed)]() mutable { rec.reset(); });
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RhiRenderBackendBase::WriteHostBuffer(BufferHandle handle, uint64_t offset, std::span<const std::byte> data) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire)) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }
        const auto rec = state->buffers.Lookup(handle);
        if (!rec) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Invalid or stale buffer handle");
        }
        if (rec->desc.memory == MemoryType::GPU_ONLY) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "WriteHostBuffer requires host-visible buffer memory");
        }
        if (offset > rec->desc.size || data.size() > rec->desc.size - offset) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "WriteHostBuffer range exceeds buffer bounds");
        }
        if (data.empty()) {
            return FrameOperationComplete{};
        }
        std::lock_guard wlock(rec->writeMutex);
        if (rec->persistentMapped) {
            std::memcpy(rec->persistentMapped + offset, data.data(), data.size());
            return FrameOperationComplete{};
        }
        if (!rec->native) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Host-visible buffer native backing is missing");
        }
        uint8_t *mapped = rec->native->Map();
        if (!mapped) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Failed to map host-visible buffer");
        }
        std::memcpy(mapped + offset, data.data(), data.size());
        rec->native->UnMap();
        return FrameOperationComplete{};
    }

    std::variant<FrameError, ImageHandle> RhiRenderBackendBase::CreateImage(const BackendImageDesc &desc) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire)) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }
        if (desc.format == PixelFormat::UNDEFINED || desc.format >= PixelFormat::MAX || !IsValidImageType(desc.imageType) ||
            !IsValidMemoryType(desc.memory) || !IsValidSampleCount(desc.samples) || !desc.extent.width || !desc.extent.height ||
            !desc.extent.depth || !desc.mipLevels || !desc.arrayLayers || !desc.usage) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid image descriptor");
        }

        ImagePtr native(state->device.CreateImage(ToRhiImageDesc(desc)));
        if (!native) {
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Native image creation failed");
        }

        auto rec            = std::make_shared<ImageRecord>();
        rec->desc           = desc;
        rec->desc.debugName = nullptr;
        rec->backing        = FrameImageBacking(std::move(native));
        const auto handle   = state->images.AllocateShared(std::move(rec));
        if (!handle.IsValid()) {
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Image handle table exhausted");
        }
        return handle;
    }

    FrameOperationResult RhiRenderBackendBase::DestroyImage(ImageHandle handle) noexcept
    {
        bool rejectedSurface = false;
        auto removed         = state->images.TakeIf(
            handle, [](const ImageRecord &rec) noexcept { return !rec.surfaceOwned; }, &rejectedSurface);
        if (rejectedSurface) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Surface-owned image must be retired via Submit or AbandonSurface");
        }
        if (!removed) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Invalid or stale image handle");
        }
        auto retire = CaptureRetireSet();
        if (IsRetired(retire)) {
            removed.reset();
        } else {
            EnqueueRetire(std::move(retire), [rec = std::move(removed)]() mutable { rec.reset(); });
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, SamplerHandle> RhiRenderBackendBase::CreateSampler(const BackendSamplerDesc &desc) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire)) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }
        if (!IsValidSamplerDesc(desc)) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid sampler descriptor");
        }

        SamplerPtr native(state->device.CreateSampler(ToRhiSamplerDesc(desc)));
        if (!native) {
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Native sampler creation failed");
        }

        auto       rec    = std::make_shared<SamplerRecord>(SamplerRecord{desc, std::move(native)});
        const auto handle = state->samplers.AllocateShared(std::move(rec));
        if (!handle.IsValid()) {
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Sampler handle table exhausted");
        }
        return handle;
    }

    FrameOperationResult RhiRenderBackendBase::DestroySampler(SamplerHandle handle) noexcept
    {
        auto removed = state->samplers.Take(handle);
        if (!removed) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Invalid or stale sampler handle");
        }
        auto retire = CaptureRetireSet();
        if (IsRetired(retire)) {
            removed.reset();
        } else {
            EnqueueRetire(std::move(retire), [rec = std::move(removed)]() mutable { rec.reset(); });
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, ShaderHandle> RhiRenderBackendBase::CreateShader(const BackendShaderDesc &desc) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire)) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }
        if (desc.stages.empty() || desc.stages.size() > 2u) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Shader requires 1 compute stage or 2 graphics stages (VS+FS)");
        }

        ShaderFunctionPtr vs, ps, cs;
        for (const auto &artifact : desc.stages) {
            if (!artifact) {
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Shader stage artifact is null");
            }
            ShaderFunction::Descriptor fnDesc{};
            fnDesc.stage    = artifact->identity.stage;
            fnDesc.entry    = artifact->identity.nativeEntry;
            fnDesc.artifact = artifact;
            ShaderFunctionPtr fn(state->device.CreateShaderFunction(fnDesc));
            if (!fn) {
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Failed to create native shader stage function");
            }
            if (fnDesc.stage == ShaderStageFlagBit::VS) {
                if (vs) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Duplicate VS stage artifact");
                }
                vs = std::move(fn);
            } else if (fnDesc.stage == ShaderStageFlagBit::FS) {
                if (ps) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Duplicate FS stage artifact");
                }
                ps = std::move(fn);
            } else if (fnDesc.stage == ShaderStageFlagBit::CS) {
                if (cs) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Duplicate CS stage artifact");
                }
                cs = std::move(fn);
            } else {
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Unsupported shader stage in CreateShader");
            }
        }
        const bool isGraphics = (vs && ps && !cs);
        const bool isCompute  = (cs && !vs && !ps);
        if (!isGraphics && !isCompute) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Shader stages must be either {VS, FS} or {CS}");
        }

        Shader::Descriptor shaderDesc{};
        if (isGraphics) {
            shaderDesc.vs = vs.Get();
            shaderDesc.ps = ps.Get();
        } else {
            shaderDesc.cs = cs.Get();
        }
        if (HasExplicitReflection(desc.reflection)) {
            shaderDesc.reflection = &desc.reflection;
        }
        if (desc.specialization) {
            shaderDesc.specialization = &*desc.specialization;
        }
        shaderDesc.bindingPolicies  = desc.bindingPolicies;
        shaderDesc.parameterAliases = desc.parameterAliases;

        ShaderPtr native(state->device.CreateShader(shaderDesc));
        if (!native) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Native shader program creation failed");
        }
        native->SetUniqueId(state->device.AllocateObjectUid());

        auto rec        = std::make_shared<ShaderRecord>();
        rec->reflection = std::make_shared<const ShaderReflection>(native->GetReflection());
        rec->parameters = std::make_shared<const ShaderParameterTable>(native->GetParameterTable());
        rec->native     = std::move(native);

        const auto handle = state->shaders.AllocateShared(std::move(rec));
        if (!handle.IsValid()) {
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Shader handle table exhausted");
        }
        return handle;
    }

    FrameOperationResult RhiRenderBackendBase::DestroyShader(ShaderHandle handle) noexcept
    {
        auto removed = state->shaders.Take(handle);
        if (!removed) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Invalid or stale shader handle");
        }
        auto retire = CaptureRetireSet();
        if (IsRetired(retire)) {
            removed.reset();
        } else {
            EnqueueRetire(std::move(retire), [rec = std::move(removed)]() mutable { rec.reset(); });
        }
        return FrameOperationComplete{};
    }

    std::optional<BackendBufferDesc> RhiRenderBackendBase::GetBufferDesc(BufferHandle handle) const noexcept
    {
        const auto rec = state->buffers.Lookup(handle);
        return rec ? std::optional<BackendBufferDesc>(rec->desc) : std::nullopt;
    }

    std::optional<BackendImageDesc> RhiRenderBackendBase::GetImageDesc(ImageHandle handle) const noexcept
    {
        const auto rec = state->images.Lookup(handle);
        return rec ? std::optional<BackendImageDesc>(rec->desc) : std::nullopt;
    }

    std::optional<BackendSamplerDesc> RhiRenderBackendBase::GetSamplerDesc(SamplerHandle handle) const noexcept
    {
        const auto rec = state->samplers.Lookup(handle);
        return rec ? std::optional<BackendSamplerDesc>(rec->desc) : std::nullopt;
    }

    std::shared_ptr<const ShaderReflection> RhiRenderBackendBase::GetShaderReflection(ShaderHandle handle) const noexcept
    {
        const auto rec = state->shaders.Lookup(handle);
        return rec ? rec->reflection : nullptr;
    }

    std::shared_ptr<const ShaderParameterTable> RhiRenderBackendBase::GetShaderParameterTable(ShaderHandle handle) const noexcept
    {
        const auto rec = state->shaders.Lookup(handle);
        return rec ? rec->parameters : nullptr;
    }

    std::variant<FrameError, SurfaceHandle> RhiRenderBackendBase::CreateSurface(const BackendSurfaceDesc &desc) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire)) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }
        if (!desc.windowHandle || !desc.width || !desc.height || !desc.imageCount || desc.preferredFormat == PixelFormat::UNDEFINED ||
            desc.preferredFormat >= PixelFormat::MAX) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid surface descriptor");
        }

        SwapChain::Descriptor scDesc{};
        scDesc.window          = desc.windowHandle;
        scDesc.width           = desc.width;
        scDesc.height          = desc.height;
        scDesc.preferredFormat = desc.preferredFormat;
        scDesc.preferredMode   = desc.vsync ? PresentMode::VSYNC : PresentMode::IMMEDIATE;

        SwapChainPtr sc(state->device.CreateSwapChain(scDesc));
        if (!sc) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Native swapchain creation failed");
        }

        auto rec          = std::make_shared<SurfaceRecord>();
        rec->desc         = desc;
        rec->swapChain    = sc;
        rec->swapChainPin = std::make_shared<SwapChainPtr>(std::move(sc));
        const auto handle = state->surfaces.AllocateShared(std::move(rec));
        if (!handle.IsValid()) {
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Surface handle table exhausted");
        }
        return handle;
    }

    SurfaceQueryResult RhiRenderBackendBase::QuerySurface(SurfaceHandle handle) const noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire)) {
            return {{PresentationStatus::SURFACE_LOST, {GpuErrorCode::DEVICE_LOST}}, {}};
        }
        const auto surf = state->surfaces.Lookup(handle);
        if (!surf || !surf->swapChain) {
            return {{PresentationStatus::FAILED, {GpuErrorCode::INVALID_ARGUMENT}}, {}};
        }
        return surf->swapChain->QuerySurface();
    }

    SurfaceAcquireResult RhiRenderBackendBase::AcquireSurface(SurfaceHandle handle, uint64_t timeoutNs) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire)) {
            return {{PresentationStatus::SURFACE_LOST, {GpuErrorCode::DEVICE_LOST}}, {}};
        }
        const auto surf = state->surfaces.Lookup(handle);
        if (!surf || !surf->swapChain) {
            return {{PresentationStatus::FAILED, {GpuErrorCode::INVALID_ARGUMENT}}, {}};
        }

        std::lock_guard slock(surf->mutex);
        SwapChain      *sc  = surf->swapChain.Get();
        const auto      acq = sc->TryAcquireFrame(timeoutNs);
        if (acq.status != PresentationStatus::READY) {
            if (acq.error.code == GpuErrorCode::DEVICE_LOST) {
                state->deviceLost.store(true, std::memory_order_release);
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
            if (queried.error.code == GpuErrorCode::DEVICE_LOST || rr.error.code == GpuErrorCode::DEVICE_LOST) {
                state->deviceLost.store(true, std::memory_order_release);
            }
            const PresentationStatus outStatus =
                queried.status != PresentationStatus::READY ? queried.status : PresentationStatus::OUT_OF_DATE;
            return {{outStatus, queried.error}, {}};
        }

        Image::Descriptor imgDesc = rawImage->GetDescriptor();
        imgDesc.format            = format;
        imgDesc.extent            = {extent.width, extent.height, 1u};
        imgDesc.usage |= ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_DST;

        auto imgRec                  = std::make_shared<ImageRecord>();
        imgRec->desc                 = ToBackendImageDesc(imgDesc);
        imgRec->backing              = FrameImageBacking(rawImage, surf->swapChainPin);
        imgRec->surfaceOwned         = true;
        imgRec->surfaceHandle        = handle;
        imgRec->surfaceAcquireSerial = acq.frame.serial;

        const ImageHandle imgHandle = state->images.AllocateShared(std::move(imgRec));
        surf->activeAcquires.push_back(SurfaceAcquireEntry{
            acq.frame.serial, acq.frame.imageIndex, imgHandle, acq.frame.acquired, acq.frame.rendered, false, false});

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
        if (!acquireSerial) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Acquire serial must be nonzero");
        }
        const auto surf = state->surfaces.Lookup(handle);
        if (!surf || !surf->swapChain) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Invalid or stale surface handle");
        }

        ImageHandle imgHandle;
        {
            std::lock_guard slock(surf->mutex);
            const auto      it = std::find_if(surf->activeAcquires.begin(), surf->activeAcquires.end(),
                                              [&](const SurfaceAcquireEntry &e) { return e.acquireSerial == acquireSerial; });
            if (it == surf->activeAcquires.end()) {
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Unknown surface acquire serial");
            }
            if (it->submitted) {
                return MakeError(FrameErrorCode::INVALID_STATE, "Cannot abandon an already submitted surface acquire");
            }
            imgHandle = it->imageHandle;
            surf->activeAcquires.erase(it);
        }
        if (imgHandle.IsValid()) {
            (void)state->images.Take(imgHandle);
        }

        const auto retired = surf->swapChain->RetireFrame(acquireSerial, true);
        if (retired.status == FenceStatus::FAILED) {
            return MakeError(retired.error.code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                             "Failed to abandon surface frame", retired.error);
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult RhiRenderBackendBase::ResizeSurface(SurfaceHandle handle, uint32_t width, uint32_t height) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire)) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }
        if (!width || !height) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Surface dimensions must be nonzero");
        }
        const auto surf = state->surfaces.Lookup(handle);
        if (!surf || !surf->swapChain) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Invalid or stale surface handle");
        }

        std::lock_guard slock(surf->mutex);
        if (!surf->activeAcquires.empty()) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Cannot resize surface while acquired images are active");
        }
        const auto res = surf->swapChain->TryResize(width, height);
        if (res.status == PresentationStatus::READY) {
            surf->desc.width  = width;
            surf->desc.height = height;
            return FrameOperationComplete{};
        }
        if (res.error.code == GpuErrorCode::DEVICE_LOST) {
            state->deviceLost.store(true, std::memory_order_release);
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost during surface resize", res.error);
        }
        return MakeError(FrameErrorCode::INVALID_STATE, "Surface resize rejected", res.error);
    }

    FrameOperationResult RhiRenderBackendBase::DestroySurface(SurfaceHandle handle) noexcept
    {
        {
            const auto surf = state->surfaces.Lookup(handle);
            if (!surf) {
                return MakeError(FrameErrorCode::STALE_LEASE, "Invalid or stale surface handle");
            }
            bool needsWait = false;
            {
                std::lock_guard slock(surf->mutex);
                needsWait = std::any_of(surf->activeAcquires.begin(), surf->activeAcquires.end(),
                                        [](const SurfaceAcquireEntry &e) { return e.submitted; });
            }
            if (needsWait) {
                WaitIdle();
            }
        }

        auto removed = state->surfaces.Take(handle);
        if (!removed) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Invalid or stale surface handle");
        }
        std::vector<SurfaceAcquireEntry> acquires;
        {
            std::lock_guard slock(removed->mutex);
            acquires.swap(removed->activeAcquires);
        }
        for (const auto &acq : acquires) {
            if (acq.imageHandle.IsValid()) {
                (void)state->images.Take(acq.imageHandle);
            }
            if (removed->swapChain) {
                (void)removed->swapChain->RetireFrame(acq.acquireSerial, !acq.presented);
            }
        }
        if (removed->swapChain) {
            (void)removed->swapChain->TryClose();
        }
        removed->swapChainPin.reset();
        removed->swapChain = {};
        return FrameOperationComplete{};
    }

    std::variant<FrameError, BindlessHandle> RhiRenderBackendBase::RegisterBindlessImage(ImageHandle image, BindlessResourceKind kind) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire)) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }
        if (state->capabilities.bindless == BindlessCapability::NONE) {
            return MakeError(FrameErrorCode::UNSUPPORTED, "Bindless is disabled or unsupported");
        }
        if (kind != BindlessResourceKind::SAMPLED_IMAGE && kind != BindlessResourceKind::STORAGE_IMAGE) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Bindless image requires SAMPLED_IMAGE or STORAGE_IMAGE kind");
        }
        const auto rec = state->images.Lookup(image);
        if (!rec) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Invalid or stale image handle");
        }
        if (rec->surfaceOwned) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Surface-owned swapchain image cannot be registered in bindless table");
        }
        return state->device.RegisterBindlessImage(rec->backing.Get(), kind);
    }

    std::variant<FrameError, BindlessHandle>
    RhiRenderBackendBase::RegisterBindlessBuffer(BufferHandle buffer, BindlessResourceKind kind, uint64_t offset, uint64_t range) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire)) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }
        if (state->capabilities.bindless == BindlessCapability::NONE) {
            return MakeError(FrameErrorCode::UNSUPPORTED, "Bindless is disabled or unsupported");
        }
        if (kind != BindlessResourceKind::STORAGE_BUFFER && kind != BindlessResourceKind::UNIFORM_BUFFER) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer requires STORAGE_BUFFER or UNIFORM_BUFFER kind");
        }
        const auto rec = state->buffers.Lookup(buffer);
        if (!rec) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Invalid or stale buffer handle");
        }
        if (offset > rec->desc.size || (range != 0u && range > rec->desc.size - offset) || (range == 0u && offset == rec->desc.size)) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer offset/range exceeds buffer bounds");
        }
        const uint64_t effectiveRange = (range == 0u) ? (rec->desc.size - offset) : range;
        return state->device.RegisterBindlessBuffer(rec->native.Get(), kind, offset, effectiveRange);
    }

    std::variant<FrameError, BindlessHandle> RhiRenderBackendBase::RegisterBindlessSampler(SamplerHandle sampler) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire)) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }
        if (state->capabilities.bindless == BindlessCapability::NONE) {
            return MakeError(FrameErrorCode::UNSUPPORTED, "Bindless is disabled or unsupported");
        }
        const auto rec = state->samplers.Lookup(sampler);
        if (!rec) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Invalid or stale sampler handle");
        }
        return state->device.RegisterBindlessSampler(rec->native.Get());
    }

    FrameOperationResult RhiRenderBackendBase::UnregisterBindless(BindlessHandle handle) noexcept
    {
        return state->device.UnregisterBindless(handle);
    }

    std::variant<FrameError, std::unique_ptr<IFrameContext>>
    RhiRenderBackendBase::CreateFrameContext(const FrameContextInit &init) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire)) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }
        if (auto err = ValidateFrameContextInit(init)) {
            return std::move(*err);
        }

        uint32_t active = state->activeFrameContexts.load(std::memory_order_acquire);
        for (;;) {
            if (active >= state->initInfo.maxFrameContexts) {
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Maximum concurrent IFrameContext limit reached");
            }
            if (state->activeFrameContexts.compare_exchange_weak(active, active + 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
                break;
            }
        }

        const TimelineId timelineId = state->timelines.RegisterTimeline();
        if (timelineId == INVALID_TIMELINE_ID) {
            state->activeFrameContexts.fetch_sub(1u, std::memory_order_acq_rel);
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "TimelineRegistry exhausted");
        }

        auto created = CreateNativeFrameContext(init, timelineId);
        if (auto *error = std::get_if<FrameError>(&created)) {
            state->timelines.MarkTerminated(timelineId);
            state->activeFrameContexts.fetch_sub(1u, std::memory_order_acq_rel);
            return std::move(*error);
        }
        return created;
    }

    std::variant<FrameError, UploadStaging> RhiRenderBackendBase::AcquireUploadStaging(uint64_t size, uint64_t alignment) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire)) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }
        if (size == 0u || !IsPowerOfTwoU64(alignment)) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Upload staging requires nonzero size and power-of-two alignment");
        }

        // Fast path: allocate from persistent mapped device upload ring.
        {
            std::lock_guard ulock(state->uploadStagingMutex);
            if (state->EnsureDeviceUploadRingLocked()) {
                state->ReclaimDeviceUploadRingLocked();
                if (const auto off = state->TryPlaceDeviceUploadLocked(size, alignment)) {
                    const uint64_t spanId = state->nextRingSpanId++;
                    const uint64_t token  = state->nextStagingToken++;
                    state->uploadRingSpans.push_back(DeviceRingSpan{spanId, *off, *off + size, 0u, false});
                    state->uploadRingTail = *off + size;
                    DeviceStagingEntry entry{};
                    entry.buffer     = state->uploadRingBuffer;
                    entry.cpuPtr     = state->uploadRingMapped + *off;
                    entry.offset     = *off;
                    entry.size       = size;
                    entry.alignment  = alignment;
                    entry.isOverflow = false;
                    entry.ringSpanId = spanId;
                    state->stagingEntries.emplace(token, std::move(entry));
                    return UploadStaging{token, state->uploadRingMapped + *off, size, alignment};
                }
            }
        }

        // Overflow path: dedicated mapped staging buffer allocated strictly outside locks.
        Buffer::Descriptor desc{};
        desc.size   = size;
        desc.usage  = BufferUsageFlagBit::TRANSFER_SRC;
        desc.memory = MemoryType::CPU_TO_GPU;
        BufferPtr overflow(state->device.CreateBuffer(desc));
        if (!overflow) {
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Failed to allocate overflow upload staging buffer");
        }
        uint8_t *mapped = overflow->Map();
        if (!mapped) {
            return MakeError(FrameErrorCode::INVALID_STATE, "Failed to map overflow upload staging buffer");
        }

        uint64_t token = 0u;
        {
            std::lock_guard ulock(state->uploadStagingMutex);
            token = state->nextStagingToken++;
            DeviceStagingEntry entry{};
            entry.buffer     = std::move(overflow);
            entry.cpuPtr     = mapped;
            entry.offset     = 0u;
            entry.size       = size;
            entry.alignment  = alignment;
            entry.isOverflow = true;
            state->stagingEntries.emplace(token, std::move(entry));
        }
        return UploadStaging{token, mapped, size, alignment};
    }

    FrameOperationResult RhiRenderBackendBase::ReleaseUploadStaging(uint64_t stagingToken) noexcept
    {
        if (stagingToken == 0u) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Upload staging token must be nonzero");
        }
        DeviceStagingEntry removed;
        {
            std::lock_guard ulock(state->uploadStagingMutex);
            const auto      it = state->stagingEntries.find(stagingToken);
            if (it == state->stagingEntries.end()) {
                return MakeError(FrameErrorCode::STALE_LEASE, "Invalid, consumed, or already-released upload staging token");
            }
            if (it->second.inFlight) {
                return MakeError(FrameErrorCode::INVALID_STATE, "Cannot release staging token currently in-flight for upload submission");
            }
            removed = std::move(it->second);
            state->stagingEntries.erase(it);
            if (!removed.isOverflow) {
                for (auto &span : state->uploadRingSpans) {
                    if (span.id == removed.ringSpanId) {
                        span.released = true;
                        break;
                    }
                }
                state->ReclaimDeviceUploadRingLocked();
            }
        }
        if (removed.isOverflow && removed.buffer && removed.cpuPtr) {
            removed.buffer->UnMap();
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, SyncPoint>
    RhiRenderBackendBase::SubmitUploads(std::span<const UploadCommand> commands, QueueClass preferredQueue) noexcept
    {
        if (state->deviceLost.load(std::memory_order_acquire)) {
            return MakeError(FrameErrorCode::DEVICE_LOST, "Device lost");
        }
        if (preferredQueue >= QueueClass::END) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid upload QueueClass");
        }
        if (commands.empty()) {
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Upload command list must not be empty");
        }

        // 1. Validate every command before touching uploadTimeline or consuming staging tokens.
        std::vector<ResolvedUploadCommand> resolved;
        resolved.reserve(commands.size());
        std::unordered_set<uint64_t> referencedTokens;
        bool                         hasImages           = false;
        bool                         anyPreserveContents = false;

        std::unordered_map<uint64_t, DeviceStagingEntry> tokenSnapshots;
        {
            std::lock_guard ulock(state->uploadStagingMutex);
            for (const auto &cmd : commands) {
                if (!IsValidUploadCommandKind(cmd.kind)) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid UploadCommandKind");
                }
                if (cmd.stagingToken == 0u) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "UploadCommand requires a valid staging token");
                }
                if (cmd.byteSize == 0u) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "UploadCommand byteSize must be nonzero");
                }
                const auto it = state->stagingEntries.find(cmd.stagingToken);
                if (it == state->stagingEntries.end()) {
                    return MakeError(FrameErrorCode::STALE_LEASE, "UploadCommand references unknown or consumed staging token");
                }
                if (it->second.inFlight) {
                    return MakeError(FrameErrorCode::INVALID_STATE, "UploadCommand references staging token already in-flight for submission");
                }
                if (cmd.stagingOffset > it->second.size || cmd.byteSize > it->second.size - cmd.stagingOffset) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "UploadCommand staging slice exceeds staging bounds");
                }
                if (!tokenSnapshots.contains(cmd.stagingToken)) {
                    tokenSnapshots.emplace(cmd.stagingToken, it->second);
                    referencedTokens.insert(cmd.stagingToken);
                }
            }
            for (const uint64_t tok : referencedTokens) {
                state->stagingEntries.at(tok).inFlight = true;
            }
        }

        // Guarantee participating staging tokens exit in-flight state on any pre-submit error.
        struct InFlightTokenGuard {
            State                              &st;
            const std::unordered_set<uint64_t> &tokens;
            bool                                active = true;
            ~InFlightTokenGuard()
            {
                if (!active) {
                    return;
                }
                std::lock_guard ulock(st.uploadStagingMutex);
                for (const uint64_t tok : tokens) {
                    if (const auto it = st.stagingEntries.find(tok); it != st.stagingEntries.end()) {
                        it->second.inFlight = false;
                    }
                }
            }
        } inFlightGuard{*state, referencedTokens};

        for (const auto &cmd : commands) {
            const auto           &staging = tokenSnapshots.at(cmd.stagingToken);
            ResolvedUploadCommand out{};
            out.kind             = cmd.kind;
            out.stagingBuffer    = staging.buffer;
            out.stagingOffset    = staging.offset + cmd.stagingOffset;
            out.byteSize         = cmd.byteSize;
            out.preserveContents = cmd.preserveContents;

            if (cmd.kind == UploadCommandKind::BUFFER) {
                const auto rec = state->buffers.Lookup(cmd.dstBuffer);
                if (!rec) {
                    return MakeError(FrameErrorCode::STALE_LEASE, "UploadCommand references invalid or stale destination buffer");
                }
                if (!rec->desc.usage.TestBit(BufferUsageFlagBit::TRANSFER_DST)) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Destination buffer lacks TRANSFER_DST usage");
                }
                if (cmd.dstOffset > rec->desc.size || cmd.byteSize > rec->desc.size - cmd.dstOffset) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Buffer upload range exceeds destination buffer size");
                }
                out.dstBuffer = rec->native;
                out.dstOffset = cmd.dstOffset;
            } else {
                hasImages = true;
                if (cmd.preserveContents) {
                    anyPreserveContents = true;
                }
                const auto rec = state->images.Lookup(cmd.dstImage);
                if (!rec) {
                    return MakeError(FrameErrorCode::STALE_LEASE, "UploadCommand references invalid or stale destination image");
                }
                if (!rec->desc.usage.TestBit(ImageUsageFlagBit::TRANSFER_DST)) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Destination image lacks TRANSFER_DST usage");
                }
                if (cmd.mipLevel >= rec->desc.mipLevels || cmd.arrayLayer >= rec->desc.arrayLayers) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload mip or layer out of bounds");
                }
                const uint32_t mipW = std::max(1u, rec->desc.extent.width >> cmd.mipLevel);
                const uint32_t mipH = std::max(1u, rec->desc.extent.height >> cmd.mipLevel);
                const uint32_t mipD = std::max(1u, rec->desc.extent.depth >> cmd.mipLevel);
                if (!cmd.imageExtent.width || !cmd.imageExtent.height || !cmd.imageExtent.depth ||
                    cmd.imageOffset.x < 0 || cmd.imageOffset.y < 0 || cmd.imageOffset.z < 0 ||
                    static_cast<uint64_t>(cmd.imageOffset.x) + cmd.imageExtent.width > mipW ||
                    static_cast<uint64_t>(cmd.imageOffset.y) + cmd.imageExtent.height > mipH ||
                    static_cast<uint64_t>(cmd.imageOffset.z) + cmd.imageExtent.depth > mipD) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload offset/extent exceeds mip dimensions");
                }
                const auto &fmt = GetImageFormatInfo(rec->desc.format);
                if (!fmt.blockSize) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload format has zero block size");
                }
                const uint32_t bw       = std::max(1u, fmt.blockWidth);
                const uint32_t bh       = std::max(1u, fmt.blockHeight);
                if ((static_cast<uint32_t>(cmd.imageOffset.x) % bw) != 0u || (static_cast<uint32_t>(cmd.imageOffset.y) % bh) != 0u) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Compressed image upload offset must be block-aligned");
                }
                const uint64_t bx       = (static_cast<uint64_t>(cmd.imageExtent.width) + bw - 1u) / bw;
                const uint64_t by       = (static_cast<uint64_t>(cmd.imageExtent.height) + bh - 1u) / bh;
                uint64_t       tightRow = 0u;
                uint64_t       rows     = 0u;
                if (!CheckedMulU64(bx, fmt.blockSize, tightRow) || !CheckedMulU64(by, cmd.imageExtent.depth, rows)) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload size overflow");
                }
                const uint64_t pitch = cmd.rowPitch ? static_cast<uint64_t>(cmd.rowPitch) : tightRow;
                if (cmd.rowPitch != 0u && cmd.rowPitch < tightRow) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload rowPitch is smaller than tight row size");
                }
                uint64_t needed = 0u;
                if (rows > 0u) {
                    uint64_t strided = 0u;
                    if (!CheckedMulU64(rows - 1u, pitch, strided) || !CheckedAddU64(strided, tightRow, needed)) {
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload strided size overflow");
                    }
                }
                if (cmd.byteSize < needed) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Image upload byteSize is smaller than required image extent");
                }
                out.dstImage     = rec->backing.owned;
                out.dstImageDesc = rec->desc;
                out.mipLevel     = cmd.mipLevel;
                out.arrayLayer   = cmd.arrayLayer;
                out.imageOffset  = cmd.imageOffset;
                out.imageExtent  = cmd.imageExtent;
                out.rowPitch     = cmd.rowPitch;
            }
            resolved.push_back(std::move(out));
        }

        const auto routing = DecideUploadQueue(GetAPI(), state->initInfo.uploadQueuePolicy, state->capabilities.isUMA,
                                               state->capabilities.supportsTransferQueue, preferredQueue, hasImages, anyPreserveContents);

        // 2. Serialize upload timeline submission under uploadSubmitMutex (never blocks concurrent staging memcpy).
        uint64_t                  committedValue  = 0u;
        bool                      postExecuteFail = false;
        std::optional<FrameError> submitError;
        {
            std::lock_guard slock(state->uploadSubmitMutex);
            const uint64_t  uploadValue = state->timelines.AllocateTentative(state->uploadTimelineId);
            auto            nativeRes   = SubmitNativeUploads(resolved, routing, uploadValue);
            if (auto *error = std::get_if<FrameError>(&nativeRes)) {
                const bool gpuCompletedOrFailed = state->timelines.GetCompleted(state->uploadTimelineId) >= uploadValue;
                if (!gpuCompletedOrFailed) {
                    (void)state->timelines.TryRollbackAllocated(state->uploadTimelineId, uploadValue);
                } else {
                    state->timelines.CommitAllocated(state->uploadTimelineId, uploadValue);
                    committedValue  = uploadValue;
                    postExecuteFail = true;
                }
                ObserveFailure(*error);
                submitError = std::move(*error);
            } else {
                state->timelines.CommitAllocated(state->uploadTimelineId, uploadValue);
                committedValue = uploadValue;
            }
        }
        if (submitError && !postExecuteFail) {
            return std::move(*submitError);
        }
        inFlightGuard.active = false;

        // 3. Consume staging tokens and tie ring spans / overflow buffers to committed upload timeline value.
        std::vector<DeviceStagingEntry> consumedOverflows;
        {
            std::lock_guard ulock(state->uploadStagingMutex);
            for (const uint64_t tok : referencedTokens) {
                const auto it = state->stagingEntries.find(tok);
                if (it == state->stagingEntries.end()) {
                    continue;
                }
                if (it->second.isOverflow) {
                    consumedOverflows.push_back(std::move(it->second));
                } else {
                    for (auto &span : state->uploadRingSpans) {
                        if (span.id == it->second.ringSpanId) {
                            span.timelineValue = committedValue;
                            break;
                        }
                    }
                }
                state->stagingEntries.erase(it);
            }
            state->ReclaimDeviceUploadRingLocked();
        }
        if (!consumedOverflows.empty()) {
            RetireSet retire;
            retire.points.push_back(SyncPoint{state->uploadTimelineId, committedValue});
            EnqueueRetire(std::move(retire), [entries = std::move(consumedOverflows)]() mutable {
                for (auto &e : entries) {
                    if (e.buffer && e.cpuPtr) {
                        e.buffer->UnMap();
                    }
                }
                entries.clear();
            });
        }

        if (submitError) {
            return std::move(*submitError);
        }
        return SyncPoint{state->uploadTimelineId, committedValue};
    }

    UploadStatus RhiRenderBackendBase::QueryUpload(SyncPoint point) const noexcept
    {
        if (!point.IsValid() || point.timeline != state->uploadTimelineId) {
            return UploadStatus::FAILED;
        }
        if (point.value > state->timelines.GetCommitted(state->uploadTimelineId)) {
            return UploadStatus::FAILED;
        }
        {
            std::lock_guard lock(state->uploadStatusMutex);
            if (state->failedUploadValues.contains(point.value)) {
                return UploadStatus::FAILED;
            }
        }
        return state->timelines.IsPointCompleted(point) ? UploadStatus::COMPLETE : UploadStatus::PENDING;
    }

    TimelineId RhiRenderBackendBase::GetUploadTimelineId() const noexcept
    {
        return state->uploadTimelineId;
    }

    uint64_t RhiRenderBackendBase::AddUploadCompletionListener(std::function<void()> callback)
    {
        if (!callback) {
            return 0u;
        }
        std::lock_guard lock(state->uploadNotifyMutex);
        const uint64_t  id = state->nextUploadListenerId++;
        if (state->nextUploadListenerId == 0u) {
            state->nextUploadListenerId = 1u;
        }
        state->uploadCompletionListeners.emplace_back(id, std::move(callback));
        return id;
    }

    void RhiRenderBackendBase::RemoveUploadCompletionListener(uint64_t listenerId) noexcept
    {
        if (listenerId == 0u) {
            return;
        }
        std::function<void()> removed;
        {
            std::lock_guard lock(state->uploadNotifyMutex);
            for (auto it = state->uploadCompletionListeners.begin(); it != state->uploadCompletionListeners.end(); ++it) {
                if (it->first == listenerId) {
                    removed = std::move(it->second);
                    state->uploadCompletionListeners.erase(it);
                    break;
                }
            }
        }
    }

    RetireSet RhiRenderBackendBase::CaptureRetireSet() const noexcept
    {
        return state->timelines.CaptureRetireSet();
    }

    bool RhiRenderBackendBase::IsRetired(const RetireSet &retireSet) const noexcept
    {
        return state->timelines.IsRetired(retireSet);
    }

    bool RhiRenderBackendBase::IsPointCompleted(SyncPoint point) const noexcept
    {
        return state->timelines.IsPointCompleted(point);
    }

    void RhiRenderBackendBase::EnqueueRetire(RetireSet retireSet, std::function<void()> releaser)
    {
        state->retireQueue.Enqueue(std::move(retireSet), std::move(releaser));
    }

    size_t RhiRenderBackendBase::ReclaimRetired() noexcept
    {
        return state->retireQueue.Reclaim(state->timelines);
    }

    bool RhiRenderBackendBase::SetTransientAliasingMode(TransientAliasingMode mode) noexcept
    {
        if (!IsValidTransientAliasingMode(mode)) {
            return false;
        }
        return SetBackendTransientAliasingMode(mode);
    }

    TransientAliasingMode RhiRenderBackendBase::GetTransientAliasingMode() const noexcept
    {
        return GetBackendTransientAliasingMode();
    }

    void RhiRenderBackendBase::WaitIdle() noexcept
    {
        {
            std::lock_guard slock(state->uploadSubmitMutex);
            OnWaitIdle();
            if (state->graphicsQueue) {
                std::lock_guard glock(state->graphicsQueueMutex);
                state->graphicsQueue->WaitIdle();
            }
            if (Queue *transfer = state->device.GetQueue(QueueType::TRANSFER)) {
                std::lock_guard clock(state->copyQueueMutex);
                transfer->WaitIdle();
            }
            const uint64_t committedUploads = state->timelines.GetCommitted(state->uploadTimelineId);
            if (committedUploads > 0u) {
                (void)state->timelines.AdvanceCompleted(state->uploadTimelineId, committedUploads);
            }
        }
        (void)ReclaimRetired();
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

    TimelineRegistry &RhiRenderBackendBase::GetTimelineRegistry() noexcept
    {
        return state->timelines;
    }

    const TimelineRegistry &RhiRenderBackendBase::GetTimelineRegistry() const noexcept
    {
        return state->timelines;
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
        }
    }

    void RhiRenderBackendBase::MarkDeviceLost() noexcept
    {
        state->deviceLost.store(true, std::memory_order_release);
    }

    void RhiRenderBackendBase::NotifyUploadCompleted(uint64_t uploadValue, bool failed) noexcept
    {
        if (failed && uploadValue > 0u) {
            std::lock_guard lock(state->uploadStatusMutex);
            state->failedUploadValues.insert(uploadValue);
        }
        if (uploadValue > 0u) {
            (void)state->timelines.AdvanceCompleted(state->uploadTimelineId, uploadValue);
        }
        std::vector<std::function<void()>> listeners;
        {
            std::lock_guard lock(state->uploadNotifyMutex);
            listeners.reserve(state->uploadCompletionListeners.size());
            for (const auto &entry : state->uploadCompletionListeners) {
                if (entry.second) {
                    listeners.push_back(entry.second);
                }
            }
        }
        for (const auto &listener : listeners) {
            listener();
        }
    }

    std::mutex &RhiRenderBackendBase::GetUploadSubmitMutex() noexcept
    {
        return state->uploadSubmitMutex;
    }

    std::mutex &RhiRenderBackendBase::GetGraphicsQueueMutex() noexcept
    {
        return state->graphicsQueueMutex;
    }

    std::mutex &RhiRenderBackendBase::GetCopyQueueMutex() noexcept
    {
        return state->copyQueueMutex;
    }

    // Internal handle resolution and surface services for RhiFrameContextBase.
    std::optional<FrameError> RhiRenderBackendBase::ResolveGraphHandles(const FrozenFrameGraph    &graph,
                                                                        const FrameGraphAnalysis  &analysis,
                                                                        TimelineId                 contextTimeline,
                                                                        ResolvedFrameGraphHandles &outResolved) noexcept
    {
        const auto &data = graph.GetData();
        outResolved.buffers.assign(data.buffers.size(), {});
        outResolved.images.assign(data.images.size(), {});

        for (const uint32_t i : analysis.usedBuffers) {
            const auto &input = data.buffers[i];
            if (input.transient) {
                continue;
            }
            const auto rec = state->buffers.Lookup(input.buffer);
            if (!rec) {
                return MakeError(FrameErrorCode::STALE_LEASE, "Graph references invalid or stale buffer handle");
            }
            if (rec->native->GetDevice() != &state->device) {
                return MakeError(FrameErrorCode::WRONG_CONTEXT, "Buffer belongs to another device");
            }
            if (input.size != rec->desc.size) {
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Graph buffer size does not match native buffer");
            }
            if ((input.usage.value & ~rec->desc.usage.value) != 0u) {
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Graph buffer declares usage bits unsupported by native buffer");
            }
            outResolved.buffers[i] = rec->native;
        }

        for (const uint32_t i : analysis.usedImages) {
            const auto &input = data.images[i];
            if (input.transient) {
                continue;
            }
            if (input.surface.IsValid()) {
                const auto surf = state->surfaces.Lookup(input.surface);
                if (!surf) {
                    return MakeError(FrameErrorCode::STALE_LEASE, "Graph references invalid or stale surface handle");
                }
                if (auto ownerErr = state->ClaimSurfaceOwner(*surf, contextTimeline)) {
                    return ownerErr;
                }
                ImageHandle acqImageHandle;
                {
                    std::lock_guard slock(surf->mutex);
                    const auto      acqIt = std::find_if(surf->activeAcquires.begin(), surf->activeAcquires.end(),
                                                         [&](const SurfaceAcquireEntry &e) {
                                                             return e.acquireSerial == input.surfaceAcquireSerial && !e.submitted;
                                                         });
                    if (acqIt == surf->activeAcquires.end()) {
                        return MakeError(FrameErrorCode::STALE_LEASE, "Graph references inactive or already-submitted surface acquire serial");
                    }
                    acqImageHandle = acqIt->imageHandle;
                }
                if (input.image.IsValid() && input.image != acqImageHandle) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Graph image handle does not match acquired surface image");
                }
                const auto imgRec = state->images.Lookup(acqImageHandle);
                if (!imgRec) {
                    return MakeError(FrameErrorCode::STALE_LEASE, "Acquired surface image handle is no longer alive");
                }
                if (imgRec->desc.format != input.descriptor.format || imgRec->desc.extent.width != input.descriptor.extent.width ||
                    imgRec->desc.extent.height != input.descriptor.extent.height || imgRec->desc.extent.depth != input.descriptor.extent.depth) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Graph surface image descriptor does not match acquired image");
                }
                outResolved.images[i] = imgRec->backing;
                if (surf->swapChainPin) {
                    outResolved.pins.push_back(surf->swapChainPin);
                }
            } else {
                const auto rec = state->images.Lookup(input.image);
                if (!rec) {
                    return MakeError(FrameErrorCode::STALE_LEASE, "Graph references invalid or stale image handle");
                }
                if (rec->surfaceOwned) {
                    const auto surf = state->surfaces.Lookup(rec->surfaceHandle);
                    if (!surf) {
                        return MakeError(FrameErrorCode::STALE_LEASE, "Surface-backed image acquire is no longer active");
                    }
                    if (auto ownerErr = state->ClaimSurfaceOwner(*surf, contextTimeline)) {
                        return ownerErr;
                    }
                    std::lock_guard slock(surf->mutex);
                    if (std::none_of(surf->activeAcquires.begin(), surf->activeAcquires.end(), [&](const SurfaceAcquireEntry &e) {
                            return e.acquireSerial == rec->surfaceAcquireSerial && !e.submitted;
                        })) {
                        return MakeError(FrameErrorCode::STALE_LEASE, "Surface-backed image acquire is no longer active");
                    }
                }
                const auto &nativeDesc = rec->backing->GetDescriptor();
                if (nativeDesc.imageType != input.descriptor.imageType || nativeDesc.format != input.descriptor.format ||
                    nativeDesc.extent.width != input.descriptor.extent.width || nativeDesc.extent.height != input.descriptor.extent.height ||
                    nativeDesc.extent.depth != input.descriptor.extent.depth || nativeDesc.mipLevels != input.descriptor.mipLevels ||
                    nativeDesc.arrayLayers != input.descriptor.arrayLayers || nativeDesc.samples != input.descriptor.samples ||
                    (input.descriptor.usage.value & ~nativeDesc.usage.value) != 0u) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Graph image descriptor does not match native image");
                }
                outResolved.images[i] = rec->backing;
            }
        }

        auto resolveShader = [&](ShaderHandle sh) -> std::optional<FrameError> {
            if (!sh.IsValid()) {
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Pass references invalid shader handle");
            }
            if (outResolved.shaders.contains(sh)) {
                return std::nullopt;
            }
            const auto rec = state->shaders.Lookup(sh);
            if (!rec) {
                return MakeError(FrameErrorCode::STALE_LEASE, "Pass references invalid or stale shader handle");
            }
            if (const auto *metaRefl = data.FindShaderReflection(sh);
                metaRefl && ShaderReflectionFingerprint(*metaRefl) != ShaderReflectionFingerprint(*rec->reflection)) {
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Graph shader reflection metadata does not match native shader");
            }
            outResolved.shaders.emplace(sh, rec->native);
            return std::nullopt;
        };

        auto resolveGroups = [&](const FrameBindingGroups &groups) -> std::optional<FrameError> {
            for (const auto &use : groups) {
                if (!use.group) {
                    continue;
                }
                const auto &gdata = use.group->GetData();
                if (auto err = resolveShader(gdata.layoutOwner)) {
                    return err;
                }
                for (const auto &smp : gdata.samplers) {
                    if (outResolved.samplers.contains(smp.sampler)) {
                        continue;
                    }
                    const auto rec = state->samplers.Lookup(smp.sampler);
                    if (!rec) {
                        return MakeError(FrameErrorCode::STALE_LEASE, "Binding group references invalid or stale sampler handle");
                    }
                    if (const auto *metaDesc = data.FindSamplerDesc(smp.sampler); metaDesc && !(*metaDesc == rec->desc)) {
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Graph sampler metadata does not match native sampler");
                    }
                    outResolved.samplers.emplace(smp.sampler, rec->native);
                }
            }
            return std::nullopt;
        };

        for (const uint32_t passIndex : analysis.livePasses) {
            const auto &pass = data.passes[passIndex];
            if (const auto *raster = std::get_if<FrameRasterPass>(&pass)) {
                for (const auto &draw : raster->draws) {
                    if (auto err = resolveShader(draw.shader)) {
                        return err;
                    }
                    if (auto err = resolveGroups(draw.groups)) {
                        return err;
                    }
                }
            } else if (const auto *compute = std::get_if<FrameComputePass>(&pass)) {
                if (auto err = resolveShader(compute->shader)) {
                    return err;
                }
                if (auto err = resolveGroups(compute->groups)) {
                    return err;
                }
            }
        }
        return std::nullopt;
    }

    std::variant<FrameError, BufferHandle>
    RhiRenderBackendBase::RegisterInternalUploadBuffer(const BackendBufferDesc &desc, BufferPtr native, uint8_t *persistentMapped) noexcept
    {
        auto rec                = std::make_shared<BufferRecord>();
        rec->desc               = desc;
        rec->desc.debugName     = nullptr;
        rec->native             = std::move(native);
        rec->persistentMapped   = persistentMapped;
        rec->internalUploadPage = true;
        const auto handle       = state->buffers.AllocateShared(std::move(rec));
        if (!handle.IsValid()) {
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Internal upload buffer handle table exhausted");
        }
        return handle;
    }

    void RhiRenderBackendBase::UnregisterInternalUploadBuffer(BufferHandle handle) noexcept
    {
        if (!handle.IsValid()) {
            return;
        }
        (void)state->buffers.Take(handle);
    }

    std::optional<FrameError>
    RhiRenderBackendBase::LookupBufferForReadback(BufferHandle handle, BackendBufferDesc &outDesc, BufferPtr &outNative) const noexcept
    {
        const auto rec = state->buffers.Lookup(handle);
        if (!rec) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Readback references invalid or stale buffer handle");
        }
        outDesc   = rec->desc;
        outNative = rec->native;
        return std::nullopt;
    }

    std::optional<FrameError>
    RhiRenderBackendBase::LookupImageForReadback(ImageHandle handle, BackendImageDesc &outDesc, FrameImageBacking &outBacking) const noexcept
    {
        const auto rec = state->images.Lookup(handle);
        if (!rec) {
            return MakeError(FrameErrorCode::STALE_LEASE, "Readback references invalid or stale image handle");
        }
        outDesc    = rec->desc;
        outBacking = rec->backing;
        return std::nullopt;
    }

    std::optional<FrameError> RhiRenderBackendBase::ValidateAndCollectPresents(const FrozenFrameGraph                 *graph,
                                                                               std::span<const SurfacePresentItem>     presents,
                                                                               TimelineId                              contextTimeline,
                                                                               std::vector<SwapChain *>               &outSwapChains,
                                                                               std::vector<uint64_t>                  &outSerials,
                                                                               std::vector<PendingSurfacePresentInfo> &outPending,
                                                                               std::vector<SemaphoreSubmitInfo>       &outWaits,
                                                                               std::vector<SemaphoreSubmitInfo>       &outSignals) noexcept
    {
        if (graph) {
            for (const auto &img : graph->GetData().images) {
                SurfaceHandle surfH = img.surface;
                uint64_t      acqS  = img.surfaceAcquireSerial;
                if (!surfH.IsValid() && !img.transient && img.image.IsValid()) {
                    if (const auto rec = state->images.Lookup(img.image); rec && rec->surfaceOwned) {
                        surfH = rec->surfaceHandle;
                        acqS  = rec->surfaceAcquireSerial;
                    }
                }
                if (surfH.IsValid()) {
                    const bool listed = std::any_of(presents.begin(), presents.end(), [&](const SurfacePresentItem &p) {
                        return p.surface == surfH && p.acquireSerial == acqS;
                    });
                    if (!listed) {
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT,
                                         "Graph references acquired surface image missing from Submit presents");
                    }
                }
            }
        }

        std::vector<std::pair<SurfaceHandle, uint64_t>> seenPresents;
        outSwapChains.reserve(presents.size());
        outSerials.reserve(presents.size());
        outPending.reserve(presents.size());
        for (const auto &item : presents) {
            if (std::any_of(seenPresents.begin(), seenPresents.end(),
                            [&](const auto &p) { return p.first == item.surface && p.second == item.acquireSerial; })) {
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Duplicate surface present item");
            }
            seenPresents.emplace_back(item.surface, item.acquireSerial);

            const auto surf = state->surfaces.Lookup(item.surface);
            if (!surf || !surf->swapChain) {
                return MakeError(FrameErrorCode::STALE_LEASE, "Present references invalid or stale surface handle");
            }
            if (auto ownerErr = state->ClaimSurfaceOwner(*surf, contextTimeline)) {
                return ownerErr;
            }
            std::lock_guard slock(surf->mutex);
            const auto      acqIt = std::find_if(surf->activeAcquires.begin(), surf->activeAcquires.end(), [&](const SurfaceAcquireEntry &e) {
                return e.acquireSerial == item.acquireSerial && !e.submitted;
            });
            if (acqIt == surf->activeAcquires.end()) {
                return MakeError(FrameErrorCode::INVALID_STATE, "Present references unknown or already-submitted acquire serial");
            }
            if (acqIt->acquired) {
                outWaits.push_back({acqIt->acquired, 0u, PipelineStageBit::TOP});
            }
            if (acqIt->rendered) {
                outSignals.push_back({acqIt->rendered, 0u, PipelineStageBit::BOTTOM});
            }
            outSwapChains.push_back(surf->swapChain.Get());
            outSerials.push_back(item.acquireSerial);
            outPending.push_back({item.surface, item.acquireSerial, acqIt->imageHandle, surf->swapChainPin, false, false});
        }
        return std::nullopt;
    }

    void RhiRenderBackendBase::MarkPresentsSubmitted(std::span<const PendingSurfacePresentInfo> presents,
                                                     std::span<const uint8_t>                   handledPresents) noexcept
    {
        for (size_t i = 0; i < presents.size(); ++i) {
            const auto surf = state->surfaces.Lookup(presents[i].surface);
            if (!surf) {
                continue;
            }
            std::lock_guard slock(surf->mutex);
            for (auto &acq : surf->activeAcquires) {
                if (acq.acquireSerial == presents[i].acquireSerial) {
                    acq.submitted = true;
                    if (presents[i].presented || (i < handledPresents.size() && handledPresents[i])) {
                        acq.presented = true;
                    }
                    break;
                }
            }
        }
    }

    void RhiRenderBackendBase::MarkPresentPresented(SurfaceHandle surface, uint64_t acquireSerial) noexcept
    {
        const auto surf = state->surfaces.Lookup(surface);
        if (!surf) {
            return;
        }
        std::lock_guard slock(surf->mutex);
        for (auto &acq : surf->activeAcquires) {
            if (acq.acquireSerial == acquireSerial) {
                acq.presented = true;
                break;
            }
        }
    }

    void RhiRenderBackendBase::RetireSurfaceAcquire(SurfaceHandle surface, uint64_t acquireSerial, ImageHandle imageHandle) noexcept
    {
        if (imageHandle.IsValid()) {
            (void)state->images.Take(imageHandle);
        }
        if (const auto surf = state->surfaces.Lookup(surface)) {
            std::lock_guard slock(surf->mutex);
            std::erase_if(surf->activeAcquires, [&](const SurfaceAcquireEntry &e) { return e.acquireSerial == acquireSerial; });
        }
    }

    void RhiRenderBackendBase::ReleaseFrameContext(TimelineId timelineId) noexcept
    {
        state->timelines.MarkTerminated(timelineId);
        const uint32_t prev = state->activeFrameContexts.load(std::memory_order_acquire);
        if (prev > 0u) {
            state->activeFrameContexts.fetch_sub(1u, std::memory_order_acq_rel);
        }
    }

} // namespace sky::aurora
