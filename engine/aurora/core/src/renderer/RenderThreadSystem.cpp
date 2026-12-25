#include "RenderThreadSystem.h"

#include <algorithm>
#include <thread>

namespace sky::aurora {

    void CoordinatorWakeup::Wake(CoordinatorWakeBit bit) noexcept
    {
        WakeMask(WakeBitValue(bit));
    }

    void CoordinatorWakeup::WakeMask(uint32_t bits) noexcept
    {
        if (bits == 0u) {
            return;
        }
        {
            std::lock_guard lock(mutex);
            pendingBits |= bits;
        }
        wakeCount.fetch_add(1u, std::memory_order_relaxed);
        cv.notify_one();
    }

    uint32_t CoordinatorWakeup::ConsumePending() noexcept
    {
        std::lock_guard lock(mutex);
        const uint32_t  bits = pendingBits;
        pendingBits          = 0u;
        return bits;
    }

    uint32_t CoordinatorWakeup::Wait() noexcept
    {
        std::unique_lock lock(mutex);
        cv.wait(lock, [this] { return pendingBits != 0u; });
        const uint32_t bits = pendingBits;
        pendingBits         = 0u;
        return bits;
    }

    uint32_t CoordinatorWakeup::WaitFor(std::chrono::milliseconds timeout) noexcept
    {
        std::unique_lock lock(mutex);
        cv.wait_for(lock, timeout, [this] { return pendingBits != 0u; });
        const uint32_t bits = pendingBits;
        pendingBits         = 0u;
        return bits;
    }

    uint64_t CoordinatorWakeup::WakeCount() const noexcept
    {
        return wakeCount.load(std::memory_order_relaxed);
    }

    AsyncCompletionQueue::AsyncCompletionQueue(CoordinatorWakeup &wakeup, size_t maxEntries)
        : wakeup(wakeup), maxEntries(std::max<size_t>(1u, maxEntries))
    {
    }

    bool AsyncCompletionQueue::Push(std::function<void()> callback, bool allowOverflow)
    {
        if (!callback) {
            return false;
        }
        {
            std::lock_guard lock(mutex);
            if (closed || (!allowOverflow && queue.size() >= maxEntries)) {
                return false;
            }
            queue.push_back(std::move(callback));
        }
        wakeup.Wake(CoordinatorWakeBit::ASYNC_JOB_DONE);
        return true;
    }

    size_t AsyncCompletionQueue::Drain(size_t maxItems)
    {
        std::deque<std::function<void()>> batch;
        {
            std::lock_guard lock(mutex);
            if (maxItems >= queue.size()) {
                batch.swap(queue);
            } else {
                while (batch.size() < maxItems && !queue.empty()) {
                    batch.push_back(std::move(queue.front()));
                    queue.pop_front();
                }
            }
        }
        for (auto &fn : batch) {
            if (fn) {
                fn();
            }
        }
        return batch.size();
    }

    size_t AsyncCompletionQueue::PendingCount() const noexcept
    {
        std::lock_guard lock(mutex);
        return queue.size();
    }

    void AsyncCompletionQueue::Close() noexcept
    {
        {
            std::lock_guard lock(mutex);
            closed = true;
            queue.clear();
        }
        wakeup.Wake(CoordinatorWakeBit::SHUTDOWN);
    }

    bool AsyncCompletionQueue::IsClosed() const noexcept
    {
        std::lock_guard lock(mutex);
        return closed;
    }

    namespace {
        uint32_t ResolveFrameWorkers(uint32_t requested) noexcept
        {
            if (requested > 0u) {
                return std::clamp<uint32_t>(requested, 1u, 16u);
            }
            const uint32_t cores = std::max<uint32_t>(1u, std::thread::hardware_concurrency());
            const uint32_t avail = cores > 2u ? cores - 2u : 1u;
            return std::clamp<uint32_t>(avail, 1u, 6u);
        }

        uint32_t ResolveBackgroundWorkers(uint32_t requested) noexcept
        {
            if (requested > 0u) {
                return std::clamp<uint32_t>(requested, 1u, 8u);
            }
            const uint32_t cores = std::max<uint32_t>(1u, std::thread::hardware_concurrency());
            return std::clamp<uint32_t>(cores / 2u, 1u, 4u);
        }

        struct BackgroundJobPayload {
            RenderThreadSystem                           *owner = nullptr;
            std::function<void(BackgroundWorkerContext &)> work;
            std::function<void()>                         onComplete;
            std::atomic<uint32_t>                        *inFlight = nullptr;
        };
    } // namespace

