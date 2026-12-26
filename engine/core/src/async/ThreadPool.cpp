//
// Created on 2026/03/29.
//

#include <core/async/ThreadPool.h>
#include <core/memory/ScratchArena.h>
#include <core/platform/Platform.h>

#include <algorithm>
#include <new>

namespace sky {

    static ThreadContext DEFAULT_CONTEXT;

    // ---- TaskNode ----

    TaskNode::TaskNode(ThreadPool &pool, ThreadTask &&func) : pool(pool), func(std::move(func))
    {
    }

    void TaskNode::DependsOn(const CounterPtr<TaskNode> &parent)
    {
        std::lock_guard<SpinLock> lock(parent->childLock);

        // A dependency may already have completed (e.g. an already-loaded asset).
        // Do not count it and do not register an edge for it: the node stays at
        // zero pending parents for that edge, and Submit() enqueues when no edge remains.
        if (parent->done) {
            return;
        }

        pendingParents.fetch_add(1, std::memory_order_relaxed);
        parent->children.push_back(this);
    }

    void TaskNode::DependsOn(std::span<const CounterPtr<TaskNode>> parents)
    {
        if (parents.empty()) {
            return;
        }
        pendingParents.fetch_add(1, std::memory_order_relaxed);
        for (const auto &parent : parents) {
            if (parent) {
                DependsOn(parent);
            }
        }
        // Release guard without enqueuing here; caller's Submit() enqueues when 0 remain.
        pendingParents.fetch_sub(1, std::memory_order_acq_rel);
    }

    void TaskNode::OnParentComplete()
    {
        if (pendingParents.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            TryEnqueue();
        }
    }

    void TaskNode::TryEnqueue()
    {
        {
            std::lock_guard<SpinLock> lock(childLock);
            if (enqueued) {
                return;
            }
            enqueued = true;
        }

        // Hold an explicit reference for the queued task; the node is released
        // when the task completes. The node is arena-backed, so the raw pointer
        // stays valid while this reference is outstanding.
        AddRef();

        TaskNode *self = this;
        pool.Schedule([self](ThreadContext &ctx) {
            self->func(ctx);

            ChildList childList;
            {
                std::lock_guard<SpinLock> lock(self->childLock);
                childList = std::move(self->children);
                if (self->promise != nullptr) {
                    self->promise->set_value();
                }
                self->done = true;
            }

            for (auto &child : childList) {
                child->OnParentComplete();
            }

            self->RemoveRef();
        });
    }

    std::future<void> TaskNode::GetFuture()
    {
        std::lock_guard<SpinLock> lock(childLock);
        if (promise == nullptr) {
            promise = std::make_unique<std::promise<void>>();
            if (done) {
                promise->set_value();
            }
        }
        return promise->get_future();
    }

    void TaskNode::AddRef() noexcept
    {
        counter.fetch_add(1, std::memory_order_relaxed);
    }

    void TaskNode::RemoveRef() noexcept
    {
        if (counter.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            ThreadPool &owner = pool;
            this->~TaskNode();
            owner.ReleaseNode(this);
        }
    }

    // ---- ThreadPool ----

    ThreadPool::ThreadPool(uint32_t threadCount) : ThreadPool(threadCount, nullptr)
    {
    }

    ThreadPool::ThreadPool(uint32_t threadCount, const ThreadContextFactory &factory) : threadCount(threadCount)
    {
        contexts.resize(threadCount, nullptr);
        localQueues.resize(threadCount, nullptr);

        for (uint32_t i = 0; i < threadCount; ++i) {
            localQueues[i] = new LockFreeQueue<ThreadTask>(LOCAL_QUEUE_CAPACITY);
            if (factory) {
                contexts[i] = factory(i);
            }
        }

        threads.reserve(threadCount);
        for (uint32_t i = 0; i < threadCount; ++i) {
            threads.emplace_back(&ThreadPool::WorkerLoop, this, i);
        }

        // wait until all workers have entered WorkerLoop and called OnAttach
        for (uint32_t i = 0; i < threadCount; ++i) {
            startupLatch.Wait();
        }
    }

    ThreadPool::~ThreadPool()
    {
        stopping.store(true, std::memory_order_release);
        wakeup.Signal(static_cast<int32_t>(threadCount));

        for (auto &t : threads) {
            if (t.joinable()) {
                t.join();
            }
        }

        for (auto *ctx : contexts) {
            if (ctx != nullptr) {
                ctx->OnDetach();
                delete ctx;
            }
        }

        for (auto *q : localQueues) {
            delete q;
        }
    }

    std::future<void> ThreadPool::Dispatch(ThreadTask &&task)
    {
        auto *state = dispatchPool.Allocate(std::move(task));
        if (state == nullptr) {
            return {};
        }
        auto future = state->promise.get_future();

        ThreadTask wrapped = [this, state](ThreadContext &ctx) {
            state->task(ctx);
            state->task = {};
            state->promise.set_value();
            dispatchPool.Free(state);
        };

        pendingTasks.fetch_add(1, std::memory_order_relaxed);
        EnqueueGlobalOrOverflow(std::move(wrapped));
        wakeup.Signal();
        return future;
    }

    TaskNodePtr ThreadPool::CreateTask(ThreadTask &&task)
    {
        return TaskNodePtr(AllocNode(std::move(task)));
    }

    void ThreadPool::Submit(const TaskNodePtr &node)
    {
        if (node->pendingParents.load(std::memory_order_acquire) == 0) {
            node->TryEnqueue();
        }
    }

