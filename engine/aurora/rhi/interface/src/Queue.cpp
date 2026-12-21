//
// Aurora RHI Queue shared async upload implementation.
//

#include <aurora/rhi/Queue.h>

#include <aurora/rhi/Buffer.h>
#include <aurora/rhi/CommandBuffer.h>
#include <aurora/rhi/Device.h>
#include <aurora/rhi/Encoder.h>
#include <aurora/rhi/Fence.h>
#include <aurora/rhi/Image.h>
#include <aurora/rhi/SubmitInfo.h>
#include <core/logger/Logger.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <mutex>
#include <unordered_map>

static const char *TAG = "AuroraRHI";

namespace sky::aurora {

    struct Queue::UploadState {
        struct PendingUpload {
            FencePtr                     fence;
            BufferPtr                    staging;
            std::unique_ptr<CommandPool> pool;
        };

        std::mutex                                          mutex;
        TransferTaskHandle                                  nextHandle = 1;
        std::unordered_map<TransferTaskHandle, PendingUpload> pending;

        void ReclaimCompletedLocked()
        {
            for (auto it = pending.begin(); it != pending.end();) {
                if (it->second.fence == nullptr || it->second.fence->IsSignaled()) {
                    it = pending.erase(it);
                } else {
                    ++it;
                }
            }
        }

        TransferTaskHandle InsertLocked(PendingUpload upload)
        {
            ReclaimCompletedLocked();
            TransferTaskHandle handle = nextHandle;
            if (handle == 0) {
                handle = 1;
            }
            const TransferTaskHandle start = handle;
            while (pending.find(handle) != pending.end()) {
                ++handle;
                if (handle == 0) {
                    handle = 1;
                }
                if (handle == start) {
                    return 0;
                }
            }
            nextHandle = handle == std::numeric_limits<TransferTaskHandle>::max() ? 1 : handle + 1;
            pending.emplace(handle, std::move(upload));
            return handle;
        }
    };

    Queue::Queue(Device &dev) : ownerDevice(dev), uploadState(std::make_unique<UploadState>())
    {
    }

    Queue::~Queue()
    {
        ReleasePendingUploads();
    }

    void Queue::ReleasePendingUploads()
    {
        if (!uploadState) {
            return;
        }
        std::unordered_map<TransferTaskHandle, UploadState::PendingUpload> remaining;
        {
            std::lock_guard<std::mutex> lock(uploadState->mutex);
            remaining.swap(uploadState->pending);
        }
        for (auto &[handle, pending] : remaining) {
            (void)handle;
            if (pending.fence != nullptr) {
                pending.fence->Wait();
            }
            pending.pool.reset();
            pending.staging = nullptr;
            pending.fence   = nullptr;
        }
    }

