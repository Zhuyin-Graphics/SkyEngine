//
// Created by Zach Lee on 2021/12/4.
//

#include <core/environment/Environment.h>
#include <core/platform/Platform.h>

namespace sky {

    namespace {
        // Intentional leak avoids static-destruction-order UB when late destructors log.
        std::mutex &GlobalEnvironmentMutex()
        {
            static auto *mtx = new std::mutex();
            return *mtx;
        }
    } // namespace

    std::atomic<Environment *> Environment::instance{nullptr};
    std::atomic<bool>          Environment::attached{false};

    Environment *Environment::TryGet() noexcept
    {
        return instance.load(std::memory_order_acquire);
    }

    Environment *Environment::Get()
    {
        Environment *env = instance.load(std::memory_order_acquire);
        if (env == nullptr) {
            std::lock_guard<std::mutex> lock(GlobalEnvironmentMutex());
            env = instance.load(std::memory_order_relaxed);
            if (env == nullptr) {
                env = new Environment();
                instance.store(env, std::memory_order_release);
            }
        }
        return env;
    }

    void Environment::Destroy()
    {
        std::lock_guard<std::mutex> lock(GlobalEnvironmentMutex());
        Environment                *env = instance.exchange(nullptr, std::memory_order_acq_rel);
        attached.store(false, std::memory_order_release);
        delete env;
    }

    void Environment::Attach(Environment *env)
    {
        std::lock_guard<std::mutex> lock(GlobalEnvironmentMutex());
        instance.store(env, std::memory_order_release);
        attached.store(env != nullptr, std::memory_order_release);
    }

    void Environment::Detach()
    {
        std::lock_guard<std::mutex> lock(GlobalEnvironmentMutex());
        instance.store(nullptr, std::memory_order_release);
        attached.store(false, std::memory_order_release);
    }

    bool Environment::IsAttached()
    {
        return attached.load(std::memory_order_acquire);
    }

    void Environment::Register(uint64_t key, void *ptr, std::string_view debugTag)
    {
        if (ptr == nullptr) {
            return;
        }
        std::lock_guard lock(mutex);
#ifndef NDEBUG
        if (!debugTag.empty()) {
            const auto tagIter = envTags.find(key);
            SKY_ASSERT(tagIter == envTags.end() || tagIter->second == debugTag);
            envTags.emplace(key, debugTag);
        }
#else
        (void)debugTag;
#endif
        envMap.emplace(key, ptr);
    }

    void *Environment::UnRegister(uint64_t key)
    {
        std::lock_guard lock(mutex);
        auto            iter = envMap.find(key);
        if (iter != envMap.end()) {
            auto *value = iter->second;
            envMap.erase(iter);
#ifndef NDEBUG
            envTags.erase(key);
#endif
            return value;
        }
        return nullptr;
    }

    void *Environment::Find(uint64_t key)
    {
        std::lock_guard lock(mutex);
        auto            iter = envMap.find(key);
        if (iter != envMap.end()) {
            return iter->second;
        }
        return nullptr;
    }

    void *Environment::FindOrCreate(uint64_t key, void *(*create)(), std::string_view debugTag)
    {
        std::lock_guard lock(mutex);
        if (const auto found = envMap.find(key); found != envMap.end()) {
#ifndef NDEBUG
            if (!debugTag.empty()) {
                const auto tagIter = envTags.find(key);
                SKY_ASSERT(tagIter == envTags.end() || tagIter->second == debugTag);
            }
#endif
            return found->second;
        }
        if (!create) {
            return nullptr;
        }
        // Constructors may resolve other singleton types through this same Environment.
        auto *value = create();
        if (value) {
            envMap.emplace(key, value);
#ifndef NDEBUG
            if (!debugTag.empty()) {
                envTags.emplace(key, debugTag);
            }
#else
            (void)debugTag;
#endif
        }
        return value;
    }
} // namespace sky
