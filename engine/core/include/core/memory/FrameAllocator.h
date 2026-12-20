//
// Created by Zach Lee on 2026/09/02.
//

#pragma once

#include <core/memory/LinearStorage.h>
#include <core/memory/TransientAllocator.h>
#include <core/platform/Platform.h>

#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>

#if SKY_ENABLE_ASSERT
    #include <thread>
#endif

namespace sky {

    // Single-threaded, no-throw, non-virtual frame-scoped bump allocator facade.
    class FrameAllocator {
    public:
        explicit FrameAllocator(size_t blockSize = 64 * 1024)
            : storage(blockSize)
            , arena(storage)
        {
        }

        ~FrameAllocator() = default;

        FrameAllocator(const FrameAllocator &)            = delete;
        FrameAllocator &operator=(const FrameAllocator &) = delete;

        void *Allocate(size_t size, size_t alignment = alignof(std::max_align_t)) noexcept
        {
            VerifyThreadOwnership();
            void *ptr = arena.Allocate(size, alignment);
            if (ptr != nullptr) [[likely]] {
                currentBytes += size;
                if (currentBytes > peakBytes) {
                    peakBytes = currentBytes;
                }
                ++allocationCount;
            }
            return ptr;
        }

        template <typename T>
        T *AllocateArray(size_t n) noexcept
        {
            if (n > (static_cast<size_t>(-1) / sizeof(T))) {
                return nullptr;
            }
            return static_cast<T *>(Allocate(n * sizeof(T), alignof(T)));
        }

        template <typename T, typename... Args>
        T *Construct(Args &&...args)
        {
            void *ptr = Allocate(sizeof(T), alignof(T));
            if (ptr == nullptr) {
                return nullptr;
            }
            return new (ptr) T(std::forward<Args>(args)...);
        }

        using Mark = LinearStorage::Mark;

        struct MarkedAllocation {
            Mark   mark;
            size_t bytes = 0;
        };

        MarkedAllocation GetMark() const noexcept
        {
            return MarkedAllocation{arena.GetMark(), currentBytes};
        }

        void Rewind(const MarkedAllocation &mark) noexcept
        {
            VerifyThreadOwnership();
            arena.Rewind(mark.mark);
            currentBytes = mark.bytes;
        }

        TransientAllocator       &Arena() noexcept { return arena; }
        const TransientAllocator &Arena() const noexcept { return arena; }

        void Reset() noexcept
        {
            VerifyThreadOwnership();
            arena.Reset();
            currentBytes    = 0;
            peakBytes       = 0;
            allocationCount = 0;
#if SKY_ENABLE_ASSERT
            ownerThread = std::thread::id{};
#endif
        }

        void Shrink() noexcept
        {
            VerifyThreadOwnership();
            arena.Shrink();
        }

        size_t GetCurrentBytes() const noexcept { return currentBytes; }
        size_t GetPeakBytes() const noexcept { return peakBytes; }
        size_t GetAllocationCount() const noexcept { return allocationCount; }

    private:
        void VerifyThreadOwnership() noexcept
        {
#if SKY_ENABLE_ASSERT
            const auto currentThread = std::this_thread::get_id();
            if (ownerThread == std::thread::id{}) {
                ownerThread = currentThread;
            } else {
                SKY_ASSERT(ownerThread == currentThread && "FrameAllocator must not be accessed concurrently");
            }
#endif
        }

        LinearStorage      storage;
        TransientAllocator arena;

        size_t currentBytes    = 0;
        size_t peakBytes       = 0;
        size_t allocationCount = 0;
#if SKY_ENABLE_ASSERT
        std::thread::id ownerThread{};
#endif
    };

} // namespace sky