    TransferTaskHandle Queue::UploadBuffer(Buffer *buffer, const std::vector<BufferUploadRequest> &requests)
    {
        if (buffer == nullptr || buffer->GetDevice() != &ownerDevice || requests.empty()) {
            return 0;
        }

        uint64_t total = 0;
        for (const auto &req : requests) {
            if (req.source == nullptr || req.size > std::numeric_limits<uint64_t>::max() - total) {
                return 0;
            }
            total += req.size;
        }
        if (total == 0) {
            return 0;
        }

        Buffer::Descriptor stagingDesc = {};
        stagingDesc.size               = total;
        stagingDesc.usage              = BufferUsageFlagBit::TRANSFER_SRC;
        stagingDesc.memory             = MemoryType::CPU_TO_GPU;
        BufferPtr staging(ownerDevice.CreateBuffer(stagingDesc));
        if (staging == nullptr) {
            LOG_E(TAG, "failed to create staging buffer for upload");
            return 0;
        }

        uint8_t *mapped = staging->Map();
        if (mapped == nullptr) {
            LOG_E(TAG, "failed to map staging buffer for upload");
            return 0;
        }
        uint64_t srcOffset = 0;
        for (const auto &req : requests) {
            if (req.size > 0) {
                req.source->ReadData(req.offset, req.size, mapped + srcOffset);
                srcOffset += req.size;
            }
        }
        staging->UnMap();

        std::unique_ptr<CommandPool> pool(ownerDevice.CreateCommandPool(GetType()));
        if (pool == nullptr) {
            LOG_E(TAG, "failed to create transfer command pool for upload");
            return 0;
        }

        auto *cb = pool->Allocate();
        if (cb == nullptr) {
            return 0;
        }
        cb->Begin();
        {
            auto blit = cb->CreateBlitEncoder();
            if (blit == nullptr) {
                cb->End();
                return 0;
            }
            uint64_t src = 0;
            for (const auto &req : requests) {
                if (req.size > 0) {
                    blit->CopyBuffer(staging.Get(), buffer, req.size, src, req.dstOffset);
                    src += req.size;
                }
            }
        }
        cb->End();

        Fence::Descriptor fenceDesc = {};
        fenceDesc.createSignaled    = false;
        FencePtr fence(ownerDevice.CreateFence(fenceDesc));
        if (fence == nullptr) {
            LOG_E(TAG, "failed to create fence for buffer upload");
            return 0;
        }

        SubmitInfo submit;
        submit.commandBuffers.push_back(cb);
        submit.fence = fence.Get();
        const auto submitResult = TrySubmit(submit);
        if (submitResult.status != QueueSubmitStatus::ACCEPTED) {
            LOG_E(TAG, "failed to submit buffer upload: %u (%lld)", static_cast<unsigned>(submitResult.error.code),
                  static_cast<long long>(submitResult.error.nativeCode));
            if (submitResult.status == QueueSubmitStatus::INDETERMINATE) {
                WaitIdle();
            }
            return 0;
        }

        UploadState::PendingUpload pending;
        pending.fence   = std::move(fence);
        pending.staging = std::move(staging);
        pending.pool    = std::move(pool);

        TransferTaskHandle handle = 0;
        {
            std::lock_guard<std::mutex> lock(uploadState->mutex);
            handle = uploadState->InsertLocked(std::move(pending));
        }
        if (handle == 0) {
            WaitIdle();
        }
        return handle;
    }

