#include <rdg/MetalRenderBackend.h>

#include "MetalBindlessTable.h"
#include "MetalFrameContext.h"
#include <MetalBuffer.h>
#include <MetalDevice.h>
#include <MetalImage.h>
#include <MetalQueue.h>
#include <MetalSync.h>
#include <common/BackendValidationUtils.h>

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

namespace sky::aurora {

    namespace {
        FrameError MakeError(FrameErrorCode code, const char *message = nullptr)
        {
            return FrameError{code, message ? message : std::string{}};
        }

        struct MetalUploadPins {
            std::vector<BufferPtr> buffers;
            std::vector<ImagePtr>  images;
        };

        struct PreparedMetalUpload {
            UploadCommandKind kind          = UploadCommandKind::BUFFER;
            id<MTLBuffer>     srcBuffer     = nil;
            uint64_t          srcOffset     = 0;
            uint64_t          byteSize      = 0;
            id<MTLBuffer>     dstBuffer     = nil;
            uint64_t          dstOffset     = 0;
            id<MTLTexture>    dstTexture    = nil;
            uint64_t          bytesPerRow   = 0;
            uint64_t          bytesPerImage = 0;
            Extent3D          imageExtent{};
            Offset3D          imageOffset{};
            uint32_t          mipLevel      = 0;
            uint32_t          arrayLayer    = 0;
        };
    } // namespace

    // Orders async upload completions in ascending committed order, delivers outside locks, and drains on WaitIdle/teardown.
    struct MetalRenderBackend::UploadRelay {
        std::mutex              mutex;
        std::condition_variable cv;
        MetalRenderBackend     *backend = nullptr;
        std::deque<uint64_t>    committedValues;
        std::map<uint64_t, bool> completedMap;
        uint32_t                pendingHandlers = 0u;
        uint32_t                inFlight        = 0u;
        bool                    draining        = false;
        bool                    detached        = false;

        void RegisterCommitted(uint64_t uploadValue)
        {
            std::lock_guard lock(mutex);
            committedValues.push_back(uploadValue);
            ++pendingHandlers;
        }

        void RegisterAndCompleteImmediate(uint64_t uploadValue) noexcept
        {
            {
                std::lock_guard lock(mutex);
                committedValues.push_back(uploadValue);
            }
            OnHandlerCompleted(uploadValue, false, /*wasPendingHandler=*/false);
        }

        void WaitPendingHandlers() noexcept
        {
            std::unique_lock lock(mutex);
            cv.wait(lock, [this]() { return pendingHandlers == 0u && !draining; });
        }

        void Detach() noexcept
        {
            std::unique_lock lock(mutex);
            detached = true;
            backend  = nullptr;
            cv.wait(lock, [this]() { return inFlight == 0u; });
        }

