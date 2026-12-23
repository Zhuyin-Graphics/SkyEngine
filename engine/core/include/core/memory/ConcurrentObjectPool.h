//
// Created on 2026/12/20.
//

#pragma once

#include <core/memory/Memory.h>
#include <core/memory/MemorySanitizer.h>
#include <core/platform/Platform.h>
#include <core/template/SpinLock.h>
#include <core/util/Memory.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>

namespace sky {

    // Concurrent fixed-size object pool built on 64 KiB aligned slabs from ChunkPool.
    // Same-thread alloc/free is zero-atomic; cross-thread free uses ABA-free MPSC exchange.
    template <typename T>
    class ConcurrentObjectPool {
    public:
        static constexpr size_t kSlabBytes   = SKY_MEM_CHUNK_64K;
        static constexpr size_t kSlotAlign   = alignof(T) > alignof(void *) ? alignof(T) : alignof(void *);
        static constexpr size_t kRawSlotSize = sizeof(T) > sizeof(void *) ? sizeof(T) : sizeof(void *);
        static constexpr size_t kSlotStride  = ((kRawSlotSize + kSlotAlign - 1u) & ~(kSlotAlign - 1u));

        static_assert(kSlotStride <= (kSlabBytes / 2u), "ConcurrentObjectPool<T>: T is too large for 64 KiB slab");

        explicit ConcurrentObjectPool(MemoryTag inTag = MemoryTag::Core) noexcept
            : tag(inTag)
        {
#if SKY_USE_CUSTOM_MEMORY
            detachHookId = SkyMem_RegisterThreadDetachHook(&OnThreadDetachTrampoline, this);
#endif
        }

        ~ConcurrentObjectPool() noexcept
        {
#if SKY_USE_CUSTOM_MEMORY
            if (detachHookId != 0u) {
                SkyMem_UnregisterThreadDetachHook(detachHookId);
                detachHookId = 0u;
            }

            // Release all thread buckets and slabs back to ChunkPool.
            registryLock.lock();
            for (auto &slot : fastBuckets) {
                slot.store(nullptr, std::memory_order_relaxed);
            }
            ThreadBucket *bucket = allBucketsHead;
            allBucketsHead       = nullptr;
            freeBucketsHead      = nullptr;
            registryLock.unlock();

            while (bucket != nullptr) {
                ThreadBucket *nextBucket = bucket->nextAll;
                SlabHeader   *slab       = bucket->slabsHead;
                while (slab != nullptr) {
                    SlabHeader *nextSlab = slab->nextLocal;
                    ReleaseSlabToChunkPool(slab);
                    slab = nextSlab;
                }
                MemoryManager::Free(bucket);
                bucket = nextBucket;
            }

            orphanLock.lock();
            SlabHeader *orphan = orphanHead;
            orphanHead         = nullptr;
            orphanLock.unlock();

            while (orphan != nullptr) {
                SlabHeader *nextOrphan = orphan->nextOrphan;
                ReleaseSlabToChunkPool(orphan);
                orphan = nextOrphan;
            }
#endif
        }

        ConcurrentObjectPool(const ConcurrentObjectPool &)            = delete;
        ConcurrentObjectPool &operator=(const ConcurrentObjectPool &) = delete;

        void *AllocateRaw() noexcept
        {
#if SKY_USE_CUSTOM_MEMORY
            const uint32_t tid    = SkyMem_GetThreadSlotId();
            ThreadBucket  *bucket = GetOrCreateBucket(tid);
            if (bucket == nullptr) [[unlikely]] {
                return nullptr;
            }

            if (SlabHeader *active = bucket->activeSlab; active != nullptr) [[likely]] {
                if (void *ptr = PopSlot(active); ptr != nullptr) [[likely]] {
                    return ptr;
                }
            }

            return AllocateSlow(bucket, tid);
#else
            return MemoryManager::Alloc(sizeof(T), alignof(T), tag);
#endif
        }

