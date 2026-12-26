#pragma once

#include <aurora/backend/RenderWorkerContext.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <common/FrameContext.h>
#include <core/async/ThreadPool.h>
#include <core/memory/Memory.h>
#include <core/memory/ScratchArena.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace sky::aurora {
    constexpr uint32_t kMinDrawsPerParallelChunk = 32;

    inline uint32_t AdaptiveDrawChunkSize(uint32_t drawCount, uint32_t workerCount, uint32_t maxChunks) noexcept
    {
        if (maxChunks <= 1 || workerCount <= 1 || drawCount <= kMinDrawsPerParallelChunk) {
            return drawCount;
        }
        const uint32_t targetChunks = std::min<uint32_t>(maxChunks, std::max<uint32_t>(2u, workerCount * 2));
        return std::max<uint32_t>(kMinDrawsPerParallelChunk, (drawCount + targetChunks - 1) / targetChunks);
    }

    template <class PoolT, class CmdT>
    struct ParallelLaneSlot {
        std::unique_ptr<PoolT> pool;
        std::vector<CmdT>      commands;
        uint64_t               sessionId = 0;
        uint32_t               issued    = 0;
    };

    // Per-worker or coordinator recording lane indexed lock-free by workerIndex and slotIndex.
    template <class PoolT, class CmdT>
    struct ParallelLane {
        std::vector<ParallelLaneSlot<PoolT, CmdT>> perSlot;
    };

    template <class PlanT, class FragmentT, class ProfileT>
    struct FrameEncodingBatch {
        EncodingTicket                         ticket;
        std::shared_ptr<PlanT>                 plan;
        std::shared_ptr<ProfileT>              profile;
        std::vector<FragmentT>                 fragments;
        std::vector<std::optional<FrameError>> errors;
        std::function<void()>                  onComplete;
        std::atomic_uint32_t                   nextItem{0};
        std::atomic_uint32_t                   nextWorker{0};
        std::atomic_uint32_t                   remainingWorkers{0};
        std::atomic_bool                       done{true};
        std::atomic_bool                       cancelled{false};
        uint32_t                               itemCount      = 0;
        uint32_t                               workerCount    = 0;
        uint64_t                               poolGeneration = 0;
    };

    // Dispatches parallel encoding onto a verified RenderWorkerPool with lock-free workerIndex access.
    template <class BatchT, class EncodeFn>
    std::optional<FrameError> DispatchParallelBatch(const RenderWorkerPool        &workerPool,
                                                    uint32_t                       maxRecordings,
                                                    const std::shared_ptr<BatchT> &batch,
                                                    size_t                         count,
                                                    std::function<void()>          onComplete,
                                                    const char                    *budgetError,
                                                    const char                    *rejectError,
                                                    EncodeFn                     &&encodeTask)
    {
        if (!batch) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, rejectError};
        }
        if (count > maxRecordings) {
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, budgetError};
        }
        const uint32_t poolWorkers = workerPool.GetWorkerCount();
        if (poolWorkers == 0u) {
            return FrameError{FrameErrorCode::ENCODE_FAILED, rejectError};
        }
        batch->fragments.resize(count);
        batch->errors.resize(count);
        batch->onComplete     = std::move(onComplete);
        batch->itemCount      = static_cast<uint32_t>(count);
        batch->workerCount    = poolWorkers;
        batch->poolGeneration = workerPool.GetGeneration();
        batch->nextItem.store(0u, std::memory_order_relaxed);
        batch->nextWorker.store(0u, std::memory_order_relaxed);
        batch->cancelled.store(false, std::memory_order_relaxed);
        if (count == 0u) {
            batch->done.store(true, std::memory_order_release);
            return {};
        }

        const uint32_t workerJobs = std::min<uint32_t>(batch->itemCount, poolWorkers);
        batch->remainingWorkers.store(workerJobs, std::memory_order_relaxed);
        batch->done.store(false, std::memory_order_release);

        using Fn = std::decay_t<EncodeFn>;
        struct Runner {
            std::shared_ptr<BatchT> batch;
            Fn                      fn;
        };
        auto runner = std::make_shared<Runner>(Runner{batch, std::forward<EncodeFn>(encodeTask)});

        SmallVector<ThreadTask, 16> jobs;
        jobs.reserve(workerJobs);
        for (uint32_t w = 0; w < workerJobs; ++w) {
            jobs.push_back(ThreadTask([runner](ThreadContext &rawCtx) {
                SKY_MEM_TAG_SCOPE(MemoryTag::AuroraRHI);
                // RenderWorkerPool::Wrap verified every worker context is a stamped RenderWorkerContext.
                const auto &workerCtx = static_cast<const RenderWorkerContext &>(rawCtx);
                auto       &batchRef  = *runner->batch;
                for (;;) {
                    if (batchRef.cancelled.load(std::memory_order_acquire)) {
                        break;
                    }
                    const uint32_t item = batchRef.nextItem.fetch_add(1u, std::memory_order_relaxed);
                    if (item >= batchRef.itemCount) {
                        break;
                    }
                    auto fragmentScratch = AcquireScratch();
                    if (!runner->fn(batchRef, item, workerCtx) && !batchRef.errors[item]) {
                        batchRef.errors[item] = FrameError{FrameErrorCode::ENCODE_FAILED};
                    }
                }
                if (batchRef.remainingWorkers.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
                    // Invoke notify before setting done so cancel/teardown waits drain any active callback.
                    auto notify = std::move(batchRef.onComplete);
                    if (notify) {
                        notify();
                    }
                    batchRef.done.store(true, std::memory_order_release);
                }
            }));
        }
        workerPool.Get().ScheduleBatch({jobs.begin(), jobs.size()});
        return {};
    }

    template <class BatchT>
    void DrainParallelBatch(const std::shared_ptr<BatchT> &batch) noexcept
    {
        if (!batch) {
            return;
        }
        while (!batch->done.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    }

    template <class BatchT, class FinishFn, class PublishFn, class CancelFn>
    bool PollParallelBatch(std::shared_ptr<BatchT> &session,
                           const EncodingTicket    &ticket,
                           FinishFn               &&finish,
                           PublishFn              &&publish,
                           CancelFn               &&publishCancelled)
    {
        if (!session || session->ticket != ticket) {
            return false;
        }
        if (!session->done.load(std::memory_order_acquire)) {
            return true;
        }
        auto completedSession = std::move(session);
        if (auto *error = FindEncodingFailure(completedSession->errors)) {
            auto failedError = std::move(*error);
            // Release plan/profile synchronously on coordinator so borrowers drop before returning.
            completedSession->plan.reset();
            completedSession->profile.reset();
            publish(ticket, std::move(failedError));
        } else if (completedSession->cancelled.load(std::memory_order_acquire)) {
            completedSession->plan.reset();
            completedSession->profile.reset();
            publishCancelled(ticket);
        } else {
            auto result = finish(*completedSession);
            completedSession->plan.reset();
            completedSession->profile.reset();
            publish(ticket, std::move(result));
        }
        return false;
    }

} // namespace sky::aurora