        void OnHandlerCompleted(uint64_t uploadValue, bool failed, bool wasPendingHandler = true) noexcept
        {
            MetalRenderBackend *target    = nullptr;
            bool                isDrainer = false;
            {
                std::lock_guard lock(mutex);
                completedMap[uploadValue] = failed;
                if (!detached && backend != nullptr) {
                    target = backend;
                    if (!draining) {
                        draining  = true;
                        isDrainer = true;
                        ++inFlight;
                    }
                }
            }

            // Host-signal an errored batch promptly even if another thread is currently draining earlier completions.
            if (!isDrainer && failed && uploadValue > 0u) {
                MetalRenderBackend *sigTarget = nullptr;
                {
                    std::lock_guard lock(mutex);
                    if (!detached && backend != nullptr) {
                        sigTarget = backend;
                        ++inFlight;
                    }
                }
                if (sigTarget != nullptr) {
                    if (Semaphore *sem = sigTarget->GetUploadSemaphore()) {
                        sem->Signal(uploadValue);
                    }
                    bool notifyDetach = false;
                    {
                        std::lock_guard lock(mutex);
                        if (--inFlight == 0u && detached) {
                            notifyDetach = true;
                        }
                    }
                    if (notifyDetach) {
                        cv.notify_all();
                    }
                }
            }

            if (isDrainer) {
                for (;;) {
                    std::vector<std::pair<uint64_t, bool>> ready;
                    {
                        std::lock_guard lock(mutex);
                        while (!committedValues.empty()) {
                            const uint64_t frontVal = committedValues.front();
                            const auto     it       = completedMap.find(frontVal);
                            if (it == completedMap.end()) {
                                break;
                            }
                            ready.emplace_back(frontVal, it->second);
                            completedMap.erase(it);
                            committedValues.pop_front();
                        }
                        if (ready.empty() || detached || backend == nullptr) {
                            draining = false;
                            --inFlight;
                            break;
                        }
                    }
                    for (const auto &[val, isFailed] : ready) {
                        if (isFailed && val > 0u) {
                            if (Semaphore *sem = target->GetUploadSemaphore()) {
                                sem->Signal(val);
                            }
                        }
                        target->NotifyUploadCompleted(val, isFailed);
                    }
                }
            }

            bool shouldNotify = false;
            {
                std::lock_guard lock(mutex);
                if (wasPendingHandler && pendingHandlers > 0u) {
                    --pendingHandlers;
                }
                if ((pendingHandlers == 0u && !draining) || (inFlight == 0u && detached)) {
                    shouldNotify = true;
                }
            }
            if (shouldNotify) {
                cv.notify_all();
            }
        }
    };

    MetalRenderBackend::MetalRenderBackend(MetalDevice &device)
        : RhiRenderBackendBase(device)
        , metalDevice(device)
        , uploadRelay(std::make_shared<UploadRelay>())
        , bindlessRetireAlive(std::make_shared<uint8_t>(1u))
    {
        uploadRelay->backend = this;
    }

    MetalRenderBackend::~MetalRenderBackend()
    {
        static_cast<Device &>(metalDevice).WaitIdle();
        if (uploadRelay) {
            uploadRelay->WaitPendingHandlers();
            uploadRelay->Detach();
        }
        ShutdownBase();
        bindlessRetireAlive.reset();
        uploadSemaphore.Reset(nullptr);
    }

    bool MetalRenderBackend::InitBackend(const RenderBackendInit &init)
    {
        MutableAdapterInfo().name = GetDevice().GetDeviceInfo();

        auto &caps                         = MutableCapabilities();
        caps.supportsDepthStencilResolve   = !init.forceDisableDepthStencilResolve && metalDevice.SupportsDepthStencilResolve();
        caps.supportedDepthResolveModeMask = caps.supportsDepthStencilResolve ? metalDevice.GetSupportedDepthResolveModeMask() : 0u;
        caps.supportsResidencySet          = !init.forceDisableResidencySet && metalDevice.SupportsResidencySet();
        if (init.forceDisableBindless) {
            caps.bindless             = BindlessCapability::NONE;
            caps.maxBindlessResources = 0u;
            caps.maxBindlessSamplers  = 0u;
        }
        bindlessEnabled     = (caps.bindless != BindlessCapability::NONE);
        residencySetEnabled = caps.supportsResidencySet;

        Semaphore::Descriptor semDesc{};
        semDesc.type         = SemaphoreType::TIMELINE;
        semDesc.initialValue = 0u;
        uploadSemaphore      = SemaphorePtr(metalDevice.CreateSema(semDesc));
        return uploadSemaphore != nullptr;
    }

    std::variant<FrameError, std::unique_ptr<IFrameContext>>
    MetalRenderBackend::CreateNativeFrameContext(const FrameContextInit &init, TimelineId timelineId) noexcept
    {
        auto ctx = std::make_unique<MetalFrameContext>(*this, metalDevice, timelineId);
        if (!ctx->InitBase(init)) {
            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Failed to initialize MetalFrameContext");
        }
        return std::unique_ptr<IFrameContext>(std::move(ctx));
    }

