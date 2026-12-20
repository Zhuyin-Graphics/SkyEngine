//
// Created on 2026/12/20.
//

#pragma once

#include <cstddef>

#if defined(__SANITIZE_ADDRESS__)
    #define SKY_HAS_ASAN 1
#elif defined(__has_feature)
    #if __has_feature(address_sanitizer)
        #define SKY_HAS_ASAN 1
    #else
        #define SKY_HAS_ASAN 0
    #endif
#else
    #define SKY_HAS_ASAN 0
#endif

#if SKY_HAS_ASAN
extern "C" {
void __asan_poison_memory_region(void const volatile *addr, size_t size);
void __asan_unpoison_memory_region(void const volatile *addr, size_t size);
}

    #define SKY_ASAN_POISON(addr, size)   __asan_poison_memory_region((addr), (size))
    #define SKY_ASAN_UNPOISON(addr, size) __asan_unpoison_memory_region((addr), (size))
#else
    #define SKY_ASAN_POISON(addr, size)   static_cast<void>(0)
    #define SKY_ASAN_UNPOISON(addr, size) static_cast<void>(0)
#endif
