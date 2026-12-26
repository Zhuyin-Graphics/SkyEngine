//
// Created on 2026/12/20.
//

#pragma once

#include <core/memory/Memory.h>
#include <core/memory/MemorySanitizer.h>
#include <core/platform/Platform.h>
#include <core/util/Memory.h>

#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>

namespace sky {

    // Zero-lock, thread-local bump arena backed by 64 KiB ChunkPool blocks.
    class ScratchArena {
    public:
        static constexpr size_t kChunkBytes       = SKY_MEM_CHUNK_64K;
        static constexpr size_t kChunkHeaderBytes = 64;
        static constexpr size_t kChunkUsableBytes = kChunkBytes - kChunkHeaderBytes;

        struct alignas(64) ChunkHeader {
            ChunkHeader *prev     = nullptr;
            uint32_t     capacity = 0;
        };

        struct alignas(64) OversizeHeader {
            OversizeHeader *prev  = nullptr;
            size_t          bytes = 0;
        };

        struct Mark {
            ChunkHeader    *chunk     = nullptr;
            uint8_t        *cur       = nullptr;
            OversizeHeader *oversize  = nullptr;
            size_t          usedBytes = 0;
        };

        ScratchArena() noexcept = default;

        ~ScratchArena() noexcept
        {
            ReleaseAll();
        }

        ScratchArena(const ScratchArena &)            = delete;
        ScratchArena &operator=(const ScratchArena &) = delete;

        FORCEINLINE void *Allocate(size_t size, size_t alignment = alignof(std::max_align_t)) noexcept
        {
            if (alignment == 0u) {
                alignment = 1u;
            }
            if ((alignment & (alignment - 1u)) != 0u) [[unlikely]] {
                return nullptr;
            }

            if (cur != nullptr) [[likely]] {
                const uintptr_t curAddr = reinterpret_cast<uintptr_t>(cur);
                const uintptr_t aligned = Align(curAddr, static_cast<uintptr_t>(alignment));
                const uintptr_t next    = aligned + size;
                if (aligned >= curAddr && next >= aligned && next <= reinterpret_cast<uintptr_t>(end)) [[likely]] {
                    cur = reinterpret_cast<uint8_t *>(next);
                    usedBytes += size;
                    if (usedBytes > peakBytes) {
                        peakBytes = usedBytes;
                    }
                    if (size > 0u) {
                        SKY_ASAN_UNPOISON(reinterpret_cast<void *>(aligned), size);
                    }
                    return reinterpret_cast<void *>(aligned);
                }
            }
            return AllocateSlow(size, alignment);
        }

        template <typename T>
        T *AllocateArray(size_t count) noexcept
        {
            if (count > (SIZE_MAX / sizeof(T))) {
                return nullptr;
            }
            return static_cast<T *>(Allocate(count * sizeof(T), alignof(T)));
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

        Mark GetMark() const noexcept
        {
            return Mark{activeChunk, cur, oversizeHead, usedBytes};
        }

        void Rewind(const Mark &mark) noexcept;
        void Reset() noexcept;
        void ReleaseSpare() noexcept;
        void ReleaseAll() noexcept;

        size_t GetUsedBytes() const noexcept
        {
            return usedBytes;
        }

        size_t GetPeakBytes() const noexcept
        {
            return peakBytes;
        }

        uint32_t GetActiveChunkCount() const noexcept
        {
            return activeChunkCount;
        }

    private:
        void *AllocateSlow(size_t size, size_t alignment) noexcept;
        void *AllocateOversize(size_t size, size_t alignment) noexcept;
        void  ReturnChunk(ChunkHeader *chunk) noexcept;

        uint8_t        *cur              = nullptr;
        uint8_t        *end              = nullptr;
        ChunkHeader    *activeChunk      = nullptr;
        ChunkHeader    *spareChunk       = nullptr;
        OversizeHeader *oversizeHead     = nullptr;
        size_t          usedBytes        = 0;
        size_t          peakBytes        = 0;
        uint32_t        activeChunkCount = 0;
    };