        void DeallocateRaw(void *ptr) noexcept
        {
            if (ptr == nullptr) {
                return;
            }
#if SKY_USE_CUSTOM_MEMORY
            auto          *slab = reinterpret_cast<SlabHeader *>(reinterpret_cast<uintptr_t>(ptr) & ~(kSlabBytes - 1u));
            const uint32_t tid  = SkyMem_GetThreadSlotId();

            if (slab->ownerThreadId.load(std::memory_order_acquire) == tid) [[likely]] {
                auto *node      = static_cast<FreeNode *>(ptr);
                node->next      = static_cast<FreeNode *>(slab->localFree);
                slab->localFree = node;
                --slab->allocatedCount;
                SKY_ASAN_POISON(ptr, kSlotStride);

                ThreadBucket *bucket = slab->ownerBucket;
                if (slab->allocatedCount == 0u && bucket != nullptr && bucket->slabCount > 1u) [[unlikely]] {
                    if (HarvestRemoteSlots(slab) == 0u && slab->allocatedCount == 0u) {
                        UnlinkLocalSlab(bucket, slab);
                        ReleaseSlabToChunkPool(slab);
                        return;
                    }
                }
                if (bucket != nullptr) {
                    bucket->activeSlab = slab;
                }
                return;
            }

            // Cross-thread free: poison payload before CAS publish because owner may immediately reclaim the slab.
            if constexpr (kSlotStride > sizeof(void *)) {
                SKY_ASAN_POISON(static_cast<uint8_t *>(ptr) + sizeof(void *), kSlotStride - sizeof(void *));
            }
            auto *node = static_cast<FreeNode *>(ptr);
            void *head = slab->remoteFree.load(std::memory_order_relaxed);
            do {
                node->next = static_cast<FreeNode *>(head);
            } while (!slab->remoteFree.compare_exchange_weak(head, node, std::memory_order_release, std::memory_order_relaxed));
#else
            MemoryManager::Free(ptr);
#endif
        }

        template <typename... Args>
        T *Allocate(Args &&...args)
        {
            void *raw = AllocateRaw();
            if (raw == nullptr) {
                return nullptr;
            }
            return new (raw) T(std::forward<Args>(args)...);
        }

        void Free(T *obj) noexcept
        {
            if (obj == nullptr) {
                return;
            }
            obj->~T();
            DeallocateRaw(obj);
        }

        // Reclaims completely empty orphaned slabs back to ChunkPool.
        uint32_t TrimOrphans() noexcept
        {
#if SKY_USE_CUSTOM_MEMORY
            SlabHeader *toFree = nullptr;
            uint32_t    freed  = 0;

            orphanLock.lock();
            SlabHeader **cur = &orphanHead;
            while (*cur != nullptr) {
                SlabHeader *slab = *cur;
                HarvestRemoteSlots(slab);
                if (slab->allocatedCount == 0u) {
                    *cur             = slab->nextOrphan;
                    slab->nextOrphan = toFree;
                    toFree           = slab;
                    ++freed;
                } else {
                    cur = &((*cur)->nextOrphan);
                }
            }
            orphanLock.unlock();

            while (toFree != nullptr) {
                SlabHeader *next = toFree->nextOrphan;
                ReleaseSlabToChunkPool(toFree);
                toFree = next;
            }
            return freed;
#else
            return 0u;
#endif
        }

        uint32_t GetActiveSlabCount() const noexcept
        {
#if SKY_USE_CUSTOM_MEMORY
            return activeSlabCount.load(std::memory_order_relaxed);
#else
            return 0u;
#endif
        }

    private:
#if SKY_USE_CUSTOM_MEMORY
        static constexpr uint32_t kFastBucketMask = 127u;

        struct FreeNode {
            FreeNode *next = nullptr;
        };

        struct ThreadBucket;

