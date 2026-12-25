#include <common/FrameContext.h>
#include <common/BackendValidationUtils.h>
#include <common/FrameTransientPool.h>

#include <aurora/rhi/Fence.h>
#include <aurora/rhi/Queue.h>

namespace sky::aurora {

    namespace {
        FrameError MakeError(FrameErrorCode code, GpuError cause = {}) noexcept
        {
            return {code, {}, cause};
        }

        class RingDirectFrameContext final : public DirectFrameContext {
        public:
            RingDirectFrameContext(Queue *queue, std::vector<FencePtr> fences, std::function<void(uint32_t)> onBeginSlot)
                : queue(queue), fences(std::move(fences)), onBeginSlot(std::move(onBeginSlot))
            {
            }
            ~RingDirectFrameContext() override
            {
                if (queue)
                    queue->WaitIdle();
            }
            DirectFrameBeginResult TryBeginFrame() noexcept override
            {
                auto *fence = GetFrameFence();
                if (!fence || recording)
                    return MakeError(FrameErrorCode::INVALID_STATE);
                const auto queried = fence->Query();
                if (queried.status == FenceStatus::PENDING)
                    return FrameBusy{};
                if (queried.status != FenceStatus::SIGNALED) {
                    terminal = true;
                    return MakeError(queried.error.code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                                     queried.error);
                }
                const auto reset = fence->TryReset();
                if (!reset.Succeeded()) {
                    terminal = true;
                    return MakeError(reset.error.code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::INVALID_STATE,
                                     reset.error);
                }
                if (onBeginSlot)
                    onBeginSlot(slot);
                recording = true;
                return FrameOperationComplete{};
            }
            FrameOperationResult EndFrame() noexcept override
            {
                if (terminal || !recording || fences.empty())
                    return MakeError(FrameErrorCode::INVALID_STATE);
                recording = false;
                slot      = (slot + 1) % static_cast<uint32_t>(fences.size());
                return FrameOperationComplete{};
            }
            Fence *GetFrameFence() const noexcept override
            {
                if (terminal || fences.empty())
                    return nullptr;
                return fences[slot].Get();
            }

        private:
            Queue                        *queue = nullptr;
            std::vector<FencePtr>         fences;
            std::function<void(uint32_t)> onBeginSlot;
            uint32_t                      slot      = 0;
            bool                          recording = false;
            bool                          terminal  = false;
        };
    } // namespace

    DirectFrameContext *CreateRingDirectFrameContext(Device                           *device,
                                                     const DirectFrameContextInitInfo &info,
                                                     std::function<void(uint32_t)>     onBeginSlot) noexcept
    {
        if (!device || !info.inflightNum)
            return nullptr;
        Queue *queue = device->GetQueue(QueueType::GRAPHICS);
        if (!queue)
            return nullptr;
        std::vector<FencePtr> fences;
        fences.reserve(info.inflightNum);
        for (uint32_t i = 0; i < info.inflightNum; ++i) {
            auto fence = device->CreateFence({true});
            if (!fence)
                return nullptr;
            fences.push_back(std::move(fence));
        }
        return new RingDirectFrameContext(queue, std::move(fences), std::move(onBeginSlot));
    }

    void PopulateCommonFrameGraphTelemetry(const FrozenFrameGraph        &graph,
                                           std::span<const uint32_t>      livePasses,
                                           const FrameResourceBindings   &bindings,
                                           const FrameTransientPoolStats &poolStats,
                                           FrameGraphTelemetry           &out) noexcept
    {
        const auto &passes = graph.GetData().passes;
        out.totalPasses    = static_cast<uint32_t>(passes.size());
        out.livePasses     = static_cast<uint32_t>(livePasses.size());
        out.culledPasses   = out.totalPasses >= out.livePasses ? out.totalPasses - out.livePasses : 0u;
        for (const auto index : livePasses) {
            if (index >= passes.size())
                continue;
            const auto &pass = passes[index];
            if (const auto *raster = std::get_if<FrameRasterPass>(&pass)) {
                ++out.rasterPasses;
                out.drawCalls += static_cast<uint32_t>(raster->draws.size());
            } else if (std::holds_alternative<FrameComputePass>(pass)) {
                ++out.computePasses;
                ++out.computeDispatches;
            } else if (std::holds_alternative<BufferCopyPass>(pass) || std::holds_alternative<BufferImageCopyPass>(pass)) {
                ++out.copyPasses;
            } else if (std::holds_alternative<ClearImagePass>(pass)) {
                ++out.clearPasses;
            } else if (std::holds_alternative<FrameCustomPass>(pass)) {
                ++out.customPasses;
            }
        }
        out.aliasingMode           = bindings.aliasingMode;
        out.transientLogicalBytes  = bindings.transientLogicalBytes;
        out.transientPhysicalBytes = bindings.transientPhysicalBytes;
        out.transientHeapBlocks    = bindings.transientHeapBlocks;
        out.transientObjectAliases = bindings.transientObjectAliases;
        out.transientHeapAliases   = bindings.transientHeapAliases;
        out.transientEvictions     = poolStats.evictions;
    }

    FrameError *FindEncodingFailure(std::span<std::optional<FrameError>> errors) noexcept
    {
        FrameError *first = nullptr;
        // A later device loss must close the backend even when an earlier task failed recoverably.
        for (auto &error : errors) {
            if (!error)
                continue;
            if (IsDeviceLostError(*error))
                return &*error;
            if (!first)
                first = &*error;
        }
        return first;
    }

    std::optional<uint64_t> FrameRangeOffset(uint64_t cursor, uint64_t capacity, uint64_t size, uint64_t alignment) noexcept
    {
        if (!size || !alignment || (alignment & (alignment - 1)) || cursor > capacity)
            return {};
        const auto padding = (alignment - (cursor & (alignment - 1))) & (alignment - 1);
        if (padding > capacity - cursor || size > capacity - cursor - padding)
            return {};
        return cursor + padding;
    }

} // namespace sky::aurora
