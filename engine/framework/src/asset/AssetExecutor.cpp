//
// Created by blues on 2024/6/29.
//

#include <framework/asset/AssetExecutor.h>

#include <core/util/Macros.h>

#include <algorithm>
#include <thread>

namespace sky {

    namespace {
        thread_local AssetThreadRole gAssetThreadRole = AssetThreadRole::External;

        struct RoleThreadContext final : ThreadContext {
            explicit RoleThreadContext(AssetThreadRole r) : role(r)
            {
            }

            void OnAttach(uint32_t) override
            {
                gAssetThreadRole = role;
            }

            // Do not reset TLS in OnDetach: ThreadPool::~ThreadPool runs OnDetach on the destroyer's thread.
            AssetThreadRole role;
        };

        ThreadContextFactory MakeRoleFactory(AssetThreadRole role)
        {
            return [role](uint32_t) -> ThreadContext * { return new RoleThreadContext(role); };
        }

        uint32_t IoWorkerCount()
        {
            const uint32_t hw = std::max(1U, std::thread::hardware_concurrency());
            return std::clamp(hw / 2U, 2U, 4U);
        }

        uint32_t LoaderWorkerCount()
        {
            const uint32_t hw = std::max(1U, std::thread::hardware_concurrency());
            return std::max(2U, hw / 2U);
        }

        uint32_t CookWorkerCount()
        {
            const uint32_t hw = std::max(1U, std::thread::hardware_concurrency());
            return std::max(1U, hw > 1U ? hw - 1U : 1U);
        }
    } // namespace

    AssetThreadRole AssetExecutor::CurrentThreadRole() noexcept
    {
        return gAssetThreadRole;
    }

    AssetExecutor::AssetExecutor()
        : ioPool(IoWorkerCount(), MakeRoleFactory(AssetThreadRole::Io)),
          loaderPool(LoaderWorkerCount(), MakeRoleFactory(AssetThreadRole::Loader))
    {
    }

    AssetExecutor::~AssetExecutor()
    {
        WaitForAll();
        // Destroy cookPool first while ioPool/loaderPool and sync primitives remain alive.
        {
            std::lock_guard<std::mutex> lock(cookPoolMutex);
            cookPool.reset();
        }
        ioPool.WaitIdle();
        loaderPool.WaitIdle();
    }

    ThreadPool &AssetExecutor::EnsureCookPool()
    {
        std::lock_guard<std::mutex> lock(cookPoolMutex);
        if (!cookPool) {
            cookPool = std::make_unique<ThreadPool>(CookWorkerCount(), MakeRoleFactory(AssetThreadRole::Cook));
        }
        return *cookPool;
    }

    void AssetExecutor::WaitForLoads()
    {
        SKY_ASSERT(!IsIoThread() && !IsLoaderThread());
        for (;;) {
            ioPool.WaitIdle();
            loaderPool.WaitIdle();
            if (activeLoadTasks.load(std::memory_order_acquire) == 0) {
                break;
            }
            std::this_thread::yield();
        }
    }

    void AssetExecutor::WaitForAll()
    {
        SKY_ASSERT(CurrentThreadRole() == AssetThreadRole::External);
        for (;;) {
            ThreadPool *cook = nullptr;
            {
                std::lock_guard<std::mutex> lock(cookPoolMutex);
                cook = cookPool.get();
            }
            if (cook != nullptr) {
                cook->WaitIdle();
            }
            ioPool.WaitIdle();
            loaderPool.WaitIdle();
            if (cook != nullptr) {
                cook->WaitIdle();
            }
            if (activeLoadTasks.load(std::memory_order_acquire) == 0 && activeCookTasks.load(std::memory_order_acquire) == 0) {
                std::lock_guard<std::mutex> lock(mutex);
                if (inflightKeys.empty()) {
                    break;
                }
            }
            std::this_thread::yield();
        }
    }

} // namespace sky
