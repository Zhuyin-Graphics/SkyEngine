//
// Created on 2026/12/26.
//

#include <aurora/backend/RenderWorkerContext.h>

namespace sky::aurora {

    RenderWorkerPool::RenderWorkerPool(sky::ThreadPool *poolIn, uint32_t workerCountIn, uint64_t generationIn) noexcept
        : pool(poolIn), workerCount(workerCountIn), generation(generationIn)
    {
    }

    std::variant<FrameError, RenderWorkerPool>
    RenderWorkerPool::Wrap(sky::ThreadPool &pool, uint64_t generation, std::span<RenderWorkerContext *const> contexts) noexcept
    {
        if (generation == 0u) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "RenderWorkerPool generation must be nonzero"};
        }
        const uint32_t count = pool.GetThreadCount();
        if (count == 0u) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "RenderWorkerPool requires a ThreadPool with at least one worker"};
        }
        if (contexts.size() != count) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "RenderWorkerContext span size must match ThreadPool worker count"};
        }
        // Validate every context identity before mutating so failures leave caller contexts untouched.
        for (uint32_t i = 0; i < count; ++i) {
            const auto *ctx = contexts[i];
            if (ctx == nullptr) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "RenderWorkerContext entry must not be null"};
            }
            if (pool.GetContext(i) != static_cast<const sky::ThreadContext *>(ctx)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "ThreadPool context pointer does not match RenderWorkerContext"};
            }
            for (uint32_t j = 0; j < i; ++j) {
                if (contexts[j] == ctx) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Duplicate RenderWorkerContext pointer across workers"};
                }
            }
        }
        for (uint32_t i = 0; i < count; ++i) {
            contexts[i]->workerIndex    = i;
            contexts[i]->poolGeneration = generation;
        }
        return RenderWorkerPool(&pool, count, generation);
    }

    sky::ThreadPool &RenderWorkerPool::Get() const noexcept
    {
        return *pool;
    }

    uint32_t RenderWorkerPool::GetWorkerCount() const noexcept
    {
        return workerCount;
    }

    uint64_t RenderWorkerPool::GetGeneration() const noexcept
    {
        return generation;
    }

} // namespace sky::aurora
