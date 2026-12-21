//
// Created on 2026/12/20.
//

#pragma once

#include <core/memory/MemoryRuntime.h>
#include <core/platform/Platform.h>
#include <core/template/SpinLock.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace sky::detail {

    struct ChunkPoolStats {
        uint64_t hotBytes   = 0;
        uint64_t coldBytes  = 0;
        uint64_t inUseBytes = 0;
    };

    // Sharded 64 KiB / 256 KiB aligned chunk pool backed by 2 MiB VirtualMemory segments.
    // All internal structures use VirtualMemory directly to remain free of CRT/operator new.
    class ChunkPool {
    public:
        static constexpr size_t   kChunk64K  = SKY_MEM_CHUNK_64K;
        static constexpr size_t   kChunk256K = SKY_MEM_CHUNK_256K;
        static constexpr uint32_t kShardNum  = 8;

        void    *Acquire(size_t chunkBytes, uint32_t shardHint) noexcept;
        void     Release(void *chunk, size_t chunkBytes, uint32_t shardHint) noexcept;
        uint64_t Trim(SkyMemPressureLevel level) noexcept;

        ChunkPoolStats GetStats() const noexcept;

    private:
        struct FreeNode {
            FreeNode *next = nullptr;
        };

        struct ColdNode {
            void     *addr = nullptr;
            ColdNode *next = nullptr;
        };

        struct alignas(128) HotShard {
            SpinLock  lock;
            FreeNode *head  = nullptr;
            uint32_t  count = 0;
        };

        struct SizeBucket {
            size_t   chunkBytes      = kChunk64K;
            uint32_t maxHotPerShard  = 8;
            HotShard shards[kShardNum];

            SpinLock  coldLock;
            ColdNode *coldHead      = nullptr;
            ColdNode *freeColdNodes = nullptr;
            uint32_t  coldCount     = 0;

            SpinLock segLock;
            uint8_t *segCur        = nullptr;
            uint8_t *segEnd        = nullptr;
            uint8_t *coldMetaCur   = nullptr;
            uint8_t *coldMetaEnd   = nullptr;

            std::atomic<uint64_t> hotCount{0};
            std::atomic<uint64_t> coldCountAtomic{0};
            std::atomic<uint64_t> inUseCount{0};
        };

        void    *AcquireFromBucket(SizeBucket &bucket, uint32_t shardHint) noexcept;
        void     ReleaseToBucket(SizeBucket &bucket, void *chunk, uint32_t shardHint) noexcept;
        uint64_t TrimBucket(SizeBucket &bucket, uint32_t targetHotPerShard, uint32_t maxDecommits) noexcept;
        ColdNode *AllocColdNodeLocked(SizeBucket &bucket) noexcept;

#if defined(SKY_PLATFORM_IOS) || defined(SKY_PLATFORM_ANDROID) || defined(SKY_PLATFORM_OHOS)
        static constexpr uint32_t kDefaultMaxHot64KPerShard  = 4;
        static constexpr uint32_t kDefaultMaxHot256KPerShard = 1;
#else
        static constexpr uint32_t kDefaultMaxHot64KPerShard  = 16;
        static constexpr uint32_t kDefaultMaxHot256KPerShard = 4;
#endif

        SizeBucket bucket64K{kChunk64K, kDefaultMaxHot64KPerShard};
        SizeBucket bucket256K{kChunk256K, kDefaultMaxHot256KPerShard};
    };

} // namespace sky::detail
