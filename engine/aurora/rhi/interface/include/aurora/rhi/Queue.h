//
// Aurora RHI Queue.
//

#pragma once

#include <aurora/rhi/Core.h>
#include <aurora/rhi/SubmissionResult.h>
#include <memory>
#include <vector>

namespace sky::aurora {

    struct SubmitInfo;
    class Buffer;
    class Device;
    class Image;

    class Queue {
    public:
        explicit Queue(Device &dev);
        virtual ~Queue();

        Device *GetDevice() const noexcept
        {
            return &ownerDevice;
        }

        virtual void Submit(const SubmitInfo &info) = 0;
        // REJECTED guarantees no enqueue; INDETERMINATE retains all referenced resources until safe teardown/completion.
        // Caller serializes queue access and supplies executable buffers, valid synchronization and live resources.
        virtual QueueSubmitResult TrySubmit(const SubmitInfo &) noexcept
        {
            return {QueueSubmitStatus::REJECTED, {GpuErrorCode::UNSUPPORTED}};
        }
        virtual void      WaitIdle()      = 0;
        virtual QueueType GetType() const = 0;

        // Returns 1-based TransferTaskHandle on success, or 0 on failure.
        virtual TransferTaskHandle UploadBuffer(Buffer *buffer, const std::vector<BufferUploadRequest> &requests);
        virtual TransferTaskHandle UploadImage(Image *image, const std::vector<ImageUploadRequest> &requests);

        virtual void Wait(TransferTaskHandle handle);
        virtual bool HasComplete(TransferTaskHandle handle) const;

    protected:
        // Derived queues call this before destroying native queue handles.
        void ReleasePendingUploads();

    private:
        struct UploadState;

        Device                      &ownerDevice;
        std::unique_ptr<UploadState> uploadState;
    };

} // namespace sky::aurora
