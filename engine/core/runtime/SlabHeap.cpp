//
// Created on 2026/12/20.
//

#include "SlabHeap.h"

#include <core/memory/VirtualMemory.h>
#include <core/platform/Platform.h>
#include <core/util/Memory.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace sky::detail {

    namespace {
        constexpr uint32_t kRawClassSizes[kTotalSizeClasses] = {
            // Small (26 classes: 8 .. 2048 B)
            8, 16, 24, 32, 48, 64, 80, 96, 112, 128,
            160, 192, 224, 256, 320, 384, 448, 512, 640, 768,
            896, 1024, 1280, 1536, 1792, 2048,
            // Medium (13 classes: 2560 .. 32768 B)
            2560, 3072, 3584, 4096, 5120, 6144, 8192, 10240,
            12288, 16384, 20480, 24576, 32768
        };

        constexpr uint32_t TrailingZeroAlignment(uint32_t value) noexcept
        {
            return value & (~value + 1u);
        }

        constexpr uint32_t ComputeReciprocalMul32(uint32_t divisor) noexcept
        {
            const uint64_t num = 1ULL << 32u;
            return static_cast<uint32_t>((num + divisor - 1u) / divisor);
        }

        struct IntrusiveNode {
            IntrusiveNode *next = nullptr;
        };
    } // namespace

    SlabHeap::SizeClassInfo SlabHeap::classInfo[kTotalSizeClasses]{};
    uint8_t                    SlabHeap::smallSizeLut[kMaxSmallSize + 1]{};

    template <typename T>
    T *SlabHeap::MetaPool<T>::Acquire() noexcept
    {
        lock.lock();
        if (freeHead != nullptr) {
            T *item  = freeHead;
            freeHead = *reinterpret_cast<T **>(item);
            lock.unlock();
            std::memset(item, 0, sizeof(T));
            return item;
        }
        const size_t stride = Align(sizeof(T), std::max<size_t>(alignof(T), 16));
        if (bumpCur + stride > bumpEnd) {
            constexpr size_t kBlockBytes = 65536;
            void            *mem         = VirtualMemory::Reserve(kBlockBytes, 65536);
            if (mem == nullptr || !VirtualMemory::Commit(mem, kBlockBytes, PageAccess::READ_WRITE)) {
                if (mem != nullptr) {
                    VirtualMemory::Release(mem, kBlockBytes);
                }
                lock.unlock();
                return nullptr;
            }
            bumpCur = static_cast<uint8_t *>(mem);
            bumpEnd = bumpCur + kBlockBytes;
        }
        auto *item = reinterpret_cast<T *>(bumpCur);
        bumpCur += stride;
        lock.unlock();
        std::memset(item, 0, sizeof(T));
        return item;
    }

    template <typename T>
    void SlabHeap::MetaPool<T>::Release(T *item) noexcept
    {
        if (item == nullptr) {
            return;
        }
        lock.lock();
        *reinterpret_cast<T **>(item) = freeHead;
        freeHead                      = item;
        lock.unlock();
    }

    void SlabHeap::Init() noexcept
    {
        if (initialized.load(std::memory_order_acquire) != 0u) [[likely]] {
            return;
        }
        initLock.lock();
        if (initialized.load(std::memory_order_relaxed) == 0u) {
            constexpr size_t kMetaBytesPerSlot = SKY_MEMORY_TRACKING ? sizeof(uint16_t) : 0;
            // Fixed header prefix before flexible slotMeta[] in Small spans.
            constexpr size_t kSmallHeaderPrefix = 64;

            for (uint32_t i = 0; i < kTotalSizeClasses; ++i) {
                auto          &ci        = classInfo[i];
                const uint32_t slotSize  = kRawClassSizes[i];
                ci.slotSize              = slotSize;
                ci.slotAlign             = TrailingZeroAlignment(slotSize);
                ci.invSlotMul            = ComputeReciprocalMul32(slotSize);

                if (i < kNumSmallClasses) {
                    const size_t estCap    = (kSmallSpanBytes - kSmallHeaderPrefix) / (slotSize + kMetaBytesPerSlot);
                    const size_t baseAlign = std::max<size_t>(64, ci.slotAlign);
                    const size_t baseOff   = Align(kSmallHeaderPrefix + estCap * kMetaBytesPerSlot, baseAlign);
                    ci.dataBaseOffset      = static_cast<uint16_t>(baseOff);
                    ci.spanCapacity        = static_cast<uint16_t>((kSmallSpanBytes - baseOff) / slotSize);

                    // Strictly bounds per-thread TLS cache to <= 92 KiB across all 26 small classes.
                    if (slotSize <= 64) {
                        ci.tlsMaxCount   = 32;
                        ci.tlsBatchCount = 16;
                    } else if (slotSize <= 256) {
                        ci.tlsMaxCount   = 16;
                        ci.tlsBatchCount = 8;
                    } else if (slotSize <= 1024) {
                        ci.tlsMaxCount   = 8;
                        ci.tlsBatchCount = 4;
                    } else {
                        ci.tlsMaxCount   = 4;
                        ci.tlsBatchCount = 2;
                    }
                } else {
                    // Medium spans use out-of-line SpanHeader so payload starts at offset 0 of 64 KiB chunk.
                    ci.dataBaseOffset = 0;
                    ci.spanCapacity   = static_cast<uint16_t>(kMediumSpanBytes / slotSize);
                    ci.tlsMaxCount    = 0;
                    ci.tlsBatchCount  = 0;
                }
            }

            uint32_t cls = 0;
            for (size_t sz = 0; sz <= kMaxSmallSize; ++sz) {
                while (cls + 1 < kNumSmallClasses && classInfo[cls].slotSize < sz) {
                    ++cls;
                }
                smallSizeLut[sz] = static_cast<uint8_t>(cls);
            }

            initialized.store(1u, std::memory_order_release);
        }
        initLock.unlock();
    }

    uint32_t SlabHeap::FindSizeClass(size_t size, size_t alignment) noexcept
    {
        if (size == 0) {
            size = 1;
        }
        if (alignment <= 8 && size <= kMaxSmallSize) [[likely]] {
            return smallSizeLut[size];
        }
        if (size > kMaxMediumSize || alignment > kMaxMediumSize) {
            return kTotalSizeClasses;
        }
        const uint32_t reqAlign = static_cast<uint32_t>(std::max<size_t>(alignment, 1));
        uint32_t       startCls = size <= kMaxSmallSize ? smallSizeLut[size] : kNumSmallClasses;
        for (uint32_t cls = startCls; cls < kTotalSizeClasses; ++cls) {
            if (classInfo[cls].slotSize >= size && classInfo[cls].slotAlign >= reqAlign) {
                return cls;
            }
        }
        return kTotalSizeClasses;
    }

    size_t SlabHeap::GetClassSize(uint32_t cls) noexcept
    {
        return cls < kTotalSizeClasses ? classInfo[cls].slotSize : 0;
    }

    uint32_t SlabHeap::ComputeSlotIndex(const SpanHeader *span, const void *ptr) noexcept
    {
        const uintptr_t offset = reinterpret_cast<uintptr_t>(ptr) - reinterpret_cast<uintptr_t>(span->dataBase);
        return static_cast<uint32_t>((static_cast<uint64_t>(offset) * static_cast<uint64_t>(span->invSlotMul)) >> 32u);
    }

    uint16_t SlabHeap::ReadSlotMeta(const SpanHeader *span, const void *ptr) noexcept
    {
#if SKY_MEMORY_TRACKING
        const uint32_t idx = ComputeSlotIndex(span, ptr);
        if (span->spanKind == 1) {
            const auto *table = reinterpret_cast<const uint16_t *>(reinterpret_cast<const uint8_t *>(span) + 64);
            return table[idx];
        }
        return span->slotMeta[idx];
#else
        (void)span;
        (void)ptr;
        return 0;
#endif
    }

    void SlabHeap::WriteSlotMeta(SpanHeader *span, const void *ptr, uint16_t meta) noexcept
    {
#if SKY_MEMORY_TRACKING
        const uint32_t idx = ComputeSlotIndex(span, ptr);
        if (span->spanKind == 1) {
            auto *table = reinterpret_cast<uint16_t *>(reinterpret_cast<uint8_t *>(span) + 64);
            table[idx]  = meta;
            return;
        }
        span->slotMeta[idx] = meta;
#else
        (void)span;
        (void)ptr;
        (void)meta;
#endif
    }

    void SlabHeap::LinkSpanLocked(CentralBin &bin, SpanHeader *span) noexcept
    {
        if (span->inBinList != 0u) {
            return;
        }
        span->prev = nullptr;
        span->next = bin.nonFullHead;
        if (bin.nonFullHead != nullptr) {
            bin.nonFullHead->prev = span;
        }
        bin.nonFullHead = span;
        span->inBinList = 1u;
    }

    void SlabHeap::UnlinkSpanLocked(CentralBin &bin, SpanHeader *span) noexcept
    {
        if (span->inBinList == 0u) {
            return;
        }
        if (span->prev != nullptr) {
            span->prev->next = span->next;
        } else {
            bin.nonFullHead = span->next;
        }
        if (span->next != nullptr) {
            span->next->prev = span->prev;
        }
        span->prev      = nullptr;
        span->next      = nullptr;
        span->inBinList = 0u;
    }

    SlabHeap::SpanHeader *SlabHeap::AcquireSmallSpan(uint32_t cls, uint32_t shardHint) noexcept
    {
        void   *spanAddr = nullptr;
        uint8_t subIndex = 0;

        smallChunkLock.lock();
        SmallChunkDesc *chunkDesc = partialSmallChunksHead;
        if (chunkDesc != nullptr) {
            for (uint8_t i = 0; i < 4; ++i) {
                if ((chunkDesc->freeMask & (1u << i)) != 0u) {
                    subIndex = i;
                    chunkDesc->freeMask &= static_cast<uint8_t>(~(1u << i));
                    ++chunkDesc->activeSpans;
                    spanAddr = static_cast<uint8_t *>(chunkDesc->chunkBase) + static_cast<size_t>(i) * kSmallSpanBytes;
                    if (chunkDesc->freeMask == 0u) {
                        partialSmallChunksHead = chunkDesc->nextFree;
                        chunkDesc->nextFree    = nullptr;
                    }
                    break;
                }
            }
        }
        smallChunkLock.unlock();

        if (spanAddr == nullptr) {
            void *chunk = chunkPool.Acquire(ChunkPool::kChunk64K, shardHint);
            if (chunk == nullptr) {
                return nullptr;
            }
            SmallChunkDesc *desc = smallChunkDescPool.Acquire();
            if (desc == nullptr) {
                chunkPool.Release(chunk, ChunkPool::kChunk64K, shardHint);
                return nullptr;
            }
            desc->chunkBase   = chunk;
            desc->activeSpans = 1;
            desc->freeMask    = 0x0E; // slot 0 taken, slots 1..3 free
            subIndex          = 0;
            spanAddr          = chunk;

            if (!pageMap.Set(chunk, PackPageEntry(PageKind::SmallChunk, desc))) {
                smallChunkDescPool.Release(desc);
                chunkPool.Release(chunk, ChunkPool::kChunk64K, shardHint);
                return nullptr;
            }

            smallChunkLock.lock();
            desc->nextFree         = partialSmallChunksHead;
            partialSmallChunksHead = desc;
            smallChunkLock.unlock();
        }

        const auto &ci      = classInfo[cls];
        auto       *span    = static_cast<SpanHeader *>(spanAddr);
        span->next          = nullptr;
        span->prev          = nullptr;
        span->dataBase      = static_cast<uint8_t *>(spanAddr) + ci.dataBaseOffset;
        span->slotSize      = ci.slotSize;
        span->invSlotMul    = ci.invSlotMul;
        span->capacity      = ci.spanCapacity;
        span->inUseCount    = 0;
        span->sizeClass     = static_cast<uint8_t>(cls);
        span->spanKind      = 1;
        span->spanSubIndex  = subIndex;
        span->inBinList     = 0;

        // Build intrusive freelist over all slots inside the 16 KiB span.
        IntrusiveNode *head = nullptr;
        uint8_t       *base = span->dataBase;
        for (int i = static_cast<int>(span->capacity) - 1; i >= 0; --i) {
            auto *node = reinterpret_cast<IntrusiveNode *>(base + static_cast<size_t>(i) * span->slotSize);
            node->next = head;
            head       = node;
        }
        span->freeList = head;
        return span;
    }

    void SlabHeap::ReleaseSmallSpan(SpanHeader *span, uint32_t shardHint) noexcept
    {
        const uint64_t entry = pageMap.Get(span);
        SKY_ASSERT(UnpackPageKind(entry) == PageKind::SmallChunk);
        auto *desc = static_cast<SmallChunkDesc *>(UnpackPageDesc(entry));

        void *chunkToRelease = nullptr;
        smallChunkLock.lock();
        const bool wasFull = desc->freeMask == 0u;
        desc->freeMask |= static_cast<uint8_t>(1u << span->spanSubIndex);
        --desc->activeSpans;

        if (desc->activeSpans == 0u) {
            // Unlink from partialSmallChunksHead if currently linked.
            if (!wasFull) {
                SmallChunkDesc **cur = &partialSmallChunksHead;
                while (*cur != nullptr) {
                    if (*cur == desc) {
                        *cur = desc->nextFree;
                        break;
                    }
                    cur = &((*cur)->nextFree);
                }
            }
            desc->nextFree = nullptr;
            chunkToRelease = desc->chunkBase;
        } else if (wasFull) {
            desc->nextFree         = partialSmallChunksHead;
            partialSmallChunksHead = desc;
        }
        smallChunkLock.unlock();

        if (chunkToRelease != nullptr) {
            pageMap.Clear(chunkToRelease);
            smallChunkDescPool.Release(desc);
            chunkPool.Release(chunkToRelease, ChunkPool::kChunk64K, shardHint);
        }
    }

    SlabHeap::SpanHeader *SlabHeap::AcquireMediumSpan(uint32_t cls, uint32_t shardHint) noexcept
    {
        void *chunk = chunkPool.Acquire(ChunkPool::kChunk64K, shardHint);
        if (chunk == nullptr) {
            return nullptr;
        }
        SpanHeader *span = mediumSpanDescPool.Acquire();
        if (span == nullptr) {
            chunkPool.Release(chunk, ChunkPool::kChunk64K, shardHint);
            return nullptr;
        }

        const auto &ci   = classInfo[cls];
        span->dataBase   = static_cast<uint8_t *>(chunk);
        span->slotSize   = ci.slotSize;
        span->invSlotMul = ci.invSlotMul;
        span->capacity   = ci.spanCapacity;
        span->inUseCount = 0;
        span->sizeClass  = static_cast<uint8_t>(cls);
        span->spanKind   = 2;
        span->inBinList  = 0;

        IntrusiveNode *head = nullptr;
        for (int i = static_cast<int>(span->capacity) - 1; i >= 0; --i) {
            auto *node = reinterpret_cast<IntrusiveNode *>(span->dataBase + static_cast<size_t>(i) * span->slotSize);
            node->next = head;
            head       = node;
        }
        span->freeList = head;

        if (!pageMap.Set(chunk, PackPageEntry(PageKind::MediumSpan, span))) {
            mediumSpanDescPool.Release(span);
            chunkPool.Release(chunk, ChunkPool::kChunk64K, shardHint);
            return nullptr;
        }
        return span;
    }

    void SlabHeap::ReleaseMediumSpan(SpanHeader *span, uint32_t shardHint) noexcept
    {
        void *chunk = span->dataBase;
        pageMap.Clear(chunk);
        mediumSpanDescPool.Release(span);
        chunkPool.Release(chunk, ChunkPool::kChunk64K, shardHint);
    }

    bool SlabHeap::RefillTlsBin(uint32_t cls, ThreadHeapState &tls) noexcept
    {
        auto          &bin   = bins[cls];
        const uint16_t batch = classInfo[cls].tlsBatchCount;
        void          *head  = nullptr;
        uint16_t       got   = 0;

        bin.lock.lock();
        if (bin.transferCount > 0u) {
            --bin.transferCount;
            head = bin.transfer[bin.transferCount].head;
            got  = bin.transfer[bin.transferCount].count;
            bin.lock.unlock();
        } else {
            SpanHeader *span = bin.nonFullHead;
            if (span == nullptr) {
                bin.lock.unlock();
                span = AcquireSmallSpan(cls, tls.slotId);
                if (span == nullptr) {
                    return false;
                }
                bin.lock.lock();
                LinkSpanLocked(bin, span);
            }

            while (got < batch && span != nullptr) {
                auto *node = static_cast<IntrusiveNode *>(span->freeList);
                if (node == nullptr) {
                    SpanHeader *nextSpan = span->next;
                    UnlinkSpanLocked(bin, span);
                    span = nextSpan;
                    continue;
                }
                span->freeList = node->next;
                ++span->inUseCount;
                node->next = static_cast<IntrusiveNode *>(head);
                head       = node;
                ++got;
                if (span->freeList == nullptr) {
                    SpanHeader *nextSpan = span->next;
                    UnlinkSpanLocked(bin, span);
                    span = nextSpan;
                }
            }
            bin.lock.unlock();
        }

        if (got == 0u) {
            return false;
        }

        auto &tbin = tls.smallBins[cls];
        if (tbin.head == nullptr) {
            tbin.head  = head;
            tbin.count = got;
        } else {
            auto *tail = static_cast<IntrusiveNode *>(head);
            while (tail->next != nullptr) {
                tail = tail->next;
            }
            tail->next = static_cast<IntrusiveNode *>(tbin.head);
            tbin.head  = head;
            tbin.count = static_cast<uint16_t>(tbin.count + got);
        }
        return true;
    }

    void SlabHeap::ReturnObjectsToSpansLocked(CentralBin &bin, uint32_t /*cls*/, void *head, uint32_t shardHint) noexcept
    {
        SpanHeader *emptySpans = nullptr;
        auto       *cur        = static_cast<IntrusiveNode *>(head);
        while (cur != nullptr) {
            IntrusiveNode *next = cur->next;
            auto          *span = reinterpret_cast<SpanHeader *>(reinterpret_cast<uintptr_t>(cur) & ~(kSmallSpanBytes - 1u));

            const bool wasEmptyFreeList = span->freeList == nullptr;
            cur->next                   = static_cast<IntrusiveNode *>(span->freeList);
            span->freeList              = cur;
            --span->inUseCount;

            if (span->inUseCount == 0u) {
                UnlinkSpanLocked(bin, span);
                span->next = emptySpans;
                emptySpans = span;
            } else if (wasEmptyFreeList) {
                LinkSpanLocked(bin, span);
            }
            cur = next;
        }

        // Release completely empty spans outside CentralBin lock to preserve strict lock hierarchy.
        bin.lock.unlock();
        while (emptySpans != nullptr) {
            SpanHeader *next = emptySpans->next;
            emptySpans->next = nullptr;
            ReleaseSmallSpan(emptySpans, shardHint);
            emptySpans = next;
        }
    }

    void SlabHeap::FlushTlsBin(uint32_t cls, ThreadHeapState &tls, uint16_t flushCount, bool bypassTransfer) noexcept
    {
        auto &tbin = tls.smallBins[cls];
        if (tbin.head == nullptr || flushCount == 0u) {
            return;
        }
        if (flushCount > tbin.count) {
            flushCount = tbin.count;
        }

        auto          *batchHead = static_cast<IntrusiveNode *>(tbin.head);
        IntrusiveNode *tail      = batchHead;
        for (uint16_t i = 1; i < flushCount && tail->next != nullptr; ++i) {
            tail = tail->next;
        }
        tbin.head  = tail->next;
        tbin.count = static_cast<uint16_t>(tbin.count - flushCount);
        tail->next = nullptr;

        auto &bin = bins[cls];
        bin.lock.lock();
        if (!bypassTransfer && bin.transferCount < CentralBin::kMaxTransferBatches) {
            bin.transfer[bin.transferCount] = TransferBatch{batchHead, flushCount};
            ++bin.transferCount;
            bin.lock.unlock();
            return;
        }
        ReturnObjectsToSpansLocked(bin, cls, batchHead, tls.slotId);
    }

    void *SlabHeap::AllocSmall(uint32_t cls, uint16_t meta, ThreadHeapState &tls) noexcept
    {
        auto &tbin = tls.smallBins[cls];
        if (tbin.head == nullptr) [[unlikely]] {
            if (!RefillTlsBin(cls, tls)) {
                return nullptr;
            }
        }
        auto *node = static_cast<IntrusiveNode *>(tbin.head);
        tbin.head  = node->next;
        --tbin.count;

#if SKY_MEMORY_TRACKING
        auto *span = reinterpret_cast<SpanHeader *>(reinterpret_cast<uintptr_t>(node) & ~(kSmallSpanBytes - 1u));
        WriteSlotMeta(span, node, meta);
        if (tls.statShard != nullptr) {
            tls.statShard->Credit(meta, classInfo[cls].slotSize);
        }
#else
        (void)meta;
#endif
        return node;
    }

    void *SlabHeap::AllocMedium(uint32_t cls, uint16_t meta, ThreadHeapState &tls) noexcept
    {
        auto &bin  = bins[cls];
        void *ptr  = nullptr;

        bin.lock.lock();
        SpanHeader *span = bin.nonFullHead;
        if (span == nullptr) {
            bin.lock.unlock();
            span = AcquireMediumSpan(cls, tls.slotId);
            if (span == nullptr) {
                return nullptr;
            }
            bin.lock.lock();
            LinkSpanLocked(bin, span);
        }

        auto *node     = static_cast<IntrusiveNode *>(span->freeList);
        span->freeList = node->next;
        ++span->inUseCount;
        ptr = node;
        if (span->freeList == nullptr) {
            UnlinkSpanLocked(bin, span);
        }
#if SKY_MEMORY_TRACKING
        WriteSlotMeta(span, ptr, meta);
#endif
        bin.lock.unlock();

#if SKY_MEMORY_TRACKING
        if (tls.statShard != nullptr) {
            tls.statShard->Credit(meta, classInfo[cls].slotSize);
        }
#else
        (void)meta;
#endif
        return ptr;
    }

    void *SlabHeap::AllocLarge(size_t size, size_t alignment, uint16_t meta, ThreadHeapState &tls) noexcept
    {
        const auto   info         = VirtualMemory::QuerySystemInfo();
        const size_t pageSize     = static_cast<size_t>(info.pageSize);
        const size_t alignBytes   = std::max<size_t>(alignment, 65536);
        const size_t commitSize   = Align(std::max<size_t>(size, 1), pageSize);
        const size_t reserveBytes = Align<size_t>(commitSize, 65536u);
        if (commitSize < size || reserveBytes < commitSize) {
            return nullptr;
        }

        // Reserve at 64 KiB granularity so distinct large blocks never share one PageMap slot.
        void *base = VirtualMemory::Reserve(reserveBytes, alignBytes);
        if (base == nullptr) {
            return nullptr;
        }
        if (!VirtualMemory::Commit(base, commitSize, PageAccess::READ_WRITE)) {
            VirtualMemory::Release(base, reserveBytes);
            return nullptr;
        }

        LargeAllocDesc *desc = largeDescPool.Acquire();
        if (desc == nullptr) {
            VirtualMemory::Release(base, reserveBytes);
            return nullptr;
        }
        desc->reserveBase   = base;
        desc->userPtr       = base;
        desc->reserveBytes  = reserveBytes;
        desc->committedSize = commitSize;
        desc->allocMeta     = meta;
        desc->isStompGuard  = 0;

        if (!pageMap.Set(base, PackPageEntry(PageKind::LargeAlloc, desc))) {
            largeDescPool.Release(desc);
            VirtualMemory::Release(base, reserveBytes);
            return nullptr;
        }

        largeLiveBytes.fetch_add(commitSize, std::memory_order_relaxed);
#if SKY_MEMORY_TRACKING
        if (tls.statShard != nullptr) {
            tls.statShard->Credit(meta, commitSize);
        }
#else
        (void)tls;
#endif
        return base;
    }

    void *SlabHeap::AllocStompGuard(size_t size, size_t alignment, uint16_t meta, ThreadHeapState &tls) noexcept
    {
        const auto   info        = VirtualMemory::QuerySystemInfo();
        const size_t pageSize    = static_cast<size_t>(info.pageSize);
        const size_t effectiveSz = std::max<size_t>(size, 1u);
        const size_t reqAlign    = std::max<size_t>(alignment, 1u);
        if (pageSize == 0u || effectiveSz > SIZE_MAX - (pageSize - 1u)) {
            return nullptr;
        }
        const size_t dataBytes = Align(effectiveSz, pageSize);
        if (dataBytes > SIZE_MAX - pageSize) {
            return nullptr;
        }
        const size_t rawReserve = dataBytes + pageSize;
        if (rawReserve > SIZE_MAX - (65536u - 1u)) {
            return nullptr;
        }
        const size_t reserveBytes = Align<size_t>(rawReserve, 65536u);
        const size_t reserveAlign = std::max<size_t>(reqAlign, 65536u);

        void *base = VirtualMemory::Reserve(reserveBytes, reserveAlign);
        if (base == nullptr) {
            return nullptr;
        }
        if (!VirtualMemory::Commit(base, dataBytes, PageAccess::READ_WRITE)) {
            VirtualMemory::Release(base, reserveBytes);
            return nullptr;
        }

        // Right-align userPtr immediately before the trailing PageAccess::NONE guard page.
        const uintptr_t guardAddr = reinterpret_cast<uintptr_t>(base) + dataBytes;
        const uintptr_t userAddr  = (guardAddr - effectiveSz) & ~(static_cast<uintptr_t>(reqAlign) - 1u);
        void           *userPtr   = reinterpret_cast<void *>(userAddr);

        LargeAllocDesc *desc = largeDescPool.Acquire();
        if (desc == nullptr) {
            VirtualMemory::Release(base, reserveBytes);
            return nullptr;
        }
        desc->reserveBase   = base;
        desc->userPtr       = userPtr;
        desc->reserveBytes  = reserveBytes;
        desc->committedSize = dataBytes;
        desc->allocMeta     = meta;
        desc->isStompGuard  = 1;

        if (!pageMap.Set(userPtr, PackPageEntry(PageKind::LargeAlloc, desc))) {
            largeDescPool.Release(desc);
            VirtualMemory::Release(base, reserveBytes);
            return nullptr;
        }

        largeLiveBytes.fetch_add(dataBytes, std::memory_order_relaxed);
#if SKY_MEMORY_TRACKING
        if (tls.statShard != nullptr) {
            tls.statShard->Credit(meta, dataBytes);
        }
#else
        (void)tls;
#endif
        return userPtr;
    }

    void *SlabHeap::Alloc(size_t size, size_t alignment, uint8_t moduleId, uint8_t tagId, ThreadHeapState &tls) noexcept
    {
        Init();
        if (alignment == 0) {
            alignment = 8;
        }
        if ((alignment & (alignment - 1)) != 0) {
            return nullptr;
        }

        const uint16_t meta = PackAllocMeta(moduleId, tagId);
        if (stompGuardEnabled.load(std::memory_order_acquire) != 0u) [[unlikely]] {
            return AllocStompGuard(size, alignment, meta, tls);
        }

        const uint32_t cls = FindSizeClass(size, alignment);
        if (cls < kNumSmallClasses) [[likely]] {
            return AllocSmall(cls, meta, tls);
        }
        if (cls < kTotalSizeClasses) {
            return AllocMedium(cls, meta, tls);
        }
        return AllocLarge(size, alignment, meta, tls);
    }

    void SlabHeap::Free(void *ptr, ThreadHeapState &tls) noexcept
    {
        if (ptr == nullptr) {
            return;
        }
        const uint64_t entry = pageMap.Get(ptr);
        const PageKind kind  = UnpackPageKind(entry);

        if (kind == PageKind::SmallChunk) [[likely]] {
            auto          *span     = reinterpret_cast<SpanHeader *>(reinterpret_cast<uintptr_t>(ptr) & ~(kSmallSpanBytes - 1u));
            const uint32_t cls      = span->sizeClass;
            const uint32_t slotSize = span->slotSize;

#if SKY_MEMORY_TRACKING
            if (tls.statShard != nullptr) {
                const uint16_t ownerMeta = ReadSlotMeta(span, ptr);
                tls.statShard->Debit(ownerMeta, slotSize);
            }
#else
            (void)slotSize;
#endif
            auto &tbin = tls.smallBins[cls];
            auto *node = static_cast<IntrusiveNode *>(ptr);
            node->next = static_cast<IntrusiveNode *>(tbin.head);
            tbin.head  = node;
            ++tbin.count;
            if (tbin.count > classInfo[cls].tlsMaxCount) [[unlikely]] {
                FlushTlsBin(cls, tls, classInfo[cls].tlsBatchCount, false);
            }
            return;
        }

        if (kind == PageKind::MediumSpan) {
            auto          *span     = static_cast<SpanHeader *>(UnpackPageDesc(entry));
            const uint32_t cls      = span->sizeClass;
            const uint32_t slotSize = span->slotSize;

#if SKY_MEMORY_TRACKING
            if (tls.statShard != nullptr) {
                const uint16_t ownerMeta = ReadSlotMeta(span, ptr);
                tls.statShard->Debit(ownerMeta, slotSize);
            }
#else
            (void)slotSize;
#endif

            auto &bin         = bins[cls];
            bool  releaseSpan = false;
            bin.lock.lock();
            const bool wasFull = span->freeList == nullptr;
            auto      *node    = static_cast<IntrusiveNode *>(ptr);
            node->next         = static_cast<IntrusiveNode *>(span->freeList);
            span->freeList     = node;
            --span->inUseCount;

            if (span->inUseCount == 0u) {
                UnlinkSpanLocked(bin, span);
                releaseSpan = true;
            } else if (wasFull) {
                LinkSpanLocked(bin, span);
            }
            bin.lock.unlock();

            if (releaseSpan) {
                ReleaseMediumSpan(span, tls.slotId);
            }
            return;
        }

        if (kind == PageKind::LargeAlloc) {
            auto *desc = static_cast<LargeAllocDesc *>(UnpackPageDesc(entry));
            SKY_ASSERT(desc != nullptr && desc->userPtr == ptr);
            const size_t   committedSize = desc->committedSize;
            const size_t   reserveBytes  = desc->reserveBytes;
            void          *reserveBase   = desc->reserveBase;
            const uint16_t ownerMeta     = desc->allocMeta;

            pageMap.Clear(ptr);
            largeDescPool.Release(desc);
            largeLiveBytes.fetch_sub(committedSize, std::memory_order_relaxed);
#if SKY_MEMORY_TRACKING
            if (tls.statShard != nullptr) {
                tls.statShard->Debit(ownerMeta, committedSize);
            }
#else
            (void)ownerMeta;
#endif
            VirtualMemory::Decommit(reserveBase, committedSize);
            VirtualMemory::Release(reserveBase, reserveBytes);
            return;
        }

        // Foreign CRT pointer (e.g., allocated in msvcp140/libc++_shared/third-party DLL): forward to std::free.
        std::free(ptr);
    }

    size_t SlabHeap::UsableSize(const void *ptr) const noexcept
    {
        if (ptr == nullptr) {
            return 0;
        }
        const uint64_t entry = pageMap.Get(ptr);
        const PageKind kind  = UnpackPageKind(entry);
        if (kind == PageKind::SmallChunk) {
            const auto *span = reinterpret_cast<const SpanHeader *>(reinterpret_cast<uintptr_t>(ptr) & ~(kSmallSpanBytes - 1u));
            return span->slotSize;
        }
        if (kind == PageKind::MediumSpan) {
            const auto *span = static_cast<const SpanHeader *>(UnpackPageDesc(entry));
            return span->slotSize;
        }
        if (kind == PageKind::LargeAlloc) {
            const auto *desc = static_cast<const LargeAllocDesc *>(UnpackPageDesc(entry));
            if (desc->isStompGuard != 0u) {
                const uintptr_t guardAddr = reinterpret_cast<uintptr_t>(desc->reserveBase) + desc->committedSize;
                return static_cast<size_t>(guardAddr - reinterpret_cast<uintptr_t>(desc->userPtr));
            }
            return desc->committedSize;
        }
        return 0;
    }

    void *SlabHeap::Realloc(void *ptr, size_t newSize, size_t alignment, uint8_t moduleId, uint8_t tagId, ThreadHeapState &tls) noexcept
    {
        if (alignment != 0u && (alignment & (alignment - 1u)) != 0u) {
            return nullptr;
        }
        if (ptr == nullptr) {
            return Alloc(newSize, alignment, moduleId, tagId, tls);
        }
        if (newSize == 0) {
            Free(ptr, tls);
            return nullptr;
        }

        const size_t effectiveAlign = alignment == 0 ? 8 : alignment;
        const size_t oldSize        = UsableSize(ptr);
        const bool   alignedOk      = (reinterpret_cast<uintptr_t>(ptr) & (effectiveAlign - 1u)) == 0u;
        if (alignedOk && newSize <= oldSize && newSize >= (oldSize / 2u) && stompGuardEnabled.load(std::memory_order_acquire) == 0u) {
            return ptr;
        }

        void *newPtr = Alloc(newSize, effectiveAlign, moduleId, tagId, tls);
        if (newPtr == nullptr) {
            return nullptr;
        }
        const size_t copyBytes = std::min(oldSize, newSize);
        if (copyBytes > 0) {
            std::memcpy(newPtr, ptr, copyBytes);
        }
        Free(ptr, tls);
        return newPtr;
    }

    void SlabHeap::FlushThreadCache(ThreadHeapState &tls) noexcept
    {
        for (uint32_t cls = 0; cls < kNumSmallClasses; ++cls) {
            if (tls.smallBins[cls].count > 0u) {
                FlushTlsBin(cls, tls, tls.smallBins[cls].count, true);
            }
        }
    }

    uint64_t SlabHeap::Trim(SkyMemPressureLevel level) noexcept
    {
        if (level >= SKY_MEM_PRESSURE_HIGH) {
            // Drain all Small transfer caches back into spans so empty 64 KiB chunks return to ChunkPool.
            for (uint32_t cls = 0; cls < kNumSmallClasses; ++cls) {
                auto &bin = bins[cls];
                for (;;) {
                    bin.lock.lock();
                    if (bin.transferCount == 0u) {
                        bin.lock.unlock();
                        break;
                    }
                    --bin.transferCount;
                    void *head = bin.transfer[bin.transferCount].head;
                    ReturnObjectsToSpansLocked(bin, cls, head, cls);
                }
            }
        }
        return chunkPool.Trim(level);
    }

} // namespace sky::detail