    RenderThreadSystem::RenderThreadSystem(uint32_t frameWorkers, uint32_t backgroundWorkers, size_t arenaInitialBytes, size_t maxCompletions)
        : asyncCompletions(wakeup, maxCompletions)
    {
        framePool = std::make_unique<ThreadPool>(frameWorkers, [arenaInitialBytes](uint32_t) -> ThreadContext * {
            return new FrameWorkerContext(arenaInitialBytes);
        });
        backgroundPool = std::make_unique<ThreadPool>(backgroundWorkers, [](uint32_t) -> ThreadContext * {
            return new BackgroundWorkerContext();
        });
    }

    std::variant<RendererError, std::unique_ptr<RenderThreadSystem>> RenderThreadSystem::Create(const RenderThreadSystemInit &init)
    {
        if (init.maxAsyncCompletions == 0u || init.prepareArenaInitialBytes == 0u) {
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "RenderThreadSystem capacities must be nonzero"};
        }
        const uint32_t frameCount = ResolveFrameWorkers(init.frameWorkers);
        const uint32_t bgCount    = ResolveBackgroundWorkers(init.backgroundWorkers);
        return std::unique_ptr<RenderThreadSystem>(new RenderThreadSystem(frameCount, bgCount, init.prepareArenaInitialBytes, init.maxAsyncCompletions));
    }

    RenderThreadSystem::~RenderThreadSystem()
    {
        Shutdown();
    }

    ThreadPool &RenderThreadSystem::FramePool() noexcept
    {
        return *framePool;
    }

    ThreadPool &RenderThreadSystem::BackgroundPool() noexcept
    {
        return *backgroundPool;
    }

    CoordinatorWakeup &RenderThreadSystem::Wakeup() noexcept
    {
        return wakeup;
    }

    AsyncCompletionQueue &RenderThreadSystem::AsyncCompletions() noexcept
    {
        return asyncCompletions;
    }

    uint32_t RenderThreadSystem::FrameWorkerCount() const noexcept
    {
        return framePool ? framePool->GetThreadCount() : 0u;
    }

    uint32_t RenderThreadSystem::BackgroundWorkerCount() const noexcept
    {
        return backgroundPool ? backgroundPool->GetThreadCount() : 0u;
    }

    uint32_t RenderThreadSystem::InFlightBackgroundJobs() const noexcept
    {
        return inFlightBackgroundJobs.load(std::memory_order_acquire);
    }

    FrameWorkerContext *RenderThreadSystem::GetFrameWorkerContext(uint32_t index) const noexcept
    {
        if (!framePool || index >= framePool->GetThreadCount()) {
            return nullptr;
        }
        return static_cast<FrameWorkerContext *>(framePool->GetContext(index));
    }

    BackgroundWorkerContext *RenderThreadSystem::GetBackgroundWorkerContext(uint32_t index) const noexcept
    {
        if (!backgroundPool || index >= backgroundPool->GetThreadCount()) {
            return nullptr;
        }
        return static_cast<BackgroundWorkerContext *>(backgroundPool->GetContext(index));
    }

    void RenderThreadSystem::ResetPrepareArena(uint32_t parity) noexcept
    {
        if (!framePool) {
            return;
        }
        const uint32_t count = framePool->GetThreadCount();
        for (uint32_t i = 0; i < count; ++i) {
            if (auto *ctx = GetFrameWorkerContext(i)) {
                ctx->PrepareArena(parity).Reset();
            }
        }
    }

    bool RenderThreadSystem::SubmitBackgroundJob(std::function<void(BackgroundWorkerContext &)> work, std::function<void()> onCoordinatorComplete)
    {
        if (!work || !backgroundPool) {
            return false;
        }
        std::lock_guard lock(submitMutex);
        if (shuttingDown.load(std::memory_order_acquire)) {
            return false;
        }
        auto *payload       = new BackgroundJobPayload();
        payload->owner      = this;
        payload->work       = std::move(work);
        payload->onComplete = std::move(onCoordinatorComplete);
        payload->inFlight   = &inFlightBackgroundJobs;
        inFlightBackgroundJobs.fetch_add(1u, std::memory_order_acq_rel);

        // Capture only raw pointer (8 bytes) so TaskFunc's 40-byte inline storage always suffices.
        backgroundPool->Schedule([payload](ThreadContext &ctx) {
            auto &bgCtx = static_cast<BackgroundWorkerContext &>(ctx);
            payload->work(bgCtx);
            if (payload->onComplete && !payload->owner->shuttingDown.load(std::memory_order_acquire)) {
                (void)payload->owner->asyncCompletions.Push(std::move(payload->onComplete), true);
            }
            payload->inFlight->fetch_sub(1u, std::memory_order_acq_rel);
            delete payload;
        });
        return true;
    }

    void RenderThreadSystem::Shutdown() noexcept
    {
        {
            std::lock_guard lock(submitMutex);
            if (shuttingDown.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
        }
        if (backgroundPool) {
            backgroundPool->WaitIdle();
        }
        if (framePool) {
            framePool->WaitIdle();
        }
        asyncCompletions.Close();
    }

} // namespace sky::aurora
