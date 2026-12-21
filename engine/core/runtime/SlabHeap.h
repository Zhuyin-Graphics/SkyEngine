//
// Created on 2026/12/20.
//

#pragma once

#include "ChunkPool.h"
#include "PageMap.h"

#include <core/memory/MemoryRuntime.h>
#include <core/platform/BuildConfig.h>
#include <core/template/SpinLock.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace sky::detail {

    inline constexpr uint32_t kNumSmallClasses  = 26;
    inline constexpr uint32_t kNumMediumClasses = 13;
    inline constexpr uint32_t kTotalSizeClasses = kNumSmallClasses + kNumMediumClasses;
    inline constexpr size_t   kSmallSpanBytes   = 16384;
    inline constexpr size_t   kMediumSpanBytes  = 65536;
    inline constexpr size_t   kMaxSmallSize     = 2048;
    inline constexpr size_t   kMaxMediumSize    = 32768;

    inline uint16_t PackAllocMeta(uint8_t moduleId, uint8_t tagId) noexcept
    {
        return static_cast<uint16_t>((static_cast<uint16_t>(moduleId) << 8u) | static_cast<uint16_t>(tagId));
    }

    inline uint8_t UnpackModuleId(uint16_t meta) noexcept
    {
        return static_cast<uint8_t>(meta >> 8u);
    }

    inline uint8_t UnpackTagId(uint16_t meta) noexcept
    {
        return static_cast<uint8_t>(meta & 0xFFu);
    }

    struct BucketDelta {
        int64_t  liveBytesDelta = 0;
        uint64_t allocCount     = 0;
        uint64_t freeCount      = 0;
    };

    // Per-thread lock-free stat delta shard; folded once per frame on the main thread.
    struct alignas(128) ThreadStatShard {
        ThreadStatShard      *next = nullptr;
        std::atomic<uint32_t> active{0};
        BucketDelta           modules[SKY_MEM_MAX_MODULES]{};
        BucketDelta           tags[SKY_MEM_MAX_TAGS]{};

        void Credit(uint16_t meta, uint64_t bytes) noexcept
        {
            const uint8_t mod = UnpackModuleId(meta);
            const uint8_t tag = UnpackTagId(meta);
            modules[mod].liveBytesDelta += static_cast<int64_t>(bytes);
            ++modules[mod].allocCount;
            tags[tag].liveBytesDelta += static_cast<int64_t>(bytes);
            ++tags[tag].allocCount;
        }

        void Debit(uint16_t meta, uint64_t bytes) noexcept
        {
            const uint8_t mod = UnpackModuleId(meta);
            const uint8_t tag = UnpackTagId(meta);
            modules[mod].liveBytesDelta -= static_cast<int64_t>(bytes);
            ++modules[mod].freeCount;
            tags[tag].liveBytesDelta -= static_cast<int64_t>(bytes);
            ++tags[tag].freeCount;
        }
    };

    struct TlsBin {
        void    *head  = nullptr;
        uint16_t count = 0;
    };

    // Per-thread runtime state owned by SkyMemory (zero heap allocation, <= 92 KiB cached payload).
    struct alignas(128) ThreadHeapState {
        uint32_t         slotId        = 0;
        uint8_t          tagDepth      = 0;
        uint8_t          inTrackerHook = 0;
        uint8_t          tagStack[SKY_MEM_TAG_STACK_DEPTH]{};
        TlsBin           smallBins[kNumSmallClasses]{};
        ThreadStatShard     *statShard          = nullptr;
        void                *userData           = nullptr;
        SkyMemThreadDetachFn userDataDestructor = nullptr;
    };

    // Custom low-RSS concurrent slab allocator: 16 KiB Small spans, 64 KiB Medium spans,
    // VirtualMemory Large allocations, 3-level lock-free PageMap, and 2B/slot Profile sidecar.
    class SlabHeap {
    public:
        void Init() noexcept;

        void  *Alloc(size_t size, size_t alignment, uint8_t moduleId, uint8_t tagId, ThreadHeapState &tls) noexcept;
        void  *Realloc(void *ptr, size_t newSize, size_t alignment, uint8_t moduleId, uint8_t tagId, ThreadHeapState &tls) noexcept;
        void   Free(void *ptr, ThreadHeapState &tls) noexcept;
        size_t UsableSize(const void *ptr) const noexcept;

        void     FlushThreadCache(ThreadHeapState &tls) noexcept;
        uint64_t Trim(SkyMemPressureLevel level) noexcept;

        void *AllocChunk(size_t chunkBytes, uint32_t shardHint) noexcept
        {
            return chunkPool.Acquire(chunkBytes, shardHint);
        }

        void FreeChunk(void *chunk, size_t chunkBytes, uint32_t shardHint) noexcept
        {
            chunkPool.Release(chunk, chunkBytes, shardHint);
        }

        ChunkPoolStats GetChunkPoolStats() const noexcept
        {
            return chunkPool.GetStats();
        }

        uint64_t GetLargeLiveBytes() const noexcept
        {
            return largeLiveBytes.load(std::memory_order_relaxed);
        }

        void SetStompGuardEnabled(bool enabled) noexcept
        {
            stompGuardEnabled.store(enabled ? 1u : 0u, std::memory_order_relaxed);
        }

        bool IsStompGuardEnabled() const noexcept
        {
            return stompGuardEnabled.load(std::memory_order_relaxed) != 0u;
        }

        // Exposed for internal unit testing of reciprocal division and class lookup.
        static uint32_t FindSizeClass(size_t size, size_t alignment) noexcept;
        static size_t   GetClassSize(uint32_t cls) noexcept;

    private:
        struct SmallChunkDesc {
            void           *chunkBase   = nullptr;
            SmallChunkDesc *nextFree    = nullptr;
            uint8_t         activeSpans = 0;
            uint8_t         freeMask    = 0x0F; // 4 x 16 KiB spans per 64 KiB chunk
        };

        struct alignas(64) SpanHeader {
            SpanHeader *next         = nullptr;
            SpanHeader *prev         = nullptr;
            void       *freeList     = nullptr;
            uint8_t    *dataBase     = nullptr;
            uint32_t    slotSize     = 0;
            uint32_t    invSlotMul   = 0;
            uint16_t    capacity     = 0;
            uint16_t    inUseCount   = 0;
            uint8_t     sizeClass    = 0;
            uint8_t     spanKind     = 0; // 1 = Small (in-span), 2 = Medium (out-of-line)
            uint8_t     spanSubIndex = 0; // 0..3 inside 64 KiB SmallChunk
            uint8_t     inBinList    = 0;
#if SKY_MEMORY_TRACKING
            // For Medium spans (max 25 slots), metadata lives right in this descriptor.
            // For Small spans, slotMeta[] extends past SpanHeader before dataBase.
            uint16_t    slotMeta[32]{};
#endif
        };

        struct alignas(16) LargeAllocDesc {
            void           *reserveBase   = nullptr;
            void           *userPtr       = nullptr;
            size_t          reserveBytes  = 0;
            size_t          committedSize = 0;
            LargeAllocDesc *nextFree      = nullptr;
            uint16_t        allocMeta     = 0;
            uint8_t         isStompGuard  = 0;
        };

        struct TransferBatch {
            void    *head  = nullptr;
            uint16_t count = 0;
        };

        struct alignas(128) CentralBin {
            static constexpr uint32_t kMaxTransferBatches = 16;

            SpinLock      lock;
            SpanHeader   *nonFullHead   = nullptr;
            uint32_t      transferCount = 0;
            TransferBatch transfer[kMaxTransferBatches]{};
        };

        struct SizeClassInfo {
            uint32_t slotSize       = 0;
            uint32_t slotAlign      = 8;
            uint32_t invSlotMul     = 0;
            uint16_t spanCapacity   = 0;
            uint16_t dataBaseOffset = 0;
            uint16_t tlsMaxCount    = 0;
            uint16_t tlsBatchCount  = 0;
        };

        template <typename T>
        struct MetaPool {
            SpinLock lock;
            T       *freeHead = nullptr;
            uint8_t *bumpCur  = nullptr;
            uint8_t *bumpEnd  = nullptr;

            T *Acquire() noexcept;
            void Release(T *item) noexcept;
        };

        void   *AllocSmall(uint32_t cls, uint16_t meta, ThreadHeapState &tls) noexcept;
        void   *AllocMedium(uint32_t cls, uint16_t meta, ThreadHeapState &tls) noexcept;
        void   *AllocLarge(size_t size, size_t alignment, uint16_t meta, ThreadHeapState &tls) noexcept;
        void   *AllocStompGuard(size_t size, size_t alignment, uint16_t meta, ThreadHeapState &tls) noexcept;

        bool RefillTlsBin(uint32_t cls, ThreadHeapState &tls) noexcept;
        void FlushTlsBin(uint32_t cls, ThreadHeapState &tls, uint16_t flushCount, bool bypassTransfer) noexcept;

        SpanHeader *AcquireSmallSpan(uint32_t cls, uint32_t shardHint) noexcept;
        void        ReleaseSmallSpan(SpanHeader *span, uint32_t shardHint) noexcept;
        SpanHeader *AcquireMediumSpan(uint32_t cls, uint32_t shardHint) noexcept;
        void        ReleaseMediumSpan(SpanHeader *span, uint32_t shardHint) noexcept;

        void ReturnObjectsToSpansLocked(CentralBin &bin, uint32_t cls, void *head, uint32_t shardHint) noexcept;
        void UnlinkSpanLocked(CentralBin &bin, SpanHeader *span) noexcept;
        void LinkSpanLocked(CentralBin &bin, SpanHeader *span) noexcept;

        static uint32_t ComputeSlotIndex(const SpanHeader *span, const void *ptr) noexcept;
        static uint16_t ReadSlotMeta(const SpanHeader *span, const void *ptr) noexcept;
        static void     WriteSlotMeta(SpanHeader *span, const void *ptr, uint16_t meta) noexcept;

        std::atomic<uint32_t> initialized{0};
        SpinLock              initLock;
        std::atomic<uint32_t> stompGuardEnabled{0};
        std::atomic<uint64_t> largeLiveBytes{0};

        PageMap   pageMap;
        ChunkPool chunkPool;

        CentralBin bins[kTotalSizeClasses];

        // Small 16 KiB sub-span carve manager (4 spans per 64 KiB chunk).
        SpinLock        smallChunkLock;
        SmallChunkDesc *partialSmallChunksHead = nullptr;

        MetaPool<SmallChunkDesc> smallChunkDescPool;
        MetaPool<SpanHeader>     mediumSpanDescPool;
        MetaPool<LargeAllocDesc> largeDescPool;

        static SizeClassInfo classInfo[kTotalSizeClasses];
        static uint8_t       smallSizeLut[kMaxSmallSize + 1];
    };

} // namespace sky::detail
