//
// Aurora RHI Queue.
//

#pragma once

#include <aurora/rhi/Core.h>
#include <aurora/rhi/SubmissionResult.h>

namespace sky::aurora {

    struct SubmitInfo;
    class Device;

    class Queue {
    public:
        explicit Queue(Device &dev);
        virtual ~Queue();

        Device *GetDevice() const noexcept
        {
            return &ownerDevice;
        }

        virtual void Submit(const SubmitInfo &info) = 0;
        // REJECTED guarantees no GPU enqueue.
        // Caller serializes queue access and supplies executable buffers, valid synchronization and live resources.
        virtual QueueSubmitResult TrySubmit(const SubmitInfo &) noexcept
        {
            return {QueueSubmitStatus::REJECTED, {GpuErrorCode::UNSUPPORTED}};
        }
        virtual void      WaitIdle()      = 0;
        virtual QueueType GetType() const = 0;

    private:
        Device &ownerDevice;
    };

} // namespace sky::aurora
