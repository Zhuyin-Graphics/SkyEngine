#pragma once

#include <aurora/rhi/Semaphore.h>
#include <common/RhiRenderBackendBase.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

namespace sky::aurora {

    class MetalDevice;

    class MetalRenderBackend final : public RhiRenderBackendBase {
    public:
        explicit MetalRenderBackend(MetalDevice &device);
        ~MetalRenderBackend() override;

        MetalRenderBackend(const MetalRenderBackend &)            = delete;
        MetalRenderBackend &operator=(const MetalRenderBackend &) = delete;

    protected:
        bool                 InitBackend(const RenderBackendInit &init) override;
        BackendCompileResult CompileGraph(BackendFrameSlot                      slot,
                                          std::shared_ptr<const FrozenFrameGraph> graph,
                                          const ResolvedFrameGraphHandles      &resolved) override;
        FrameDispatchResult  DispatchBackendEncode(std::unique_ptr<BackendCompiledFrame> &compiled, ThreadPool *framePool) noexcept override;
        FrameOperationResult SubmitNativeUploadBatch(const ResolvedUploadBatch &batch, uint64_t uploadSerial) noexcept override;
        void                 OnBeforeQueueSubmit(SubmitInfo                           &submission,
                                                 std::span<const SurfacePresentItem>   presents,
                                                 std::span<SwapChain *const>           presentSwapChains,
                                                 std::span<const uint64_t>             presentSerials,
                                                 std::vector<CounterPtr<RefObject>>   &extraPins,
                                                 std::vector<uint8_t>                 &handledPresents) noexcept override;
        void                 OnWaitIdle() noexcept override;

    private:
        struct WakeupRelay;

        MetalDevice                 &metalDevice;
        std::shared_ptr<WakeupRelay> wakeupRelay;
        SemaphorePtr                 uploadSemaphore;
        std::mutex                   uploadMutex;
        std::atomic_uint64_t         lastSubmittedUpload{0};
        std::atomic_uint64_t         maxSubmittedUploadSerial{0};
    };

} // namespace sky::aurora
