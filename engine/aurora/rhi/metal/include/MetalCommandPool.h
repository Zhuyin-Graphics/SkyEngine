//
// Created on 2026/04/07.
//

#pragma once

#include <aurora/rhi/CommandBuffer.h>
#include <cstdint>
#include <span>
#include <vector>

namespace sky::aurora {

    class MetalDevice;

    class MetalCommandBuffer : public CommandBuffer {
    public:
        MetalCommandBuffer(MetalDevice &device, void *queue);
        ~MetalCommandBuffer() override;
        const Device *GetDevice() const noexcept override;

        void Begin() override;
        void End() override;
        void ResetNativeHandle() noexcept;

        void *GetNativeHandle() const
        {
            return cmdBuffer;
        } // id<MTLCommandBuffer>

        GpuError GetRecordingError() const noexcept
        {
            return recordingError;
        }
        void RecordError(GpuError error) noexcept;

        // Backend-only: encoders call these on construction/destruction so the
        // command buffer can apply step alias fences.
        enum class ActiveEncoderKind { None, Render, Compute, Blit };
        void NotifyEncoderBegin(ActiveEncoderKind kind, void *encoder);
        void NotifyEncoderWillEnd();
        void NotifyEncoderEnd();
        void PrepareAliasFences(uint32_t count);
        void SetStepAliasFences(std::span<const uint32_t> waitFences, uint32_t signalFence) noexcept;
        void ClearStepAliasFences() noexcept;

    private:
        MetalDevice             &device;
        void                    *queue         = nullptr; // id<MTLCommandQueue>, not owned
        void                    *cmdBuffer     = nullptr; // id<MTLCommandBuffer>
        void                 *activeEncoder = nullptr; // typed Obj-C encoder (render/compute/blit)
        ActiveEncoderKind     activeKind    = ActiveEncoderKind::None;
        std::vector<void *>   aliasFences; // id<MTLFence>, reused across Begin()
        std::vector<uint8_t>  aliasFenceSignaled;
        std::vector<uint32_t> pendingWaitFences;
        uint32_t              pendingSignalFence = UINT32_MAX;
        GpuError              recordingError;
    };

    class MetalCommandPool : public CommandPool {
    public:
        MetalCommandPool(MetalDevice &device, void *queue);
        ~MetalCommandPool() override;

        bool               Init() override;
        GpuOperationResult TryReset() noexcept override;
        CommandBuffer     *Allocate() override;

    private:
        MetalDevice                      &device;
        void                             *queue = nullptr;
        std::vector<MetalCommandBuffer *> allocatedBuffers; // owned
        std::vector<MetalCommandBuffer *> freeList;         // reusable after Reset
    };

} // namespace sky::aurora