    TransferTaskHandle Queue::UploadImage(Image *image, const std::vector<ImageUploadRequest> &requests)
    {
        if (image == nullptr || image->GetDevice() != &ownerDevice || requests.empty()) {
            return 0;
        }

        uint64_t total    = 0;
        uint32_t maxLevel = 0;
        uint32_t maxLayer = 0;
        for (const auto &req : requests) {
            if (req.source == nullptr || req.size > std::numeric_limits<uint64_t>::max() - total) {
                return 0;
            }
            total += req.size;
            maxLevel = std::max(maxLevel, req.mipLevel);
            maxLayer = std::max(maxLayer, req.layer);
        }
        if (total == 0) {
            return 0;
        }

        Buffer::Descriptor stagingDesc = {};
        stagingDesc.size               = total;
        stagingDesc.usage              = BufferUsageFlagBit::TRANSFER_SRC;
        stagingDesc.memory             = MemoryType::CPU_TO_GPU;
        BufferPtr staging(ownerDevice.CreateBuffer(stagingDesc));
        if (staging == nullptr) {
            LOG_E(TAG, "failed to create staging buffer for image upload");
            return 0;
        }

        uint8_t *mapped = staging->Map();
        if (mapped == nullptr) {
            LOG_E(TAG, "failed to map staging buffer for image upload");
            return 0;
        }
        uint64_t dstOffset = 0;
        for (const auto &req : requests) {
            if (req.size > 0) {
                req.source->ReadData(req.offset, req.size, mapped + dstOffset);
                dstOffset += req.size;
            }
        }
        staging->UnMap();

        std::unique_ptr<CommandPool> pool(ownerDevice.CreateCommandPool(GetType()));
        if (pool == nullptr) {
            LOG_E(TAG, "failed to create transfer command pool for image upload");
            return 0;
        }
        auto *cb = pool->Allocate();
        if (cb == nullptr) {
            return 0;
        }

        cb->Begin();

        BarrierInfo barrier;
        barrier.srcStage = PipelineStageBit::TOP;
        barrier.dstStage = PipelineStageBit::TRANSFER;
        ImageBarrierInfo imageBarrier;
        imageBarrier.image              = image;
        imageBarrier.subRange.baseLevel = 0;
        imageBarrier.subRange.levels    = maxLevel + 1;
        imageBarrier.subRange.baseLayer = 0;
        imageBarrier.subRange.layers    = maxLayer + 1;
        imageBarrier.srcAccess          = AccessFlagBit::NONE;
        imageBarrier.dstAccess          = AccessFlagBit::COPY_DST;
        imageBarrier.oldLayout          = ImageLayout::UNDEFINED;
        imageBarrier.newLayout          = ImageLayout::TRANSFER_DST;
        barrier.imageBarriers.push_back(imageBarrier);
        cb->PipelineBarrier(barrier);

        {
            auto blit = cb->CreateBlitEncoder();
            if (blit == nullptr) {
                cb->End();
                return 0;
            }
            std::vector<BufferImageCopy> regions(requests.size());
            uint64_t                     bufferOffset = 0;
            for (size_t i = 0; i < requests.size(); ++i) {
                const auto &req           = requests[i];
                auto       &region        = regions[i];
                region.bufferOffset       = bufferOffset;
                region.bufferRowLength    = req.bufferRowLength;
                region.bufferImageHeight  = req.bufferImageHeight;
                region.subRange.level     = req.mipLevel;
                region.subRange.baseLayer = req.layer;
                region.subRange.layers    = 1;
                region.imageOffset        = req.imageOffset;
                region.imageExtent        = req.imageExtent;
                bufferOffset += req.size;
            }
            blit->CopyBufferToImage(staging.Get(), image, regions);
        }

        BarrierInfo postBarrier;
        postBarrier.srcStage = PipelineStageBit::TRANSFER;
        postBarrier.dstStage = PipelineStageBit::BOTTOM;
        ImageBarrierInfo postImageBarrier;
        postImageBarrier.image              = image;
        postImageBarrier.subRange.baseLevel = 0;
        postImageBarrier.subRange.levels    = maxLevel + 1;
        postImageBarrier.subRange.baseLayer = 0;
        postImageBarrier.subRange.layers    = maxLayer + 1;
        postImageBarrier.srcAccess          = AccessFlagBit::COPY_DST;
        postImageBarrier.dstAccess          = AccessFlagBit::NONE;
        postImageBarrier.oldLayout          = ImageLayout::TRANSFER_DST;
        postImageBarrier.newLayout          = ImageLayout::SHADER_READ_ONLY;
        postBarrier.imageBarriers.push_back(postImageBarrier);
        cb->PipelineBarrier(postBarrier);

        cb->End();

        Fence::Descriptor fenceDesc = {};
        fenceDesc.createSignaled    = false;
        FencePtr fence(ownerDevice.CreateFence(fenceDesc));
        if (fence == nullptr) {
            LOG_E(TAG, "failed to create fence for image upload");
            return 0;
        }

        SubmitInfo submit;
        submit.commandBuffers.push_back(cb);
        submit.fence = fence.Get();
        const auto submitResult = TrySubmit(submit);
        if (submitResult.status != QueueSubmitStatus::ACCEPTED) {
            LOG_E(TAG, "failed to submit image upload: %u (%lld)", static_cast<unsigned>(submitResult.error.code),
                  static_cast<long long>(submitResult.error.nativeCode));
            if (submitResult.status == QueueSubmitStatus::INDETERMINATE) {
                WaitIdle();
            }
            return 0;
        }

        UploadState::PendingUpload pending;
        pending.fence   = std::move(fence);
        pending.staging = std::move(staging);
        pending.pool    = std::move(pool);

        TransferTaskHandle handle = 0;
        {
            std::lock_guard<std::mutex> lock(uploadState->mutex);
            handle = uploadState->InsertLocked(std::move(pending));
        }
        if (handle == 0) {
            WaitIdle();
        }
        return handle;
    }

    void Queue::Wait(TransferTaskHandle handle)
    {
        if (!uploadState) {
            return;
        }
        UploadState::PendingUpload pending;
        bool                       found = false;
        {
            std::lock_guard<std::mutex> lock(uploadState->mutex);
            uploadState->ReclaimCompletedLocked();
            if (handle != 0) {
                const auto it = uploadState->pending.find(handle);
                if (it != uploadState->pending.end()) {
                    pending = std::move(it->second);
                    uploadState->pending.erase(it);
                    found = true;
                }
            }
        }
        if (found && pending.fence != nullptr) {
            pending.fence->Wait();
        }
    }

    bool Queue::HasComplete(TransferTaskHandle handle) const
    {
        if (!uploadState) {
            return true;
        }
        std::lock_guard<std::mutex> lock(uploadState->mutex);
        uploadState->ReclaimCompletedLocked();
        if (handle == 0) {
            return true;
        }
        return uploadState->pending.find(handle) == uploadState->pending.end();
    }

} // namespace sky::aurora
