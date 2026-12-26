//
// Created on 2026/12/26.
//

#pragma once

#include <aurora/rdg/FrameExecutionTypes.h>
#include <core/async/ThreadPool.h>

#include <cstdint>
#include <span>
#include <variant>

namespace sky::aurora {

    // Per-worker context stamped by RenderWorkerPool for lock-free ParallelLane indexing.
    struct RenderWorkerContext : sky::ThreadContext {
        uint32_t workerIndex    = 0;
        uint64_t poolGeneration = 0;

        void OnAttach(uint32_t threadIndex) override
        {
            workerIndex = threadIndex;
        }
    };

    // Verified non-owning view over a ThreadPool whose contexts are all RenderWorkerContext instances.
    class RenderWorkerPool {
    public:
        static std::variant<FrameError, RenderWorkerPool>
        Wrap(sky::ThreadPool &pool, uint64_t generation, std::span<RenderWorkerContext *const> contexts) noexcept;

        sky::ThreadPool &Get() const noexcept;
        uint32_t         GetWorkerCount() const noexcept;
        uint64_t         GetGeneration() const noexcept;

    private:
        RenderWorkerPool(sky::ThreadPool *pool, uint32_t workerCount, uint64_t generation) noexcept;

        sky::ThreadPool *pool        = nullptr;
        uint32_t         workerCount = 0;
        uint64_t         generation  = 0;
    };

} // namespace sky::aurora