        struct alignas(64) SlabHeader {
            std::atomic<uint32_t> ownerThreadId{0};
            ThreadBucket         *ownerBucket    = nullptr;
            SlabHeader           *nextLocal      = nullptr;
            SlabHeader           *prevLocal      = nullptr;
            SlabHeader           *nextOrphan     = nullptr;
            void                 *localFree      = nullptr;
            std::atomic<void *>   remoteFree{nullptr};
            uint32_t              capacity       = 0;
            uint32_t              bumpCount      = 0;
            uint32_t              allocatedCount = 0;
        };

        struct alignas(64) ThreadBucket {
            std::atomic<uint32_t> ownerThreadId{0};
            ThreadBucket         *nextAll    = nullptr;
            ThreadBucket         *nextFree   = nullptr;
            SlabHeader           *slabsHead  = nullptr;
            SlabHeader           *activeSlab = nullptr;
            uint32_t              slabCount  = 0;
        };

        static constexpr size_t   kDataBaseOffset = ((sizeof(SlabHeader) + kSlotAlign - 1u) & ~(kSlotAlign - 1u));
        static constexpr uint32_t kSlabCapacity   = static_cast<uint32_t>((kSlabBytes - kDataBaseOffset) / kSlotStride);

        static void OnThreadDetachTrampoline(void *userData)
        {
            auto *self = static_cast<ConcurrentObjectPool<T> *>(userData);
            if (self != nullptr) {
                self->OnThreadDetach(SkyMem_GetThreadSlotId());
            }
        }

        ThreadBucket *GetOrCreateBucket(uint32_t tid) noexcept
        {
            auto *fast = fastBuckets[tid & kFastBucketMask].load(std::memory_order_acquire);
            if (fast != nullptr && fast->ownerThreadId.load(std::memory_order_acquire) == tid) [[likely]] {
                return fast;
            }

            registryLock.lock();
            for (ThreadBucket *cur = allBucketsHead; cur != nullptr; cur = cur->nextAll) {
                if (cur->ownerThreadId.load(std::memory_order_relaxed) == tid) {
                    fastBuckets[tid & kFastBucketMask].store(cur, std::memory_order_release);
                    registryLock.unlock();
                    return cur;
                }
            }

            ThreadBucket *bucket = freeBucketsHead;
            if (bucket != nullptr) {
                freeBucketsHead  = bucket->nextFree;
                bucket->nextFree = nullptr;
            } else {
                void *raw = MemoryManager::Alloc(sizeof(ThreadBucket), alignof(ThreadBucket), tag);
                if (raw == nullptr) {
                    registryLock.unlock();
                    return nullptr;
                }
                bucket          = new (raw) ThreadBucket();
                bucket->nextAll = allBucketsHead;
                allBucketsHead  = bucket;
            }

            bucket->slabsHead  = nullptr;
            bucket->activeSlab = nullptr;
            bucket->slabCount  = 0u;
            bucket->ownerThreadId.store(tid, std::memory_order_release);
            fastBuckets[tid & kFastBucketMask].store(bucket, std::memory_order_release);
            registryLock.unlock();
            return bucket;
        }

        static bool HasFreeSlot(const SlabHeader *slab) noexcept
        {
            return slab->localFree != nullptr || slab->bumpCount < slab->capacity;
        }

        static void *PopSlot(SlabHeader *slab) noexcept
        {
            void *head = slab->localFree;
            if (head == nullptr && slab->remoteFree.load(std::memory_order_relaxed) != nullptr) {
                HarvestRemoteSlots(slab);
                head = slab->localFree;
            }
            if (head != nullptr) [[likely]] {
                SKY_ASAN_UNPOISON(head, kSlotStride);
                auto *node      = static_cast<FreeNode *>(head);
                slab->localFree = node->next;
                ++slab->allocatedCount;
                return head;
            }
            if (slab->bumpCount < slab->capacity) {
                uint8_t *base = reinterpret_cast<uint8_t *>(slab) + kDataBaseOffset;
                void    *slot = base + static_cast<size_t>(slab->bumpCount) * kSlotStride;
                ++slab->bumpCount;
                ++slab->allocatedCount;
                SKY_ASAN_UNPOISON(slot, kSlotStride);
                return slot;
            }
            return nullptr;
        }