    FrameOperationResult MetalRenderBackend::UnregisterBindless(BindlessHandle handle) noexcept
    {
        if (GetCapabilities().bindless == BindlessCapability::NONE) {
            return MakeError(FrameErrorCode::UNSUPPORTED, "Bindless is disabled or unsupported");
        }
        auto *table = metalDevice.GetBindlessTable();
        if (table == nullptr) {
            return MakeError(FrameErrorCode::UNSUPPORTED, "Metal bindless table unavailable");
        }
        auto begun = table->BeginUnregister(handle);
        if (std::holds_alternative<FrameError>(begun)) {
            return begun;
        }
        auto retire = CaptureRetireSet();
        if (IsRetired(retire)) {
            table->FinishUnregister(handle);
        } else {
            std::weak_ptr<const uint8_t> weakAlive = bindlessRetireAlive;
            EnqueueRetire(std::move(retire), [table, handle, weakAlive]() {
                if (weakAlive.expired()) {
                    return;
                }
                table->FinishUnregister(handle);
            });
        }
        return FrameOperationComplete{};
    }

    uint64_t MetalRenderBackend::GetPendingCopyQueueUploadValue() const noexcept
    {
        const uint64_t copyVal = lastCopyQueueUploadValue.load(std::memory_order_acquire);
        if (copyVal == 0u) {
            return 0u;
        }
        const uint64_t completed = GetTimelineRegistry().GetCompleted(GetUploadTimelineId());
        return copyVal > completed ? copyVal : 0u;
    }