    void ThreadPool::EnqueueTask(uint32_t target, ThreadTask &&task)
    {
        if (localQueues[target]->TryPush(std::move(task))) [[likely]] {
            return;
        }
        EnqueueGlobalOrOverflow(std::move(task));
    }

    void ThreadPool::EnqueueGlobalOrOverflow(ThreadTask &&task)
    {
        if (globalQueue.TryPush(std::move(task))) {
            return;
        }
        // Unbounded overflow prevents deadlock when workers enqueue into saturated bounded queues.
        std::lock_guard<SpinLock> lock(overflowLock);
        overflowQueue.emplace_back(std::move(task));
        overflowCount.fetch_add(1u, std::memory_order_release);
    }

    bool ThreadPool::TryPopOverflow(ThreadTask &task)
    {
        if (overflowCount.load(std::memory_order_acquire) == 0u) [[likely]] {
            return false;
        }
        std::lock_guard<SpinLock> lock(overflowLock);
        if (overflowQueue.empty()) {
            return false;
        }
        task = std::move(overflowQueue.front());
        overflowQueue.pop_front();
        overflowCount.fetch_sub(1u, std::memory_order_release);
        return true;
    }

    void ThreadPool::Schedule(ThreadTask &&task)
    {
        auto target = enqueueCursor.load(std::memory_order_relaxed);
        while (!enqueueCursor.compare_exchange_weak(target, (target + 1) % threadCount, std::memory_order_relaxed)) {
        }
        pendingTasks.fetch_add(1, std::memory_order_relaxed);
        EnqueueTask(target, std::move(task));
        wakeup.Signal();
    }

    void ThreadPool::ScheduleBatch(std::span<ThreadTask> tasks)
    {
        if (tasks.empty() || threadCount == 0) {
            return;
        }
        const auto count = static_cast<uint32_t>(tasks.size());
        pendingTasks.fetch_add(count, std::memory_order_relaxed);
        auto start = enqueueCursor.load(std::memory_order_relaxed);
        while (!enqueueCursor.compare_exchange_weak(start, (start + count) % threadCount, std::memory_order_relaxed)) {
        }
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t target = (start + i) % threadCount;
            EnqueueTask(target, std::move(tasks[i]));
        }
        wakeup.Signal(static_cast<int32_t>(std::min(count, threadCount)));
    }

    TaskNode *ThreadPool::AllocNode(ThreadTask &&task)
    {
        void *raw = nodePool.AllocateRaw();
        SKY_ASSERT(raw != nullptr);
        return new (raw) TaskNode(*this, std::move(task));
    }

    void ThreadPool::ReleaseNode(TaskNode *node)
    {
        nodePool.DeallocateRaw(node);
    }

    std::future<void> ThreadPool::Parallel(uint32_t taskCount, std::function<void(uint32_t taskIndex, uint32_t taskCount, ThreadContext &ctx)> &&task)
    {
        if (taskCount == 0u) {
            std::promise<void> readyPromise;
            readyPromise.set_value();
            return readyPromise.get_future();
        }

        auto *batch = parallelPool.Allocate(std::move(task), taskCount);
        if (batch == nullptr) {
            return {};
        }
        auto future = batch->promise.get_future();

        pendingTasks.fetch_add(taskCount, std::memory_order_relaxed);
        for (uint32_t i = 0; i < taskCount; ++i) {
            ThreadTask wrapped = [this, batch, i](ThreadContext &ctx) {
                batch->fn(i, batch->taskCount, ctx);
                if (batch->remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    batch->fn = {};
                    batch->promise.set_value();
                    parallelPool.Free(batch);
                }
            };

            // round-robin distribute to local queues
            const uint32_t target = i % threadCount;
            EnqueueTask(target, std::move(wrapped));
        }
        wakeup.Signal(static_cast<int32_t>(std::min(taskCount, threadCount)));
        return future;
    }

    bool ThreadPool::TrySteal(uint32_t thiefIndex, ThreadTask &task)
    {
        for (uint32_t i = 1; i < threadCount; ++i) {
            const uint32_t victim = (thiefIndex + i) % threadCount;
            if (localQueues[victim]->TryPop(task)) {
                return true;
            }
        }
        return false;
    }

    void ThreadPool::WaitIdle()
    {
        std::unique_lock<std::mutex> lock(idleMutex);
        idleCondition.wait(lock, [this]() { return pendingTasks.load(std::memory_order_acquire) == 0; });
    }

    ThreadContext *ThreadPool::GetContext(uint32_t index) const
    {
        if (index < threadCount) {
            return contexts[index];
        }
        return nullptr;
    }

    void ThreadPool::WorkerLoop(uint32_t index)
    {
        (void)ThreadMemoryContext::Current();

        if (contexts[index] != nullptr) {
            contexts[index]->OnAttach(index);
        }
        startupLatch.Signal();

        for (;;) {
            ThreadTask task;

            // local -> steal from siblings -> global -> overflow
            if (localQueues[index]->TryPop(task) || TrySteal(index, task) || globalQueue.TryPop(task) || TryPopOverflow(task)) {
                ThreadContext &ctx = contexts[index] != nullptr ? *contexts[index] : DEFAULT_CONTEXT;
                task(ctx);

                if (pendingTasks.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    std::lock_guard<std::mutex> lock(idleMutex);
                    idleCondition.notify_all();
                }
                continue;
            }

            if (stopping.load(std::memory_order_acquire)) {
                break;
            }

            wakeup.Wait();
        }

        ThreadMemoryContext::FlushCurrentThread();
    }

} // namespace sky