    // RAII checkpoint guard for ScratchArena; rewinds O(1) on scope exit.
    class ScratchScope {
    public:
        explicit ScratchScope(ScratchArena &target) noexcept
            : arena(&target)
            , mark(target.GetMark())
        {
        }

        ~ScratchScope() noexcept
        {
            if (arena != nullptr) {
                arena->Rewind(mark);
            }
        }

        ScratchScope(const ScratchScope &)            = delete;
        ScratchScope &operator=(const ScratchScope &) = delete;

        ScratchScope(ScratchScope &&other) noexcept
            : arena(other.arena)
            , mark(other.mark)
        {
            other.arena = nullptr;
        }

        ScratchScope &operator=(ScratchScope &&other) noexcept
        {
            if (this != &other) {
                if (arena != nullptr) {
                    arena->Rewind(mark);
                }
                arena       = other.arena;
                mark        = other.mark;
                other.arena = nullptr;
            }
            return *this;
        }

        void *Allocate(size_t size, size_t alignment = alignof(std::max_align_t)) noexcept
        {
            return arena->Allocate(size, alignment);
        }

        template <typename T>
        T *AllocateArray(size_t count) noexcept
        {
            return arena->AllocateArray<T>(count);
        }

        template <typename T, typename... Args>
        T *Construct(Args &&...args)
        {
            return arena->Construct<T>(std::forward<Args>(args)...);
        }

        ScratchArena &Arena() noexcept
        {
            return *arena;
        }

        const ScratchArena &Arena() const noexcept
        {
            return *arena;
        }

    private:
        ScratchArena      *arena = nullptr;
        ScratchArena::Mark mark{};
    };

    struct FrameSlotCursor {
        uint8_t *cur        = nullptr;
        uint8_t *end        = nullptr;
        uint64_t generation = 0;
    };

    // Per-thread memory context attached to SkyMemory TLS (or thread_local when custom memory is disabled).
    struct alignas(128) ThreadMemoryContext {
        static constexpr uint32_t kScratchBankCount = 2;
        static constexpr uint32_t kMaxRingInstances = 8;
        static constexpr uint32_t kMaxFrameSlots    = 4;

        uint32_t        threadSlotId = 0;
        ScratchArena    scratchBanks[kScratchBankCount];
        FrameSlotCursor frameCursors[kMaxRingInstances][kMaxFrameSlots]{};

        ThreadMemoryContext() noexcept = default;
        ~ThreadMemoryContext() noexcept;

        ThreadMemoryContext(const ThreadMemoryContext &)            = delete;
        ThreadMemoryContext &operator=(const ThreadMemoryContext &) = delete;

        static ThreadMemoryContext &Current() noexcept;
        static void                 FlushCurrentThread() noexcept;
    };

    namespace detail {
#if SKY_USE_CUSTOM_MEMORY
        inline uint32_t GetCurrentThreadSlotId() noexcept
        {
            return SkyMem_GetThreadSlotId();
        }

        inline uint32_t RegisterThreadDetachHook(SkyMemThreadDetachFn fn, void *userData) noexcept
        {
            return SkyMem_RegisterThreadDetachHook(fn, userData);
        }

        inline void UnregisterThreadDetachHook(uint32_t hookId) noexcept
        {
            SkyMem_UnregisterThreadDetachHook(hookId);
        }
#else
        uint32_t GetCurrentThreadSlotId() noexcept;
        uint32_t RegisterThreadDetachHook(SkyMemThreadDetachFn fn, void *userData) noexcept;
        void     UnregisterThreadDetachHook(uint32_t hookId) noexcept;
#endif
    } // namespace detail

    // Acquires a scratch scope using a bank that does not alias conflict.
    ScratchScope AcquireScratch(const ScratchArena *conflict = nullptr) noexcept;

} // namespace sky
