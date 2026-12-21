//
// Created on 2026/12/20.
//

#include "ChunkPool.h"

#include <core/memory/VirtualMemory.h>

namespace sky::detail {

    namespace {
        constexpr size_t kSegmentBytes64K  = 2 * 1024 * 1024; // 32 x 64 KiB chunks per VMA
        constexpr size_t kSegmentBytes256K = 4 * 1024 * 1024; // 16 x 256 KiB chunks per VMA
        constexpr size_t kColdMetaBytes    = 65536;
    } // namespace

    ChunkPool::ColdNode *ChunkPool::AllocColdNodeLocked(SizeBucket &bucket) noexcept
    {
        if (bucket.freeColdNodes != nullptr) {
            ColdNode *node       = bucket.freeColdNodes;
            bucket.freeColdNodes = node->next;
            return node;
        }
        if (bucket.coldMetaCur + sizeof(ColdNode) > bucket.coldMetaEnd) {
            void *mem = VirtualMemory::Reserve(kColdMetaBytes, 65536);
            if (mem == nullptr || !VirtualMemory::Commit(mem, kColdMetaBytes, PageAccess::READ_WRITE)) {
                if (mem != nullptr) {
                    VirtualMemory::Release(mem, kColdMetaBytes);
                }
                return nullptr;
            }
            bucket.coldMetaCur = static_cast<uint8_t *>(mem);
            bucket.coldMetaEnd = bucket.coldMetaCur + kColdMetaBytes;
        }
        auto *node = reinterpret_cast<ColdNode *>(bucket.coldMetaCur);
        bucket.coldMetaCur += sizeof(ColdNode);
        return node;
    }

    void *ChunkPool::AcquireFromBucket(SizeBucket &bucket, uint32_t shardHint) noexcept
    {
        // Fast path: pop a committed chunk from preferred shard or probe siblings.
        const uint32_t startShard = shardHint % kShardNum;
        for (uint32_t probe = 0; probe < kShardNum; ++probe) {
            auto &shard = bucket.shards[(startShard + probe) % kShardNum];
            if (shard.count == 0 && probe > 0) {
                continue;
            }
            shard.lock.lock();
            FreeNode *node = shard.head;
            if (node != nullptr) {
                shard.head = node->next;
                --shard.count;
                shard.lock.unlock();
                bucket.hotCount.fetch_sub(1, std::memory_order_relaxed);
                bucket.inUseCount.fetch_add(1, std::memory_order_relaxed);
                return node;
            }
            shard.lock.unlock();
        }

        // Warm path: re-commit a previously decommitted chunk without creating a new VMA.
        void *coldAddr = nullptr;
        bucket.coldLock.lock();
        if (bucket.coldHead != nullptr) {
            ColdNode *node       = bucket.coldHead;
            bucket.coldHead      = node->next;
            --bucket.coldCount;
            coldAddr             = node->addr;
            node->next           = bucket.freeColdNodes;
            bucket.freeColdNodes = node;
        }
        bucket.coldLock.unlock();

        if (coldAddr != nullptr) {
            bucket.coldCountAtomic.fetch_sub(1, std::memory_order_relaxed);
            if (VirtualMemory::Commit(coldAddr, bucket.chunkBytes, PageAccess::READ_WRITE)) {
                bucket.inUseCount.fetch_add(1, std::memory_order_relaxed);
                return coldAddr;
            }
            // Commit failed under OOM: return address to cold list.
            bucket.coldLock.lock();
            if (ColdNode *node = AllocColdNodeLocked(bucket); node != nullptr) {
                node->addr      = coldAddr;
                node->next      = bucket.coldHead;
                bucket.coldHead = node;
                ++bucket.coldCount;
                bucket.coldCountAtomic.fetch_add(1, std::memory_order_relaxed);
            }
            bucket.coldLock.unlock();
            return nullptr;
        }

        // Slow path: carve a fresh aligned chunk from a 2 MiB / 4 MiB reserved segment.
        void *freshAddr = nullptr;
        bucket.segLock.lock();
        if (bucket.segCur + bucket.chunkBytes > bucket.segEnd) {
            const size_t segBytes = bucket.chunkBytes == kChunk64K ? kSegmentBytes64K : kSegmentBytes256K;
            void        *seg      = VirtualMemory::Reserve(segBytes, 65536);
            if (seg != nullptr) {
                bucket.segCur = static_cast<uint8_t *>(seg);
                bucket.segEnd = bucket.segCur + segBytes;
            }
        }
        if (bucket.segCur + bucket.chunkBytes <= bucket.segEnd) {
            freshAddr = bucket.segCur;
            bucket.segCur += bucket.chunkBytes;
        }
        bucket.segLock.unlock();

        if (freshAddr == nullptr) {
            return nullptr;
        }
        if (!VirtualMemory::Commit(freshAddr, bucket.chunkBytes, PageAccess::READ_WRITE)) {
            bucket.coldLock.lock();
            if (ColdNode *node = AllocColdNodeLocked(bucket); node != nullptr) {
                node->addr      = freshAddr;
                node->next      = bucket.coldHead;
                bucket.coldHead = node;
                ++bucket.coldCount;
                bucket.coldCountAtomic.fetch_add(1, std::memory_order_relaxed);
            }
            bucket.coldLock.unlock();
            return nullptr;
        }

        bucket.inUseCount.fetch_add(1, std::memory_order_relaxed);
        return freshAddr;
    }