        // Single-owner bulk exchange harvests the entire MPSC remoteFree list without ABA.
        static uint32_t HarvestRemoteSlots(SlabHeader *slab) noexcept
        {
            void *remote = slab->remoteFree.exchange(nullptr, std::memory_order_acq_rel);
            if (remote == nullptr) {
                return 0u;
            }
            uint32_t count = 0;
            auto    *cur   = static_cast<FreeNode *>(remote);
            auto    *tail  = cur;
            while (cur != nullptr) {
                SKY_ASAN_UNPOISON(cur, sizeof(void *));
                tail = cur;
                cur  = cur->next;
                ++count;
            }
            tail->next      = static_cast<FreeNode *>(slab->localFree);
            slab->localFree = remote;
            slab->allocatedCount -= count;
            return count;
        }

        static void LinkLocalSlab(ThreadBucket *bucket, SlabHeader *slab) noexcept
        {
            slab->ownerBucket = bucket;
            slab->prevLocal   = nullptr;
            slab->nextLocal   = bucket->slabsHead;
            if (bucket->slabsHead != nullptr) {
                bucket->slabsHead->prevLocal = slab;
            }
            bucket->slabsHead  = slab;
            bucket->activeSlab = slab;
            ++bucket->slabCount;
        }

        static void UnlinkLocalSlab(ThreadBucket *bucket, SlabHeader *slab) noexcept
        {
            if (slab->prevLocal != nullptr) {
                slab->prevLocal->nextLocal = slab->nextLocal;
            } else {
                bucket->slabsHead = slab->nextLocal;
            }
            if (slab->nextLocal != nullptr) {
                slab->nextLocal->prevLocal = slab->prevLocal;
            }
            if (bucket->activeSlab == slab) {
                bucket->activeSlab = bucket->slabsHead;
            }
            slab->prevLocal   = nullptr;
            slab->nextLocal   = nullptr;
            slab->ownerBucket = nullptr;
            --bucket->slabCount;
        }

        void ReleaseSlabToChunkPool(SlabHeader *slab) noexcept
        {
            if (slab == nullptr) {
                return;
            }
            SKY_ASAN_UNPOISON(slab, kSlabBytes);
            activeSlabCount.fetch_sub(1u, std::memory_order_relaxed);
            MemoryManager::FreeChunk(slab, kSlabBytes, tag);
        }

        SlabHeader *AdoptOrphanSlab(uint32_t tid) noexcept
        {
            SlabHeader *adopted = nullptr;
            SlabHeader *toFree  = nullptr;

            orphanLock.lock();
            SlabHeader **cur = &orphanHead;
            while (*cur != nullptr) {
                SlabHeader *slab = *cur;
                HarvestRemoteSlots(slab);
                if (slab->allocatedCount == 0u) {
                    *cur             = slab->nextOrphan;
                    slab->nextOrphan = toFree;
                    toFree           = slab;
                    continue;
                }
                if (HasFreeSlot(slab) && adopted == nullptr) {
                    *cur             = slab->nextOrphan;
                    slab->nextOrphan = nullptr;
                    slab->ownerThreadId.store(tid, std::memory_order_release);
                    adopted = slab;
                    break;
                }
                cur = &((*cur)->nextOrphan);
            }
            orphanLock.unlock();

            while (toFree != nullptr) {
                SlabHeader *next = toFree->nextOrphan;
                ReleaseSlabToChunkPool(toFree);
                toFree = next;
            }
            return adopted;
        }

