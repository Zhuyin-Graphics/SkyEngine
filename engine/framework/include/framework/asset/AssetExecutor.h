//
// Created by blues on 2024/6/29.
//

#pragma once

#include <atomic>
#include <core/async/ThreadPool.h>
#include <core/environment/Singleton.h>
#include <framework/asset/Asset.h>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sky {

    // Standalone idempotent completion signal for single-asset loads (decoupled from ThreadPool TaskNode).
    class AssetLoadBarrier {
    public:
        AssetLoadBarrier() : future(promise.get_future().share()) {}
        ~AssetLoadBarrier()
        {
            Complete();
        }

        AssetLoadBarrier(const AssetLoadBarrier &)            = delete;
        AssetLoadBarrier &operator=(const AssetLoadBarrier &) = delete;

        std::shared_future<void> GetFuture() const
        {
            return future;
        }

        void Complete()
        {
            if (!completed.test_and_set(std::memory_order_acq_rel)) {
                promise.set_value();
            }
        }

    private:
        std::promise<void>       promise;
        std::shared_future<void> future;
        std::atomic_flag         completed = ATOMIC_FLAG_INIT;
    };
    using AssetLoadBarrierPtr = std::shared_ptr<AssetLoadBarrier>;

    enum class AssetThreadRole : uint8_t {
        External = 0,
        Io,
        Loader,
        Cook,
        END
    };

    // Three-pool asset executor: ioPool (reads), loaderPool (deserialization), lazy cookPool (offline/editor cook).
    class AssetExecutor : public Singleton<AssetExecutor> {
    public:
        AssetExecutor();
        ~AssetExecutor() override;

        static AssetThreadRole CurrentThreadRole() noexcept;
        static bool            IsIoThread() noexcept
        {
            return CurrentThreadRole() == AssetThreadRole::Io;
        }
        static bool IsLoaderThread() noexcept
        {
            return CurrentThreadRole() == AssetThreadRole::Loader;
        }
        static bool IsCookThread() noexcept
        {
            return CurrentThreadRole() == AssetThreadRole::Cook;
        }

        // Dispatch a read/header/bulk I/O task onto the dedicated ioPool.
        template <typename Func>
        std::pair<TaskNodePtr, std::future<void>> SubmitIoTask(Func &&func)
        {
            auto holder = std::make_shared<std::decay_t<Func>>(std::forward<Func>(func));
            activeLoadTasks.fetch_add(1, std::memory_order_acq_rel);
            auto node = ioPool.CreateTask([this, holder = std::move(holder)](ThreadContext &) mutable {
                (*holder)();
                holder.reset();
                activeLoadTasks.fetch_sub(1, std::memory_order_acq_rel);
            });
            auto future = node->GetFuture();
            ioPool.Submit(node);
            return {node, std::move(future)};
        }

        // Schedule func on loaderPool to run after all deps complete.
        template <typename Func>
        std::pair<TaskNodePtr, std::future<void>> DependentAsync(Func &&func, const std::vector<TaskNodePtr> &deps)
        {
            auto holder = std::make_shared<std::decay_t<Func>>(std::forward<Func>(func));
            activeLoadTasks.fetch_add(1, std::memory_order_acq_rel);
            auto node = loaderPool.CreateTask([this, holder = std::move(holder)](ThreadContext &) mutable {
                (*holder)();
                holder.reset();
                activeLoadTasks.fetch_sub(1, std::memory_order_acq_rel);
            });
            std::vector<TaskNodePtr> validDeps;
            validDeps.reserve(deps.size());
            for (const auto &dep : deps) {
                if (dep) {
                    validDeps.push_back(dep);
                }
            }
            if (!validDeps.empty()) {
                node->DependsOn(std::span<const TaskNodePtr>(validDeps));
            }
            // Obtain the future before submitting so completion cannot race the promise creation.
            auto future = node->GetFuture();
            loaderPool.Submit(node);
            return {node, std::move(future)};
        }

        template <typename Func>
        std::pair<TaskNodePtr, std::future<void>> DependentAsync(Func &&func)
        {
            return DependentAsync(std::forward<Func>(func), std::vector<TaskNodePtr>{});
        }

        // Schedule func on targetPool, deduped on key and tracked by WaitForAll.
        template <typename Func>
        void PushTask(const std::string &key, ThreadPool &targetPool, Func &&func, bool isCook = false)
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!inflightKeys.insert(key).second) {
                    return;
                }
            }
            struct TaskState {
                std::decay_t<Func> fn;
                std::string        key;
                bool               isCook;
            };
            auto  state   = std::make_shared<TaskState>(TaskState{std::forward<Func>(func), key, isCook});
            auto &counter = isCook ? activeCookTasks : activeLoadTasks;
            counter.fetch_add(1, std::memory_order_acq_rel);
            targetPool.Dispatch([this, state = std::move(state)](ThreadContext &) mutable {
                const bool isCookTask = state->isCook;
                state->fn();
                {
                    std::lock_guard<std::mutex> innerLock(mutex);
                    inflightKeys.erase(state->key);
                }
                state.reset();
                (isCookTask ? activeCookTasks : activeLoadTasks).fetch_sub(1, std::memory_order_acq_rel);
            });
        }

        // Cook build -> dedicated lazily-started cookPool, so ioPool/loaderPool are never occupied by a cook.
        template <typename Func>
        void PushCookTask(const std::string &key, Func &&func)
        {
            PushTask(key, EnsureCookPool(), std::forward<Func>(func), true);
        }

        // Cook workers may drain I/O and loader work; ioPool/loaderPool workers must never wait on their own pool.
        void WaitForLoads();
        void WaitForAll();

        AssetLoadBarrierPtr CreateLoadBarrier()
        {
            return std::make_shared<AssetLoadBarrier>();
        }
        void CompleteLoadBarrier(const AssetLoadBarrierPtr &barrier)
        {
            if (barrier) {
                barrier->Complete();
            }
        }

    private:
        ThreadPool &EnsureCookPool();

        // Sync primitives are declared BEFORE thread pools so pools always join before mutex/state destruction.
        mutable std::mutex              mutex;
        std::unordered_set<std::string> inflightKeys;
        std::atomic<uint32_t>           activeLoadTasks{0};
        std::atomic<uint32_t>           activeCookTasks{0};
        std::mutex                      cookPoolMutex;

        ThreadPool                  ioPool;
        ThreadPool                  loaderPool;
        std::unique_ptr<ThreadPool> cookPool;
    };

} // namespace sky