    FrameOperationResult MetalRenderBackend::SubmitNativeUploads(std::span<const ResolvedUploadCommand> commands,
                                                                 const UploadRoutingDecision           &routing,
                                                                 uint64_t                               uploadValue) noexcept
    {
        if (commands.empty()) {
            if (uploadRelay) {
                uploadRelay->RegisterAndCompleteImmediate(uploadValue);
            } else {
                NotifyUploadCompleted(uploadValue, false);
            }
            return FrameOperationComplete{};
        }
        @autoreleasepool {
            id<MTLDevice> nativeDevice = (__bridge id<MTLDevice>)metalDevice.GetNativeDevice();
            Queue        *transferQ    = metalDevice.GetQueue(QueueType::TRANSFER);
            Queue        *graphicsQ    = metalDevice.GetQueue(QueueType::GRAPHICS);
            const bool    useCopyQueue = routing.useCopyQueue && (transferQ != nullptr);
            Queue        *targetQueue  = useCopyQueue ? transferQ : graphicsQ;
            if (nativeDevice == nil || targetQueue == nullptr) {
                return MakeError(FrameErrorCode::INVALID_STATE, "Metal upload device or command queue unavailable");
            }
            id<MTLCommandQueue> mtlQueue = (__bridge id<MTLCommandQueue>)static_cast<MetalQueue *>(targetQueue)->GetNativeHandle();
            if (mtlQueue == nil) {
                return MakeError(FrameErrorCode::INVALID_STATE, "Metal upload native command queue unavailable");
            }

            // 1. Validate every command and build zero-copy blit ops before acquiring any queue mutex.
            auto                             pins = std::make_shared<MetalUploadPins>();
            std::vector<PreparedMetalUpload> prepared;
            std::vector<id<MTLBuffer>>       repackStaging;
            prepared.reserve(commands.size());

            for (const auto &cmd : commands) {
                if (!cmd.stagingBuffer || cmd.stagingBuffer->GetDevice() != &metalDevice) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal upload staging buffer belongs to another device");
                }
                id<MTLBuffer> srcBuf = (__bridge id<MTLBuffer>)static_cast<MetalBuffer *>(cmd.stagingBuffer.Get())->GetNativeHandle();
                if (srcBuf == nil) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal upload staging buffer has no native buffer");
                }
                if (cmd.stagingOffset > cmd.stagingBuffer->GetSize() || cmd.byteSize > cmd.stagingBuffer->GetSize() - cmd.stagingOffset) {
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal upload staging slice exceeds staging buffer bounds");
                }

                if (cmd.kind == UploadCommandKind::BUFFER) {
                    if (!cmd.dstBuffer || cmd.dstBuffer->GetDevice() != &metalDevice) {
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal buffer upload target belongs to another device");
                    }
                    if (cmd.dstOffset > cmd.dstBuffer->GetSize() || cmd.byteSize > cmd.dstBuffer->GetSize() - cmd.dstOffset) {
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal buffer upload range exceeds destination buffer");
                    }
                    if (cmd.byteSize == 0u) {
                        continue;
                    }
                    id<MTLBuffer> dstBuf = (__bridge id<MTLBuffer>)static_cast<MetalBuffer *>(cmd.dstBuffer.Get())->GetNativeHandle();
                    if (dstBuf == nil) {
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal buffer upload target has no native buffer");
                    }
                    PreparedMetalUpload op{};
                    op.kind      = UploadCommandKind::BUFFER;
                    op.srcBuffer = srcBuf;
                    op.srcOffset = cmd.stagingOffset;
                    op.byteSize  = cmd.byteSize;
                    op.dstBuffer = dstBuf;
                    op.dstOffset = cmd.dstOffset;
                    prepared.push_back(op);
                    pins->buffers.push_back(cmd.stagingBuffer);
                    pins->buffers.push_back(cmd.dstBuffer);
                } else {
                    if (!cmd.dstImage || cmd.dstImage->GetDevice() != &metalDevice) {
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal image upload target belongs to another device");
                    }
                    if (cmd.imageOffset.x < 0 || cmd.imageOffset.y < 0 || cmd.imageOffset.z < 0 ||
                        !cmd.imageExtent.width || !cmd.imageExtent.height || !cmd.imageExtent.depth) {
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid Metal image upload offset or extent");
                    }
                    id<MTLTexture> dstTex = (__bridge id<MTLTexture>)static_cast<MetalImage *>(cmd.dstImage.Get())->GetNativeHandle();
                    if (dstTex == nil) {
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal image upload target has no native texture");
                    }
                    const auto &fmtInfo = GetImageFormatInfo(cmd.dstImageDesc.format);
                    if (!fmtInfo.blockSize) {
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal image upload format has zero block size");
                    }
                    const uint32_t blockW  = std::max(1u, fmtInfo.blockWidth);
                    const uint32_t blockH  = std::max(1u, fmtInfo.blockHeight);
                    const uint64_t blocksX = (static_cast<uint64_t>(cmd.imageExtent.width) + blockW - 1u) / blockW;
                    const uint64_t blocksY = (static_cast<uint64_t>(cmd.imageExtent.height) + blockH - 1u) / blockH;
                    const uint32_t depth   = std::max(1u, cmd.imageExtent.depth);
                    uint64_t       tightRow = 0u;
                    uint64_t       totalRows = 0u;
                    if (!CheckedMulU64(blocksX, fmtInfo.blockSize, tightRow) || !CheckedMulU64(blocksY, depth, totalRows)) {
                        return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal image upload dimensions overflow");
                    }
                    const uint64_t bytesPerRow = cmd.rowPitch != 0u ? static_cast<uint64_t>(cmd.rowPitch) : tightRow;
                    if (bytesPerRow < tightRow) {
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal image upload rowPitch is smaller than tight row bytes");
                    }
                    uint64_t bytesPerImage = 0u;
                    uint64_t neededBytes   = 0u;
                    if (!CheckedMulU64(bytesPerRow, blocksY, bytesPerImage)) {
                        return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal image upload slice pitch overflow");
                    }
                    if (totalRows > 0u) {
                        uint64_t strided = 0u;
                        if (!CheckedMulU64(totalRows - 1u, bytesPerRow, strided) || !CheckedAddU64(strided, tightRow, neededBytes)) {
                            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal image upload strided size overflow");
                        }
                    }
                    if (cmd.byteSize == 0u || cmd.byteSize < neededBytes) {
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal image upload payload is smaller than required extent");
                    }

                    PreparedMetalUpload op{};
                    op.kind          = UploadCommandKind::IMAGE;
                    op.dstTexture    = dstTex;
                    op.imageExtent   = {cmd.imageExtent.width, cmd.imageExtent.height, depth};
                    op.imageOffset   = cmd.imageOffset;
                    op.mipLevel      = cmd.mipLevel;
                    op.arrayLayer    = cmd.arrayLayer;

                    // Zero-copy directly from device upload ring whenever offset and row pitch satisfy block alignment.
                    const bool metalAligned = (cmd.stagingOffset % fmtInfo.blockSize == 0u) && (bytesPerRow % fmtInfo.blockSize == 0u);
                    if (metalAligned) {
                        op.srcBuffer     = srcBuf;
                        op.srcOffset     = cmd.stagingOffset;
                        op.bytesPerRow   = bytesPerRow;
                        op.bytesPerImage = bytesPerImage;
                        pins->buffers.push_back(cmd.stagingBuffer);
                    } else {
                        uint64_t packedBytes = 0u;
                        if (!CheckedMulU64(tightRow, totalRows, packedBytes)) {
                            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal image repack staging size overflow");
                        }
                        MTLResourceOptions opts = MTLResourceStorageModeShared;
                        if (@available(macOS 10.15, iOS 13.0, *)) {
                            opts |= MTLResourceHazardTrackingModeTracked;
                        }
                        id<MTLBuffer> repack = [nativeDevice newBufferWithLength:static_cast<NSUInteger>(packedBytes) options:opts];
                        if (repack == nil || [repack contents] == nullptr || [srcBuf contents] == nullptr) {
                            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal image repack staging allocation failed");
                        }
                        const auto *srcBase = static_cast<const uint8_t *>([srcBuf contents]) + cmd.stagingOffset;
                        auto       *dstBase = static_cast<uint8_t *>([repack contents]);
                        for (uint64_t r = 0u; r < totalRows; ++r) {
                            std::memcpy(dstBase + r * tightRow, srcBase + r * bytesPerRow, static_cast<size_t>(tightRow));
                        }
                        op.srcBuffer     = repack;
                        op.srcOffset     = 0u;
                        op.bytesPerRow   = tightRow;
                        op.bytesPerImage = tightRow * blocksY;
                        repackStaging.push_back(repack);
                    }

                    prepared.push_back(op);
                    pins->images.push_back(cmd.dstImage);
                }
            }

