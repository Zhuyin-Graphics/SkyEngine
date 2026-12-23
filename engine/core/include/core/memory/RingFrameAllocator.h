//
// Created on 2026/12/20.
//

#pragma once

#include <core/environment/Singleton.h>
#include <core/memory/Memory.h>
#include <core/memory/MemorySanitizer.h>
#include <core/memory/ScratchArena.h>
#include <core/platform/Platform.h>
#include <core/util/Memory.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>

namespace sky {

    // N-buffered multi-frame concurrent bump allocator.
    // Producers allocate lock-free on any thread via per-thread cursors; frames retire in bulk.
    class RingFrameAllocator : public Singleton<RingFrameAllocator> {
    public:
        static constexpr uint32_t kDefaultFrameSlots = 3;
        static constexpr uint32_t kMaxFrameSlots     = ThreadMemoryContext::kMaxFrameSlots;
        static constexpr size_t   kChunkBytes        = SKY_MEM_CHUNK_64K;
        static constexpr size_t   kChunkHeaderBytes  = 64;
        static constexpr size_t   kChunkUsableBytes  = kChunkBytes - kChunkHeaderBytes;

        explicit RingFrameAllocator(uint32_t inSlotCount = kDefaultFrameSlots) noexcept;
        ~RingFrameAllocator() override;

        RingFrameAllocator(const RingFrameAllocator &)            = delete;
        RingFrameAllocator &operator=(const RingFrameAllocator &) = delete;

        void *Allocate(uint64_t epoch, size_t size, size_t alignment = alignof(std::max_align_t)) noexcept;

        // Convenience allocating into the active current epoch.
        void *AllocateCurrent(size_t size, size_t alignment = alignof(std::max_align_t)) noexcept
        {
            return Allocate(currentEpoch.load(std::memory_order_acquire), size, alignment);
        }

        template <typename T>
        T *AllocateArray(uint64_t epoch, size_t count) noexcept
        {
            if (count > (SIZE_MAX / sizeof(T))) {
                return nullptr;
            }
            return static_cast<T *>(Allocate(epoch, count * sizeof(T), alignof(T)));
        }

        template <typename T, typename... Args>
        T *Construct(uint64_t epoch, Args &&...args)
        {
            void *ptr = Allocate(epoch, sizeof(T), alignof(T));
            if (ptr == nullptr) {
                return nullptr;
            }
            return new (ptr) T(std::forward<Args>(args)...);
        }

        // Retires all chunks belonging to epoch and invalidates all threads' stale cursors lazily.
        void EndFrame(uint64_t epoch) noexcept;

        // Advances the active epoch and retires the oldest in-flight slot once filled.
        uint64_t AdvanceFrame() noexcept;

        uint64_t GetCurrentEpoch() const noexcept
        {
            return currentEpoch.load(std::memory_order_acquire);
        }

        uint32_t GetSlotCount() const noexcept
        {
            return slotCount;
        }

        uint64_t GetSlotChunkCount(uint64_t epoch) const noexcept;
        uint64_t GetSlotApproxBytes(uint64_t epoch) const noexcept;

        // Lightweight non-owning adapter binding a specific epoch for container adapters.
        class EpochView {
        public:
            EpochView(RingFrameAllocator &inAllocator, uint64_t inEpoch) noexcept
                : allocator(&inAllocator)
                , epoch(inEpoch)
            {
            }

            void *Allocate(size_t size, size_t alignment = alignof(std::max_align_t)) noexcept
            {
                return allocator->Allocate(epoch, size, alignment);
            }

            bool operator==(const EpochView &other) const noexcept
            {
                return allocator == other.allocator && epoch == other.epoch;
            }

        private:
            RingFrameAllocator *allocator = nullptr;
            uint64_t            epoch     = 0;
        };

        EpochView View(uint64_t epoch) noexcept
        {
            return EpochView(*this, epoch);
        }

        EpochView CurrentView() noexcept
        {
            return EpochView(*this, GetCurrentEpoch());
        }

    private:
        struct alignas(64) ChunkHeader {
            ChunkHeader *next = nullptr;
        };

        struct alignas(64) OversizeHeader {
            OversizeHeader *next = nullptr;
        };

        struct alignas(128) FrameSlot {
            std::atomic<uint64_t>         generation{1};
            std::atomic<ChunkHeader *>    chunkList{nullptr};
            std::atomic<OversizeHeader *> oversizeList{nullptr};
            std::atomic<uint64_t>         chunkCount{0};
            std::atomic<uint64_t>         approxBytes{0};
        };

        void *AllocateSlow(FrameSlot &slot, FrameSlotCursor *cursor, uint64_t gen, size_t size, size_t alignment) noexcept;
        void *AllocateOversize(FrameSlot &slot, size_t size, size_t alignment) noexcept;

        uint32_t              slotCount  = kDefaultFrameSlots;
        uint32_t              instanceId = ThreadMemoryContext::kMaxRingInstances;
        std::atomic<uint64_t> currentEpoch{0};
        FrameSlot             slots[kMaxFrameSlots];
    };

} // namespace sky