    void ChunkPool::ReleaseToBucket(SizeBucket &bucket, void *chunk, uint32_t shardHint) noexcept
    {
        if (chunk == nullptr) {
            return;
        }
        bucket.inUseCount.fetch_sub(1, std::memory_order_relaxed);

        auto &shard = bucket.shards[shardHint % kShardNum];
        shard.lock.lock();
        if (shard.count < bucket.maxHotPerShard) {
            auto *node = static_cast<FreeNode *>(chunk);
            node->next = shard.head;
            shard.head = node;
            ++shard.count;
            shard.lock.unlock();
            bucket.hotCount.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        shard.lock.unlock();

        // Exceeded shard high-water cap: decommit physical pages immediately and stash VA for reuse.
        VirtualMemory::Decommit(chunk, bucket.chunkBytes);
        bucket.coldLock.lock();
        if (ColdNode *node = AllocColdNodeLocked(bucket); node != nullptr) {
            node->addr      = chunk;
            node->next      = bucket.coldHead;
            bucket.coldHead = node;
            ++bucket.coldCount;
            bucket.coldCountAtomic.fetch_add(1, std::memory_order_relaxed);
        }
        bucket.coldLock.unlock();
    }

    uint64_t ChunkPool::TrimBucket(SizeBucket &bucket, uint32_t targetHotPerShard, uint32_t maxDecommits) noexcept
    {
        uint64_t reclaimedBytes = 0;
        uint32_t decommitted    = 0;

        for (uint32_t s = 0; s < kShardNum && decommitted < maxDecommits; ++s) {
            auto &shard = bucket.shards[s];
            for (;;) {
                if (decommitted >= maxDecommits) {
                    break;
                }
                void *chunk = nullptr;
                shard.lock.lock();
                if (shard.count > targetHotPerShard && shard.head != nullptr) {
                    FreeNode *node = shard.head;
                    shard.head     = node->next;
                    --shard.count;
                    chunk = node;
                }
                shard.lock.unlock();

                if (chunk == nullptr) {
                    break;
                }
                bucket.hotCount.fetch_sub(1, std::memory_order_relaxed);
                if (VirtualMemory::Decommit(chunk, bucket.chunkBytes)) {
                    reclaimedBytes += bucket.chunkBytes;
                }
                ++decommitted;

                bucket.coldLock.lock();
                if (ColdNode *node = AllocColdNodeLocked(bucket); node != nullptr) {
                    node->addr      = chunk;
                    node->next      = bucket.coldHead;
                    bucket.coldHead = node;
                    ++bucket.coldCount;
                    bucket.coldCountAtomic.fetch_add(1, std::memory_order_relaxed);
                }
                bucket.coldLock.unlock();
            }
        }
        return reclaimedBytes;
    }

    void *ChunkPool::Acquire(size_t chunkBytes, uint32_t shardHint) noexcept
    {
        if (chunkBytes == kChunk64K) {
            return AcquireFromBucket(bucket64K, shardHint);
        }
        if (chunkBytes == kChunk256K) {
            return AcquireFromBucket(bucket256K, shardHint);
        }
        return nullptr;
    }

    void ChunkPool::Release(void *chunk, size_t chunkBytes, uint32_t shardHint) noexcept
    {
        if (chunk == nullptr) {
            return;
        }
        if (chunkBytes == kChunk64K) {
            ReleaseToBucket(bucket64K, chunk, shardHint);
        } else if (chunkBytes == kChunk256K) {
            ReleaseToBucket(bucket256K, chunk, shardHint);
        }
    }

    uint64_t ChunkPool::Trim(SkyMemPressureLevel level) noexcept
    {
        uint64_t reclaimed = 0;
        switch (level) {
        case SKY_MEM_PRESSURE_NOMINAL:
            return 0;
        case SKY_MEM_PRESSURE_ELEVATED:
            reclaimed += TrimBucket(bucket64K, 4, 4);
            reclaimed += TrimBucket(bucket256K, 2, 2);
            return reclaimed;
        case SKY_MEM_PRESSURE_HIGH:
            reclaimed += TrimBucket(bucket64K, 1, 64);
            reclaimed += TrimBucket(bucket256K, 0, 16);
            return reclaimed;
        case SKY_MEM_PRESSURE_CRITICAL:
            reclaimed += TrimBucket(bucket64K, 0, 1024);
            reclaimed += TrimBucket(bucket256K, 0, 256);
            return reclaimed;
        case SKY_MEM_PRESSURE_END:
            break;
        }
        return 0;
    }

    ChunkPoolStats ChunkPool::GetStats() const noexcept
    {
        ChunkPoolStats stats;
        stats.hotBytes = bucket64K.hotCount.load(std::memory_order_relaxed) * kChunk64K +
                         bucket256K.hotCount.load(std::memory_order_relaxed) * kChunk256K;
        stats.coldBytes = bucket64K.coldCountAtomic.load(std::memory_order_relaxed) * kChunk64K +
                          bucket256K.coldCountAtomic.load(std::memory_order_relaxed) * kChunk256K;
        stats.inUseBytes = bucket64K.inUseCount.load(std::memory_order_relaxed) * kChunk64K +
                           bucket256K.inUseCount.load(std::memory_order_relaxed) * kChunk256K;
        return stats;
    }

} // namespace sky::detail
