//
// Created by blues on 2024/4/6.
//

#pragma once

#include <core/environment/Singleton.h>
#include <core/memory/LinearStorage.h>
#include <core/memory/LinkedStorage.h>
#include <core/memory/MemoryManager.h>

#include <cstddef>
#include <memory>
#include <new>

namespace sky {
    static constexpr size_t DEFAULT_ALLOC_ALIGNMENT = 8;

    class IAllocator {
    public:
        IAllocator()          = default;
        virtual ~IAllocator() = default;

        virtual void *Allocate(size_t size, size_t alignment) = 0;
        virtual void  Deallocate(void *ptr)                   = 0;
    };

    class SystemAllocator : public Singleton<SystemAllocator> {
    public:
        SystemAllocator();
        ~SystemAllocator() override = default;

        void *Allocate(size_t size, size_t alignment = DEFAULT_ALLOC_ALIGNMENT) noexcept;
        void  Deallocate(void *ptr) noexcept;

    private:
        std::unique_ptr<IAllocator> impl;
    };

    void *AlignMalloc(size_t size, size_t alignment) noexcept;
    void  AlignFree(void *ptr) noexcept;

#define SAFE_DELETE(ptr) \
    if (ptr) {           \
        delete ptr;      \
        ptr = nullptr;   \
    }

    // Class-level pool allocator overloads with C++17 over-alignment and sized delete support.
#define SKY_DECLARE_POOL_ALLOCATOR(Type, PoolExpr)                                                 \
    static void *operator new(size_t size) noexcept                                                \
    {                                                                                              \
        return (PoolExpr).Allocate(size, alignof(Type));                                           \
    }                                                                                              \
    static void *operator new(size_t size, std::align_val_t align) noexcept                        \
    {                                                                                              \
        return (PoolExpr).Allocate(size, static_cast<size_t>(align));                              \
    }                                                                                              \
    static void operator delete(void *ptr) noexcept                                                \
    {                                                                                              \
        if (ptr != nullptr) {                                                                      \
            (PoolExpr).Deallocate(ptr);                                                            \
        }                                                                                          \
    }                                                                                              \
    static void operator delete(void *ptr, size_t) noexcept                                        \
    {                                                                                              \
        if (ptr != nullptr) {                                                                      \
            (PoolExpr).Deallocate(ptr);                                                            \
        }                                                                                          \
    }                                                                                              \
    static void operator delete(void *ptr, std::align_val_t) noexcept                              \
    {                                                                                              \
        if (ptr != nullptr) {                                                                      \
            (PoolExpr).Deallocate(ptr);                                                            \
        }                                                                                          \
    }                                                                                              \
    static void operator delete(void *ptr, size_t, std::align_val_t) noexcept                      \
    {                                                                                              \
        if (ptr != nullptr) {                                                                      \
            (PoolExpr).Deallocate(ptr);                                                            \
        }                                                                                          \
    }
} // namespace sky