            if (prepared.empty()) {
                if (uploadRelay) {
                    uploadRelay->RegisterAndCompleteImmediate(uploadValue);
                } else {
                    NotifyUploadCompleted(uploadValue, false);
                }
                return FrameOperationComplete{};
            }

            // 2. Acyclic lock DAG: uploadSubmitMutex (held by caller) -> (copyQueueMutex | graphicsQueueMutex).
            std::lock_guard queueLock(useCopyQueue ? GetCopyQueueMutex() : GetGraphicsQueueMutex());

            id<MTLCommandBuffer> cmdBuf = [mtlQueue commandBuffer];
            if (cmdBuf == nil) {
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal upload command buffer creation failed");
            }

            void *uploadEventPtr =
                uploadSemaphore ? static_cast<MetalSemaphore *>(uploadSemaphore.Get())->GetSharedEvent() : nullptr;

            // Preserve uploadTimeline ordering when switching between GRAPHICS and TRANSFER queues.
            const uint64_t completedUpload = GetTimelineRegistry().GetCompleted(GetUploadTimelineId());
            if (uploadEventPtr != nullptr && lastUploadEventValue > 0u && lastUploadUsedCopyQueue != useCopyQueue &&
                lastUploadEventValue > completedUpload) {
                if (@available(macOS 10.14, iOS 12.0, *)) {
                    [cmdBuf encodeWaitForEvent:(__bridge id<MTLSharedEvent>)uploadEventPtr value:lastUploadEventValue];
                }
            }

