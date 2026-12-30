//
// Created on 2026/04/07.
//

#pragma once

#include <aurora/rhi/Core.h>
#include <aurora/rhi/SubmissionResult.h>

namespace sky::aurora {

    class Device;

    class CommandBuffer {
    public:
        // Unknown owners cannot enter backend-specific native paths.
        virtual const Device *GetDevice() const noexcept
        {
            return nullptr;
        }

        CommandBuffer()          = default;
        virtual ~CommandBuffer() = default;

        virtual void Begin() = 0;
        virtual void End()   = 0;
    };
    using CommandBufferPtr = CommandBuffer *;

    class CommandPool {
    public:
        CommandPool()          = default;
        virtual ~CommandPool() = default;

        virtual bool               Init() = 0;
        virtual GpuOperationResult TryReset() noexcept
        {
            return {{GpuErrorCode::UNSUPPORTED}};
        }
        virtual CommandBuffer *Allocate() = 0;
    };

} // namespace sky::aurora
