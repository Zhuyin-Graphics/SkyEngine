//
// Created by Zach Lee on 2022/11/19.
//

#pragma once

#include <core/template/ObjectPool.h>
#include <core/util/Memory.h>

#include <cstdint>
#include <utility>
#include <vector>

namespace sky {

    template <typename T>
    constexpr T Log2(T n)
    {
        return ((n < 2) ? 0 : 1 + Log2(n / 2));
    }

    class TLSFPool {
    public:
        TLSFPool()  = default;
        ~TLSFPool() = default;

        void Init();

        static constexpr uint32_t MAX_FIRST_LEVEL_INDEX    = 63;
        static constexpr uint32_t SECOND_LEVEL_INDEX       = 4;
        static constexpr uint32_t SECOND_LEVEL_INDEX_COUNT = 1 << SECOND_LEVEL_INDEX;
        static constexpr uint32_t MIN_BLOCK_SIZE           = 256;
        static constexpr uint32_t SMALL_BUFFER_STEP        = MIN_BLOCK_SIZE / SECOND_LEVEL_INDEX_COUNT;
        static constexpr uint32_t FIRST_LEVEL_OFFSET       = Log2(MIN_BLOCK_SIZE);
        static constexpr uint32_t DEFAULT_POOL_SIZE        = 1024 * 1024 * 4;
        static constexpr uint32_t FIRST_LEVEL_INDEX        = Log2(DEFAULT_POOL_SIZE);
        static constexpr uint32_t FIRST_LEVEL_INDEX_COUNT  = FIRST_LEVEL_INDEX - FIRST_LEVEL_OFFSET + 1;
        static constexpr uint32_t DEFAULT_BLOCK_POOL_NUM   = 16;

        struct Block {
            uint64_t offset = 0;
            uint64_t size   = 0;

            Block *prevPhy = nullptr;
            Block *nextPhy = nullptr;

            Block *prevFree = nullptr;
            Block *nextFree = nullptr;

            bool IsFree() const
            {
                return prevFree != this;
            }
        };

        Block *Allocate(uint64_t size, uint64_t alignment);
        void   Free(Block *);

        void                          LevelMapping(uint64_t size, uint32_t &fl, uint32_t &sl);
        std::pair<uint32_t, uint32_t> LevelMapping(uint64_t);

        uint64_t RoundUpSize(uint64_t);
        Block   *SearchDefault(uint64_t size, uint64_t alignment, uint64_t &alignOffset);
        Block   *SearchFreeBlock(uint64_t size, uint32_t &fl, uint32_t &sl);

    private:
        bool TryBlock(const Block &block, uint64_t size, uint64_t alignment, uint64_t &alignOffset);
        void AllocateFromBlock(Block &block, uint64_t size, uint64_t alignOffset);
        void AdjustAlignOffset(Block &block, uint64_t alignOffset);
        void UpdateBlock(Block &block, uint64_t size);
        void MergePrevBlockToCurrent(Block &current, Block &prev);
        void InsertFreeBlock(Block &);
        void RemoveFreeBlock(Block &);
        void InsertFreeBlock(Block &, uint32_t fl, uint32_t sl);
        void RemoveFreeBlock(Block &, uint32_t fl, uint32_t sl);

        Block            *nullBlock     = nullptr;
        uint32_t          flBitmap      = 0;
        uint32_t          slBitmaps[FIRST_LEVEL_INDEX_COUNT]{};
        uint32_t          freeListCount = 0;
        Block            *blockFreeList[FIRST_LEVEL_INDEX_COUNT][SECOND_LEVEL_INDEX_COUNT]{};
        ObjectPool<Block> blocks{DEFAULT_BLOCK_POOL_NUM};
    };

    // Parameterized O(1) offset-only TLSF sub-allocator for GPU/staging heaps and fixed regions.
    class TLSFAllocator {
    public:
        static constexpr uint32_t kInvalidHandle = UINT32_MAX;
        static constexpr uint32_t kSliBits       = 4;
        static constexpr uint32_t kSliCount      = 1u << kSliBits;
        static constexpr uint32_t kMaxFliCount   = 40; // Supports up to > 1 TiB regions

        struct Descriptor {
            uint64_t capacity     = 4ULL * 1024 * 1024;
            uint32_t minBlockSize = 256;
        };

        struct Allocation {
            uint64_t offset = 0;
            uint64_t size   = 0;
            uint32_t handle = kInvalidHandle;

            bool IsValid() const noexcept
            {
                return handle != kInvalidHandle;
            }
        };

        struct Stats {
            uint64_t capacity           = 0;
            uint64_t usedBytes          = 0;
            uint64_t freeBytes          = 0;
            uint64_t largestFreeBlock   = 0;
            uint32_t allocationCount    = 0;
            float    fragmentationRatio = 0.0f;
        };

        TLSFAllocator() noexcept = default;
        explicit TLSFAllocator(const Descriptor &desc) noexcept;
        ~TLSFAllocator() = default;

        bool       Init(const Descriptor &desc) noexcept;
        void       Reset() noexcept;
        Allocation Allocate(uint64_t size, uint64_t alignment = 1) noexcept;
        bool       Free(const Allocation &alloc) noexcept;
        Stats      GetStats() const noexcept;

    private:
        struct Node {
            uint64_t offset   = 0;
            uint64_t size     = 0;
            uint32_t prevPhy  = kInvalidHandle;
            uint32_t nextPhy  = kInvalidHandle;
            uint32_t prevFree = kInvalidHandle;
            uint32_t nextFree = kInvalidHandle;
            bool     isFree   = false;
            bool     inUse    = false;
        };

        uint32_t AllocNode() noexcept;
        void     FreeNode(uint32_t idx) noexcept;
        void     MappingInsert(uint64_t size, uint32_t &fl, uint32_t &sl) const noexcept;
        void     MappingSearch(uint64_t size, uint32_t &fl, uint32_t &sl) const noexcept;
        uint32_t FindSuitableBlock(uint64_t size, uint64_t alignment, uint64_t &outAlignOffset) const noexcept;
        void     InsertFree(uint32_t idx) noexcept;
        void     RemoveFree(uint32_t idx) noexcept;

        uint64_t              capacity        = 0;
        uint32_t              minBlockSize    = 256;
        uint32_t              flOffset        = 8;
        uint32_t              flCount         = 0;
        uint64_t              flBitmap        = 0;
        uint32_t              slBitmaps[kMaxFliCount]{};
        uint32_t              freeLists[kMaxFliCount][kSliCount]{};
        uint64_t              usedBytes       = 0;
        uint32_t              allocationCount = 0;
        std::vector<Node>     nodes;
        std::vector<uint32_t> freeNodeStack;
    };

    using TLSFSubAllocator = TLSFAllocator;

} // namespace sky
