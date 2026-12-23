//
// Created on 2026/12/20.
//

#pragma once

#include <core/memory/MemorySanitizer.h>
#include <core/platform/Platform.h>
#include <core/template/SpinLock.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace sky {

    // Platform-scaled default VA reserve limit (mobile keeps VA reservations tight for iOS).
#if defined(SKY_PLATFORM_IOS) || defined(SKY_PLATFORM_ANDROID) || defined(SKY_PLATFORM_OHOS)
    inline constexpr size_t kDefaultVirtualArenaReserveBytes = 32ULL * 1024 * 1024;
#else
    inline constexpr size_t kDefaultVirtualArenaReserveBytes = 256ULL * 1024 * 1024;
#endif
    inline constexpr size_t kDefaultVirtualArenaCommitBytes = 64ULL * 1024;

    // Reserve-once, commit-on-demand monotonic arena with stable pointers across growth.
    class VirtualLinearArena {
    public:
        explicit VirtualLinearArena(size_t inReserveBytes = kDefaultVirtualArenaReserveBytes,
                                    size_t inCommitStep   = kDefaultVirtualArenaCommitBytes) noexcept;
        ~VirtualLinearArena() noexcept;

        VirtualLinearArena(const VirtualLinearArena &)            = delete;
        VirtualLinearArena &operator=(const VirtualLinearArena &) = delete;

        VirtualLinearArena(VirtualLinearArena &&other) noexcept;
        VirtualLinearArena &operator=(VirtualLinearArena &&other) noexcept;

        void *Allocate(size_t size, size_t alignment = alignof(std::max_align_t)) noexcept;

        template <typename T>
        T *AllocateArray(size_t count) noexcept
        {
            if (count > (SIZE_MAX / sizeof(T))) {
                return nullptr;
            }
            return static_cast<T *>(Allocate(count * sizeof(T), alignof(T)));
        }

        void Reset(bool decommitExtra = false) noexcept;
        void RewindTo(size_t newUsedBytes) noexcept;

        uint8_t *GetBase() const noexcept
        {
            return base;
        }

        size_t GetUsedBytes() const noexcept
        {
            return usedBytes;
        }

        size_t GetCommittedBytes() const noexcept
        {
            return committedBytes;
        }

        size_t GetReservedBytes() const noexcept
        {
            return reservedBytes;
        }

        bool IsValid() const noexcept
        {
            return base != nullptr;
        }

    private:
        void ReleaseBacking() noexcept;

        uint8_t *base           = nullptr;
        size_t   reservedBytes  = 0;
        size_t   committedBytes = 0;
        size_t   usedBytes      = 0;
        size_t   commitStep     = kDefaultVirtualArenaCommitBytes;
    };

    // Wait-free read, atomic-append variant suited for read-heavy stable tables (e.g., NameDataBase).
    class AtomicVirtualLinearArena {
    public:
        explicit AtomicVirtualLinearArena(size_t inReserveBytes = kDefaultVirtualArenaReserveBytes,
                                          size_t inCommitStep   = kDefaultVirtualArenaCommitBytes) noexcept;
        ~AtomicVirtualLinearArena() noexcept;

        AtomicVirtualLinearArena(const AtomicVirtualLinearArena &)            = delete;
        AtomicVirtualLinearArena &operator=(const AtomicVirtualLinearArena &) = delete;

        void *Allocate(size_t size, size_t alignment = alignof(std::max_align_t), size_t *outOffset = nullptr) noexcept;

        uint8_t *GetBase() const noexcept
        {
            return base;
        }

        size_t GetUsedBytes() const noexcept
        {
            return usedBytes.load(std::memory_order_acquire);
        }

        size_t GetCommittedBytes() const noexcept
        {
            return committedBytes.load(std::memory_order_acquire);
        }

        size_t GetReservedBytes() const noexcept
        {
            return reservedBytes;
        }

        bool IsValid() const noexcept
        {
            return base != nullptr;
        }

    private:
        bool EnsureCommitted(size_t requiredBytes) noexcept;

        uint8_t            *base          = nullptr;
        size_t              reservedBytes = 0;
        size_t              commitStep    = kDefaultVirtualArenaCommitBytes;
        std::atomic<size_t> usedBytes{0};
        std::atomic<size_t> committedBytes{0};
        SpinLock            commitLock;
    };

} // namespace sky