            id<MTLBlitCommandEncoder> blit = [cmdBuf blitCommandEncoder];
            if (blit == nil) {
                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal upload blit encoder creation failed");
            }
            for (const auto &op : prepared) {
                if (op.kind == UploadCommandKind::BUFFER) {
                    [blit copyFromBuffer:op.srcBuffer
                            sourceOffset:static_cast<NSUInteger>(op.srcOffset)
                                toBuffer:op.dstBuffer
                       destinationOffset:static_cast<NSUInteger>(op.dstOffset)
                                    size:static_cast<NSUInteger>(op.byteSize)];
                } else {
                    [blit copyFromBuffer:op.srcBuffer
                            sourceOffset:static_cast<NSUInteger>(op.srcOffset)
                       sourceBytesPerRow:static_cast<NSUInteger>(op.bytesPerRow)
                     sourceBytesPerImage:static_cast<NSUInteger>(op.bytesPerImage)
                              sourceSize:MTLSizeMake(static_cast<NSUInteger>(op.imageExtent.width),
                                                     static_cast<NSUInteger>(op.imageExtent.height),
                                                     static_cast<NSUInteger>(op.imageExtent.depth))
                               toTexture:op.dstTexture
                        destinationSlice:static_cast<NSUInteger>(op.arrayLayer)
                        destinationLevel:static_cast<NSUInteger>(op.mipLevel)
                       destinationOrigin:MTLOriginMake(static_cast<NSUInteger>(op.imageOffset.x),
                                                       static_cast<NSUInteger>(op.imageOffset.y),
                                                       static_cast<NSUInteger>(op.imageOffset.z))];
                }
            }
            [blit endEncoding];

            if (uploadEventPtr != nullptr && uploadValue > 0u) {
                if (@available(macOS 10.14, iOS 12.0, *)) {
                    [cmdBuf encodeSignalEvent:(__bridge id<MTLSharedEvent>)uploadEventPtr value:uploadValue];
                }
            }

            std::shared_ptr<UploadRelay> relayCopy = uploadRelay;
            auto                         repackPin = std::make_shared<std::vector<id<MTLBuffer>>>(std::move(repackStaging));
            [cmdBuf addCompletedHandler:^(id<MTLCommandBuffer> completedCmd) {
                (void)pins.get();
                (void)repackPin.get();
                if (!relayCopy) {
                    return;
                }
                const bool failed = (completedCmd.status == MTLCommandBufferStatusError);
                relayCopy->OnHandlerCompleted(uploadValue, failed);
            }];

            if (uploadRelay) {
                uploadRelay->RegisterCommitted(uploadValue);
            }
            [cmdBuf commit];

            lastUploadUsedCopyQueue = useCopyQueue;
            lastUploadEventValue    = uploadValue;
            if (useCopyQueue) {
                uint64_t prevCopy = lastCopyQueueUploadValue.load(std::memory_order_acquire);
                while (prevCopy < uploadValue &&
                       !lastCopyQueueUploadValue.compare_exchange_weak(prevCopy, uploadValue, std::memory_order_acq_rel,
                                                                       std::memory_order_acquire)) {
                }
            }
            return FrameOperationComplete{};
        }
    }

    void MetalRenderBackend::OnWaitIdle() noexcept
    {
        // Drain GPU queues (without touching uploadSubmitMutex), then wait for all async upload handlers.
        if (Queue *transfer = metalDevice.GetQueue(QueueType::TRANSFER)) {
            std::lock_guard clock(GetCopyQueueMutex());
            transfer->WaitIdle();
        }
        if (Queue *graphics = metalDevice.GetQueue(QueueType::GRAPHICS)) {
            std::lock_guard glock(GetGraphicsQueueMutex());
            graphics->WaitIdle();
        }
        if (Queue *compute = metalDevice.GetQueue(QueueType::COMPUTE)) {
            compute->WaitIdle();
        }
        if (uploadRelay) {
            uploadRelay->WaitPendingHandlers();
        }
    }

} // namespace sky::aurora
