#pragma once

#include <aurora/rhi/Semaphore.h>
#include <common/RhiRenderBackendBase.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <variant>

namespace sky::aurora {

    class MetalDevice;

    // Thread-safe device-scope Metal IRenderBackend owning upload routing, bindless retirement, and MetalFrameContext factory.
    class MetalRenderBackend final : public RhiRenderBackendBase {
    public:
        explicit MetalRenderBackend(MetalDevice &device);
        ~MetalRenderBackend() override;

        MetalRenderBackend(const MetalRenderBackend &)            = delete;
        MetalRenderBackend &operator=(const MetalRenderBackend &) = delete;

        FrameOperationResult UnregisterBindless(BindlessHandle handle) noexcept override;

        Semaphore *GetUploadSemaphore() const noexcept
        {
            return uploadSemaphore.Get();
        }
        uint64_t GetPendingCopyQueueUploadValue() const noexcept;
        bool     IsBindlessEnabled() const noexcept
        {
            return bindlessEnabled;
        }
        bool IsResidencySetEnabled() const noexcept
        {
            return residencySetEnabled;
        }

    protected:
        bool InitBackend(const RenderBackendInit &init) override;
        std::variant<FrameError, std::unique_ptr<IFrameContext>>
        CreateNativeFrameContext(const FrameContextInit &init, TimelineId timelineId) noexcept override;
        FrameOperationResult SubmitNativeUploads(std::span<const ResolvedUploadCommand> commands,
                                                 const UploadRoutingDecision           &routing,
                                                 uint64_t                               uploadValue) noexcept override;
        void                 OnWaitIdle() noexcept override;

    private:
        struct UploadRelay;

        MetalDevice                 &metalDevice;
        std::shared_ptr<UploadRelay> uploadRelay;
        std::shared_ptr<uint8_t>     bindlessRetireAlive;
        SemaphorePtr                 uploadSemaphore;
        bool                         bindlessEnabled         = false;
        bool                         residencySetEnabled     = false;
        bool                         lastUploadUsedCopyQueue = false;
        uint64_t                     lastUploadEventValue    = 0u;
        std::atomic_uint64_t         lastCopyQueueUploadValue{0u};
    };

} // namespace sky::aurora
