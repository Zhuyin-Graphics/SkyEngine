//
// Created on 2026/09/01.
//

#pragma once

#include <atomic>
#include <core/platform/Platform.h>
#include <cstdint>
#include <thread>

#if defined(SKY_PLATFORM_COMPILER_MSVC)
    #include <intrin.h>
#endif

namespace sky {

    FORCEINLINE void CpuPause() noexcept
    {
#if defined(SKY_PLATFORM_ARCH_X64) || defined(SKY_PLATFORM_ARCH_X86)
    #if defined(SKY_PLATFORM_COMPILER_MSVC)
        _mm_pause();
    #else
        __builtin_ia32_pause();
    #endif
#elif defined(SKY_PLATFORM_ARCH_ARM64) || defined(SKY_PLATFORM_ARCH_ARM)
    #if defined(SKY_PLATFORM_COMPILER_MSVC)
        __yield();
    #else
        __asm__ __volatile__("yield" ::: "memory");
    #endif
#endif
    }

    // Lightweight TTAS spin lock with CPU pause backoff for short critical sections.
    class SpinLock {
    public:
        void lock() noexcept
        {
            if (!locked.exchange(true, std::memory_order_acquire)) [[likely]] {
                return;
            }
            LockSlow();
        }

        bool try_lock() noexcept
        {
            return !locked.load(std::memory_order_relaxed) && !locked.exchange(true, std::memory_order_acquire);
        }

        void unlock() noexcept
        {
            locked.store(false, std::memory_order_release);
        }

    private:
        void LockSlow() noexcept
        {
            uint32_t spinCount = 0;
            for (;;) {
                while (locked.load(std::memory_order_relaxed)) {
                    if (spinCount < kMaxPauseSpins) {
                        CpuPause();
                        ++spinCount;
                    } else {
                        std::this_thread::yield();
                    }
                }
                if (!locked.exchange(true, std::memory_order_acquire)) {
                    return;
                }
            }
        }

        static constexpr uint32_t kMaxPauseSpins = 16;

        std::atomic<bool> locked{false};
    };

} // namespace sky
