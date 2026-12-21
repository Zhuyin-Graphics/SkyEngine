//
// Created by Zach Lee on 2021/12/4.
//

#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string_view>
#include <unordered_map>

namespace sky {

    class Environment {
    public:
        static Environment *Get();
        // Non-creating atomic lookup safe during static init and post-Destroy teardown.
        static Environment *TryGet() noexcept;

        static void Destroy();

        static void Attach(Environment *env);

        static void Detach();

        static bool IsAttached();

        void Register(uint64_t key, void *ptr, std::string_view debugTag = {});

        void *UnRegister(uint64_t key);

        void *Find(uint64_t key);
        void *FindOrCreate(uint64_t key, void *(*create)(), std::string_view debugTag = {});

    protected:
        static std::atomic<Environment *> instance;
        static std::atomic<bool>          attached;

        Environment()  = default;
        ~Environment() = default;
        mutable std::recursive_mutex         mutex;
        std::unordered_map<uint64_t, void *>           envMap;
        // Kept unconditional so Debug/Release modules share identical Environment ABI layout.
        std::unordered_map<uint64_t, std::string_view> envTags;
    };

} // namespace sky