        SlabHeader *AllocateFreshSlab(uint32_t tid) noexcept
        {
            void *raw = MemoryManager::AllocChunk(kSlabBytes, tag);
            if (raw == nullptr) {
                return nullptr;
            }
            auto *slab = new (raw) SlabHeader();
            slab->ownerThreadId.store(tid, std::memory_order_relaxed);
            slab->capacity       = kSlabCapacity;
            slab->bumpCount      = 0u;
            slab->allocatedCount = 0u;

            uint8_t *base = static_cast<uint8_t *>(raw) + kDataBaseOffset;
            SKY_ASAN_POISON(base, static_cast<size_t>(kSlabCapacity) * kSlotStride);
            activeSlabCount.fetch_add(1u, std::memory_order_relaxed);
            return slab;
        }

        void *AllocateSlow(ThreadBucket *bucket, uint32_t tid) noexcept
        {
            // Scan existing thread slabs, harvesting remote frees and reusing any available slot.
            SlabHeader *cur = bucket->slabsHead;
            while (cur != nullptr) {
                SlabHeader *next = cur->nextLocal;
                if (cur != bucket->activeSlab) {
                    if (void *ptr = PopSlot(cur); ptr != nullptr) {
                        bucket->activeSlab = cur;
                        return ptr;
                    }
                }
                cur = next;
            }

            SlabHeader *slab = AdoptOrphanSlab(tid);
            if (slab == nullptr) {
                slab = AllocateFreshSlab(tid);
                if (slab == nullptr) {
                    return nullptr;
                }
            }
            LinkLocalSlab(bucket, slab);
            return PopSlot(slab);
        }

        void OnThreadDetach(uint32_t tid) noexcept
        {
            SlabHeader *slabs = nullptr;

            // Keep ThreadBucket memory alive until pool destruction so lock-free fastBuckets readers never UAF.
            registryLock.lock();
            if (const auto *fast = fastBuckets[tid & kFastBucketMask].load(std::memory_order_relaxed);
                fast != nullptr && fast->ownerThreadId.load(std::memory_order_relaxed) == tid) {
                fastBuckets[tid & kFastBucketMask].store(nullptr, std::memory_order_release);
            }
            for (ThreadBucket *cur = allBucketsHead; cur != nullptr; cur = cur->nextAll) {
                if (cur->ownerThreadId.load(std::memory_order_relaxed) == tid) {
                    slabs           = cur->slabsHead;
                    cur->slabsHead  = nullptr;
                    cur->activeSlab = nullptr;
                    cur->slabCount  = 0u;
                    cur->ownerThreadId.store(0u, std::memory_order_release);
                    cur->nextFree   = freeBucketsHead;
                    freeBucketsHead = cur;
                    break;
                }
            }
            registryLock.unlock();

            if (slabs == nullptr) {
                return;
            }

            SlabHeader *toFree = nullptr;
            SlabHeader *slab   = slabs;
            while (slab != nullptr) {
                SlabHeader *next  = slab->nextLocal;
                slab->nextLocal   = nullptr;
                slab->prevLocal   = nullptr;
                slab->ownerBucket = nullptr;

                // Release ownership before final harvest so racing remote frees become visible.
                slab->ownerThreadId.store(0u, std::memory_order_release);
                HarvestRemoteSlots(slab);

                if (slab->allocatedCount == 0u) {
                    slab->nextOrphan = toFree;
                    toFree           = slab;
                } else {
                    orphanLock.lock();
                    slab->nextOrphan = orphanHead;
                    orphanHead       = slab;
                    orphanLock.unlock();
                }
                slab = next;
            }

            while (toFree != nullptr) {
                SlabHeader *next = toFree->nextOrphan;
                ReleaseSlabToChunkPool(toFree);
                toFree = next;
            }
        }

        uint32_t                    detachHookId = 0;
        std::atomic<uint32_t>       activeSlabCount{0};

        SpinLock                    registryLock;
        ThreadBucket               *allBucketsHead  = nullptr;
        ThreadBucket               *freeBucketsHead = nullptr;
        std::atomic<ThreadBucket *> fastBuckets[kFastBucketMask + 1u]{};

        SpinLock                    orphanLock;
        SlabHeader                 *orphanHead = nullptr;
#endif
        MemoryTag tag = MemoryTag::Core;
    };

} // namespace sky
