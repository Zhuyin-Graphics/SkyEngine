//
// Created on 2026/12/26.
//

#pragma once

#include <aurora/backend/BackendTypes.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <variant>
#include <vector>

namespace sky::aurora {

    class FrozenFrameGraph;
    class RenderWorkerPool;

    // Single-owner, lock-free frame execution stream created in an immediately active state.
    class IFrameContext {
    public:
        virtual ~IFrameContext() = default;

        // Per-slot lifecycle and upload allocation.
        virtual BeginBackendSlotResult                       BeginSlot() noexcept = 0;
        virtual std::variant<FrameError, BackendUploadSlice> AllocateFrameUpload(BackendFrameSlot slot, uint64_t size, uint64_t alignment = 256) noexcept = 0;

        // Split compile / parallel encode / submit lifecycle.
        virtual FrameCompileResult   Compile(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph) noexcept = 0;
        virtual FrameDispatchResult  Dispatch(std::unique_ptr<BackendCompiledFrame> &compiled, const RenderWorkerPool *workerPool = nullptr) noexcept = 0;
        virtual FrameCollectResult   TryCollect(const EncodingTicket &ticket) noexcept                                      = 0;
        virtual FrameOperationResult Cancel(const EncodingTicket &ticket) noexcept                                          = 0;
        virtual FrameSubmitResult    Submit(std::unique_ptr<RecordedFrame>     &recorded,
                                            std::span<const SurfacePresentItem> presents  = {},
                                            std::span<const ReadbackRequest>    readbacks = {}) noexcept                    = 0;
        virtual FrameOperationResult Discard(BackendFrameSlot slot) noexcept                                                = 0;

        // Completion polling, readbacks, and per-context timeline queries.
        virtual size_t                         PollCompleted(std::span<FrameCompletion> destination) noexcept = 0;
        virtual std::vector<CompletedReadback> ConsumeReadbacks() noexcept                                    = 0;
        virtual TimelineId                     GetTimelineId() const noexcept                                 = 0;
        virtual uint64_t                       ExpectedValue(BackendFrameSlot slot) const noexcept            = 0;
        virtual uint64_t                       CompletedValue() const noexcept                                = 0;

        // Stream-owned persistent resource boundary state tracking.
        virtual FrameOperationResult                                 TrackBuffer(BufferHandle handle, CopyBufferState initial) noexcept  = 0;
        virtual FrameOperationResult                                 TrackImage(ImageHandle handle, ImageBoundaryState initial) noexcept = 0;
        virtual std::variant<FrameError, TrackedBufferStateSnapshot> GetBufferState(BufferHandle handle) const noexcept                  = 0;
        virtual std::variant<FrameError, TrackedImageStateSnapshot>  GetImageState(ImageHandle handle) const noexcept                    = 0;
        virtual FrameOperationResult                                 UntrackBuffer(BufferHandle handle) noexcept                         = 0;
        virtual FrameOperationResult                                 UntrackImage(ImageHandle handle) noexcept                           = 0;

        // Native wakeup, GPU profiling, and stream-scoped teardown sync.
        virtual void SetCompletionNotify(std::function<void()> callback) = 0;
        virtual bool SetGpuProfilingEnabled(bool enabled) noexcept       = 0;
        virtual bool IsGpuProfilingEnabled() const noexcept              = 0;
        virtual void WaitIdle() noexcept                                 = 0;
    };

} // namespace sky::aurora
