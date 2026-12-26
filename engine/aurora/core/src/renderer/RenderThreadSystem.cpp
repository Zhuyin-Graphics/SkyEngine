#include "RenderThreadSystem.h"

#include <algorithm>
#include <core/environment/Singleton.h>
#include <thread>
#include <vector>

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

        class RenderWorkerPoolGenerationCounter final : public Singleton<RenderWorkerPoolGenerationCounter> {
            friend class Singleton<RenderWorkerPoolGenerationCounter>;

        public:
            uint64_t Next() noexcept
            {
                return next.fetch_add(1u, std::memory_order_relaxed);
            }

        private:
            RenderWorkerPoolGenerationCounter() = default;
            std::atomic<uint64_t> next{1u};
        };
    } // namespace

    RenderThreadSystem::RenderThreadSystem(uint32_t frameWorkers, size_t arenaInitialBytes)
        : poolGeneration(RenderWorkerPoolGenerationCounter::Get()->Next())
    {
        std::vector<RenderWorkerContext *> workerContexts(frameWorkers, nullptr);
        framePool = std::make_unique<ThreadPool>(frameWorkers, [arenaInitialBytes, &workerContexts](uint32_t index) -> ThreadContext * {
            auto *ctx             = new FrameWorkerContext(arenaInitialBytes);
            workerContexts[index] = ctx;
            return ctx;
        });
        auto wrapped = RenderWorkerPool::Wrap(*framePool, poolGeneration, workerContexts);
        if (const auto *verified = std::get_if<RenderWorkerPool>(&wrapped)) {
            frameWorkerPool.emplace(*verified);
        }
    }

    std::variant<RendererError, std::unique_ptr<RenderThreadSystem>> RenderThreadSystem::Create(const RenderThreadSystemInit &init)
    {
        if (init.prepareArenaInitialBytes == 0u) {
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "RenderThreadSystem arena capacity must be nonzero"};
        }
        const uint32_t frameCount = ResolveFrameWorkers(init.frameWorkers);
        auto           system     = std::unique_ptr<RenderThreadSystem>(new RenderThreadSystem(frameCount, init.prepareArenaInitialBytes));
        if (!system->FrameWorkerPool()) {
            return RendererError{RendererErrorCode::INTERNAL_ERROR, "Failed to verify RenderWorkerPool for RenderThreadSystem"};
        }
        return system;
    }

    RenderThreadSystem::~RenderThreadSystem()
    {
        Shutdown();
    }

    ThreadPool &RenderThreadSystem::FramePool() noexcept
    {
        return *framePool;
    }

    const RenderWorkerPool *RenderThreadSystem::FrameWorkerPool() const noexcept
    {
        return frameWorkerPool ? &*frameWorkerPool : nullptr;
    }

    uint64_t RenderThreadSystem::PoolGeneration() const noexcept
    {
        return poolGeneration;
    }

    CoordinatorWakeup &RenderThreadSystem::Wakeup() noexcept
    {
        return wakeup;
    }

    uint32_t RenderThreadSystem::FrameWorkerCount() const noexcept
    {
        return framePool ? framePool->GetThreadCount() : 0u;
    }

    FrameWorkerContext *RenderThreadSystem::GetFrameWorkerContext(uint32_t index) const noexcept
    {
        if (!framePool || index >= framePool->GetThreadCount()) {
            return nullptr;
        }
        return static_cast<FrameWorkerContext *>(framePool->GetContext(index));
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

    void RenderThreadSystem::Shutdown() noexcept
    {
        if (shuttingDown.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        if (framePool) {
            framePool->WaitIdle();
        }
        frameWorkerPool.reset();
        wakeup.Wake(CoordinatorWakeBit::SHUTDOWN);
    }

} // namespace sky::aurora
