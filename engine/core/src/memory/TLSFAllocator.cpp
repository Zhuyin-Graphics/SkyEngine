//
// Created by Zach Lee on 2022/11/19.
//

#include <core/memory/TLSFAllocator.h>
#include <core/util/Memory.h>

namespace sky {

    void TLSFPool::Init()
    {
        freeListCount = 0;

        nullBlock           = blocks.Allocate();
        nullBlock->offset   = 0;
        nullBlock->size     = DEFAULT_POOL_SIZE;
        nullBlock->prevPhy  = nullptr;
        nullBlock->nextPhy  = nullptr;
        nullBlock->prevFree = nullptr;
        nullBlock->nextFree = nullptr;

        flBitmap = 0;
        for (uint32_t i = 0; i < FIRST_LEVEL_INDEX_COUNT; ++i) {
            slBitmaps[i] = 0;
            for (uint32_t j = 0; j < SECOND_LEVEL_INDEX_COUNT; ++j) {
                blockFreeList[i][j] = nullptr;
            }
        }
    }

    TLSFPool::Block* TLSFPool::Allocate(uint64_t size, uint64_t alignment)
    {
        uint64_t allocSize = Align(size, std::max(alignment, static_cast<uint64_t>(SMALL_BUFFER_STEP)));

        uint64_t alignOffset = 0;
        Block* block = SearchDefault(allocSize, alignment, alignOffset);
        if (block != nullptr) {
            AllocateFromBlock(*block, allocSize, alignOffset);
        }
        return block;
    }

    void TLSFPool::Free(Block *block)
    {
        if (block->prevPhy != nullptr && block->prevPhy->IsFree()) {
            // pre Phy block should be nullBlock
            RemoveFreeBlock(*block->prevPhy);
            MergePrevBlockToCurrent(*block, *block->prevPhy);
        }

        // block->nextPhy should not be nullptr
        if (!block->nextPhy->IsFree()) {
            InsertFreeBlock(*block);
        } else if (block->nextPhy == nullBlock){
            MergePrevBlockToCurrent(*block->nextPhy, *block);
        } else {
            Block *next = block->nextPhy;
            RemoveFreeBlock(*next);
            MergePrevBlockToCurrent(*next, *block);
            InsertFreeBlock(*next);
        }
    }

    bool TLSFPool::TryBlock(const Block &block, uint64_t size, uint64_t alignment, uint64_t &alignOffset)
    {
        // buffer image granularity
        alignOffset = Align(block.offset, alignment);
        return alignOffset + size <= block.offset + block.size;
    }

    void TLSFPool::AdjustAlignOffset(Block &current, uint64_t alignOffset)
    {
        uint64_t padding = alignOffset - current.offset;
        if (padding != 0) {
            // There should be no padding at the first allocation, prevPhy should not be nullptr;
            Block *prevPhy = current.prevPhy;

            /**
             * |----------prevPhy---------|-----------current---------|
             * |----------prevPhy---------|-padding-|-----current-----|
             *
             * block.size + padding may exceed the current block range.
             * if prevPhy is free, check if it needs to change freeList index.
             * if prevPhy is taken, add a padding block.
             */
            if (prevPhy->IsFree()) {
                uint64_t newSize = prevPhy->size + padding;

                auto [oldFl, oldSl] = LevelMapping(prevPhy->size);
                auto [newFl, newSl] = LevelMapping(newSize);

                if (oldFl != newFl || oldSl != newSl) {
                    RemoveFreeBlock(*prevPhy, oldFl, oldSl);
                    prevPhy->size = newSize;
                    InsertFreeBlock(*prevPhy, newFl, newSl);
                }
            } else {
                Block *newBlock  = blocks.Allocate();
                current.prevPhy  = newBlock;
                prevPhy->nextPhy = newBlock;

                newBlock->size     = padding;
                newBlock->offset   = current.offset;
                newBlock->prevPhy  = prevPhy;
                newBlock->nextPhy  = &current;
                newBlock->nextFree = nullptr;
                newBlock->prevFree = nullptr;
                InsertFreeBlock(*newBlock);
            }

            current.size -= padding;
            current.offset += padding;
        }
    }

    void TLSFPool::MergePrevBlockToCurrent(Block &current, Block &prev)
    {
        current.offset = prev.offset;
        current.size += prev.size;
        current.prevPhy = prev.prevPhy;
        if (current.prevPhy != nullptr) {
            current.prevPhy->nextPhy = &current;
        }
        blocks.Free(&prev);
    }

    void TLSFPool::UpdateBlock(Block &current, uint64_t size)
    {
        uint64_t blockLeftSize = current.size - size;
        if (blockLeftSize == 0) {
            if (nullBlock == &current) {
                nullBlock           = blocks.Allocate();
                nullBlock->size     = 0;
                nullBlock->offset   = current.offset + size;
                nullBlock->prevPhy  = &current;
                nullBlock->nextPhy  = nullptr;
                nullBlock->prevFree = nullptr;
                nullBlock->nextFree = nullptr;

                current.nextPhy  = nullBlock;
                current.prevFree = &current;
            }
        } else {
            auto *newBlock    = blocks.Allocate();
            newBlock->size     = blockLeftSize;
            newBlock->offset   = current.offset + size;
            newBlock->prevPhy  = &current;
            newBlock->nextPhy  = current.nextPhy;
            newBlock->prevFree = nullptr;
            newBlock->nextFree = nullptr;

            current.nextPhy = newBlock;
            current.size    = size;
            if (nullBlock == &current) {
                nullBlock = newBlock;
                current.prevFree = &current;
            } else {
                newBlock->nextPhy->prevPhy = newBlock;
                InsertFreeBlock(*newBlock);
            }
        }
    }

    void TLSFPool::AllocateFromBlock(Block &current, uint64_t size, uint64_t alignOffset)
    {
        if (&current != nullBlock) {
            RemoveFreeBlock(current);
        }

        AdjustAlignOffset(current, alignOffset);
        UpdateBlock(current, size);
    }

    void TLSFPool::InsertFreeBlock(Block &block)
    {
        auto [fl, sl] = LevelMapping(block.size);
        InsertFreeBlock(block, fl, sl);
    }

    void TLSFPool::RemoveFreeBlock(Block &block)
    {
        auto [fl, sl] = LevelMapping(block.size);
        RemoveFreeBlock(block, fl, sl);
    }

    void TLSFPool::LevelMapping(uint64_t size, uint32_t &fl, uint32_t &sl)
    {
        if (size < MIN_BLOCK_SIZE) {
            fl = 0;
            sl = static_cast<uint32_t>(size) / SMALL_BUFFER_STEP;
        } else {
            fl = BitScanReverse(size);
            sl = static_cast<uint32_t>(size >> (fl - SECOND_LEVEL_INDEX)) ^ (1U << SECOND_LEVEL_INDEX);
            fl -= (FIRST_LEVEL_OFFSET - 1);
        }
    }

    std::pair<uint32_t, uint32_t> TLSFPool::LevelMapping(uint64_t size)
    {
        uint32_t fl = 0;
        uint32_t sl = 0;
        LevelMapping(size, fl, sl);
        return {fl, sl};
    }

    uint64_t TLSFPool::RoundUpSize(uint64_t size)
    {
        uint64_t roundSize = size;
        if (size >= MIN_BLOCK_SIZE) {
            roundSize += (1ULL << (BitScanReverse(size) - SECOND_LEVEL_INDEX)) - 1;
        } else {
            roundSize += SMALL_BUFFER_STEP - 1;
        }
        return roundSize;
    }

    TLSFPool::Block* TLSFPool::SearchDefault(uint64_t size, uint64_t alignment, uint64_t &alignOffset)
    {
        // quick check free list
        if (freeListCount == 0) {
            return TryBlock(*nullBlock, size, alignment, alignOffset) ? nullBlock : nullptr;
        }

        // try next level
        {
            uint64_t roundupSize = RoundUpSize(size);
            auto [fl, sl]        = LevelMapping(roundupSize);
            auto *freeBlock = SearchFreeBlock(roundupSize, fl, sl);
            while (freeBlock != nullptr) {
                if (TryBlock(*freeBlock, size, alignment, alignOffset)) {
                    return freeBlock;
                }
                freeBlock = freeBlock->nextFree;
            }
        }

        // try null block again
        if (TryBlock(*nullBlock, size, alignment, alignOffset)) {
            return nullBlock;
        }

        // try best fit
        {
            auto [fl, sl]        = LevelMapping(size);
            auto *freeBlock = SearchFreeBlock(size, fl, sl);
            while (freeBlock != nullptr) {
                if (TryBlock(*freeBlock, size, alignment, alignOffset)) {
                    return freeBlock;
                }
                freeBlock = freeBlock->nextFree;
            }
        }
        return nullptr;
    }

    TLSFPool::Block *TLSFPool::SearchFreeBlock(uint64_t size, uint32_t &fl, uint32_t &sl)
    {
        uint32_t slMap = slBitmaps[fl] & (~(0U) << sl);
        if (slMap == 0) {
            uint32_t flMap = flBitmap & (~(0U) << (fl + 1));
            if (flMap == 0) {
                // no available free blocks
                return nullptr;
            }

            fl = BitScan(flMap);
            slMap = slBitmaps[fl];
        }
        sl = BitScan(slMap);
        return blockFreeList[fl][sl];
    }

    void TLSFPool::InsertFreeBlock(Block &block, uint32_t fl, uint32_t sl)
    {
        /**
         * blockFreeList[i][j] --next--> [free1] --next--> [free2]
         * |
         * insert new block here
         */
        block.prevFree = nullptr;
        block.nextFree = blockFreeList[fl][sl];
        if (block.nextFree != nullptr) {
            block.nextFree->prevFree = &block;
        } else {
            // set bitmap
            flBitmap |= (1U << fl);
            slBitmaps[fl] |= (1U << sl);
        }
        blockFreeList[fl][sl] = &block;
        ++freeListCount;
    }

    void TLSFPool::RemoveFreeBlock(Block &block, uint32_t fl, uint32_t sl)
    {
        /**
         * 1. remove first block
         * blockFreeList[i][j] --next--> [free1] --next--> [free2]
         *        |
         *        remove this block
         *
         * 2. remove middle block
         * blockFreeList[i][j] --next--> [free1] --next--> [free2]
         *                                  |
         *                                  remove this block
         */

        // update tail
        if (block.nextFree != nullptr) {
            block.nextFree->prevFree = block.prevFree;
        }

        // update head
        if (block.prevFree != nullptr) {
            block.prevFree->nextFree = block.nextFree;
        } else {
            blockFreeList[fl][sl] = block.nextFree;

            // update bitmap
            if (block.nextFree == nullptr) {
                slBitmaps[fl] &= ~(1U << sl);
                if (slBitmaps[fl] == 0) {
                    flBitmap &= ~(1U << fl);
                }
            }
        }
        block.prevFree = &block;
        block.nextFree = nullptr;
        --freeListCount;
    }

    // ---- Parameterized TLSFAllocator / TLSFSubAllocator ----

    TLSFAllocator::TLSFAllocator(const Descriptor &desc) noexcept
    {
        Init(desc);
    }

    uint32_t TLSFAllocator::AllocNode() noexcept
    {
        if (!freeNodeStack.empty()) {
            const uint32_t idx = freeNodeStack.back();
            freeNodeStack.pop_back();
            nodes[idx]       = Node{};
            nodes[idx].inUse = true;
            return idx;
        }
        const uint32_t idx = static_cast<uint32_t>(nodes.size());
        Node           node;
        node.inUse = true;
        nodes.push_back(node);
        return idx;
    }

    void TLSFAllocator::FreeNode(uint32_t idx) noexcept
    {
        if (idx >= nodes.size()) {
            return;
        }
        nodes[idx].inUse  = false;
        nodes[idx].isFree = false;
        freeNodeStack.push_back(idx);
    }

    bool TLSFAllocator::Init(const Descriptor &desc) noexcept
    {
        if (desc.capacity == 0u || desc.minBlockSize < kSliCount || (desc.minBlockSize & (desc.minBlockSize - 1u)) != 0u) {
            return false;
        }
        const uint32_t localFlOffset = BitScanReverse(static_cast<uint64_t>(desc.minBlockSize));
        const uint32_t maxFl         = BitScanReverse(desc.capacity);
        const uint32_t localFlCount  = (maxFl >= localFlOffset) ? (maxFl - localFlOffset + 2u) : 2u;
        if (localFlCount > kMaxFliCount) {
            return false;
        }

        capacity     = desc.capacity;
        minBlockSize = desc.minBlockSize;
        flOffset     = localFlOffset;
        flCount      = localFlCount;
        Reset();
        return true;
    }

    void TLSFAllocator::Reset() noexcept
    {
        flBitmap        = 0u;
        usedBytes       = 0u;
        allocationCount = 0u;
        for (uint32_t i = 0; i < kMaxFliCount; ++i) {
            slBitmaps[i] = 0u;
            for (uint32_t j = 0; j < kSliCount; ++j) {
                freeLists[i][j] = kInvalidHandle;
            }
        }
        nodes.clear();
        freeNodeStack.clear();

        if (capacity == 0u) {
            return;
        }
        const uint32_t root = AllocNode();
        nodes[root].offset  = 0u;
        nodes[root].size    = capacity;
        InsertFree(root);
    }

    void TLSFAllocator::MappingInsert(uint64_t size, uint32_t &fl, uint32_t &sl) const noexcept
    {
        if (size < minBlockSize) {
            fl                  = 0u;
            const uint64_t step = minBlockSize / kSliCount;
            sl                  = static_cast<uint32_t>(size / step);
            if (sl >= kSliCount) {
                sl = kSliCount - 1u;
            }
            return;
        }
        const uint32_t msb = BitScanReverse(size);
        fl                 = (msb - flOffset) + 1u;
        sl                 = static_cast<uint32_t>((size >> (msb - kSliBits)) ^ kSliCount);
        if (fl >= flCount) {
            fl = flCount - 1u;
            sl = kSliCount - 1u;
        }
    }

    void TLSFAllocator::MappingSearch(uint64_t size, uint32_t &fl, uint32_t &sl) const noexcept
    {
        if (size >= minBlockSize) {
            const uint32_t msb   = BitScanReverse(size);
            const uint64_t round = (1ULL << (msb - kSliBits)) - 1u;
            if (size <= UINT64_MAX - round) {
                size += round;
            }
        }
        MappingInsert(size, fl, sl);
    }

    void TLSFAllocator::InsertFree(uint32_t idx) noexcept
    {
        auto    &node = nodes[idx];
        uint32_t fl   = 0u;
        uint32_t sl   = 0u;
        MappingInsert(node.size, fl, sl);

        const uint32_t oldHead = freeLists[fl][sl];
        node.prevFree          = kInvalidHandle;
        node.nextFree          = oldHead;
        node.isFree            = true;
        if (oldHead != kInvalidHandle) {
            nodes[oldHead].prevFree = idx;
        }
        freeLists[fl][sl] = idx;
        slBitmaps[fl] |= (1u << sl);
        flBitmap |= (1ULL << fl);
    }

    void TLSFAllocator::RemoveFree(uint32_t idx) noexcept
    {
        auto    &node = nodes[idx];
        uint32_t fl   = 0u;
        uint32_t sl   = 0u;
        MappingInsert(node.size, fl, sl);

        if (node.nextFree != kInvalidHandle) {
            nodes[node.nextFree].prevFree = node.prevFree;
        }
        if (node.prevFree != kInvalidHandle) {
            nodes[node.prevFree].nextFree = node.nextFree;
        } else {
            freeLists[fl][sl] = node.nextFree;
            if (node.nextFree == kInvalidHandle) {
                slBitmaps[fl] &= ~(1u << sl);
                if (slBitmaps[fl] == 0u) {
                    flBitmap &= ~(1ULL << fl);
                }
            }
        }
        node.prevFree = kInvalidHandle;
        node.nextFree = kInvalidHandle;
        node.isFree   = false;
    }

    uint32_t TLSFAllocator::FindSuitableBlock(uint64_t size, uint64_t alignment, uint64_t &outAlignOffset) const noexcept
    {
        if (alignment > 1u && size > UINT64_MAX - (alignment - 1u)) {
            return kInvalidHandle;
        }
        const uint64_t searchSize = alignment > 1u ? (size + alignment - 1u) : size;
        uint32_t       fl         = 0u;
        uint32_t       sl         = 0u;
        MappingSearch(searchSize, fl, sl);

        // Search O(1) using first/second level bitmaps for guaranteed-fit bin, with fallback scan on exact bin.
        uint32_t slMap = slBitmaps[fl] & (~0u << sl);
        if (slMap == 0u && fl + 1u < 64u) {
            const uint64_t flMap = flBitmap & (~0ULL << (fl + 1u));
            if (flMap != 0u) {
                fl    = BitScan(flMap);
                slMap = slBitmaps[fl];
            }
        }
        if (slMap != 0u) {
            sl                 = BitScan(slMap);
            const uint32_t idx = freeLists[fl][sl];
            if (idx != kInvalidHandle) {
                const uint64_t aligned = Align(nodes[idx].offset, alignment);
                if (aligned >= nodes[idx].offset && aligned <= nodes[idx].offset + nodes[idx].size &&
                    size <= (nodes[idx].offset + nodes[idx].size) - aligned) {
                    outAlignOffset = aligned;
                    return idx;
                }
            }
        }

        // Exact-fit fallback for blocks right below rounded search size (e.g., allocating exact capacity).
        uint32_t exactFl = 0u;
        uint32_t exactSl = 0u;
        MappingInsert(size, exactFl, exactSl);
        for (uint32_t f = exactFl; f < flCount; ++f) {
            uint32_t sm = slBitmaps[f] & (f == exactFl ? (~0u << exactSl) : ~0u);
            while (sm != 0u) {
                const uint32_t s   = BitScan(sm);
                uint32_t       cur = freeLists[f][s];
                while (cur != kInvalidHandle) {
                    const uint64_t aligned = Align(nodes[cur].offset, alignment);
                    if (aligned >= nodes[cur].offset && aligned <= nodes[cur].offset + nodes[cur].size &&
                        size <= (nodes[cur].offset + nodes[cur].size) - aligned) {
                        outAlignOffset = aligned;
                        return cur;
                    }
                    cur = nodes[cur].nextFree;
                }
                sm &= (sm - 1u);
            }
        }
        return kInvalidHandle;
    }

    TLSFAllocator::Allocation TLSFAllocator::Allocate(uint64_t size, uint64_t alignment) noexcept
    {
        if (capacity == 0u || size == 0u) {
            return {};
        }
        if (alignment == 0u) {
            alignment = 1u;
        }
        if ((alignment & (alignment - 1u)) != 0u) {
            return {};
        }

        uint64_t       alignOffset = 0u;
        const uint32_t idx         = FindSuitableBlock(size, alignment, alignOffset);
        if (idx == kInvalidHandle) {
            return {};
        }

        RemoveFree(idx);

        // Split leading alignment padding back into free list.
        const uint64_t leadPad = alignOffset - nodes[idx].offset;
        if (leadPad > 0u) {
            const uint32_t padIdx = AllocNode();
            nodes[padIdx].offset  = nodes[idx].offset;
            nodes[padIdx].size    = leadPad;
            nodes[padIdx].prevPhy = nodes[idx].prevPhy;
            nodes[padIdx].nextPhy = idx;
            if (nodes[idx].prevPhy != kInvalidHandle) {
                nodes[nodes[idx].prevPhy].nextPhy = padIdx;
            }
            nodes[idx].prevPhy = padIdx;
            nodes[idx].offset  = alignOffset;
            nodes[idx].size -= leadPad;
            InsertFree(padIdx);
        }

        // Split trailing remainder back into free list.
        const uint64_t tailPad = nodes[idx].size - size;
        if (tailPad > 0u) {
            const uint32_t remIdx = AllocNode();
            nodes[remIdx].offset  = nodes[idx].offset + size;
            nodes[remIdx].size    = tailPad;
            nodes[remIdx].prevPhy = idx;
            nodes[remIdx].nextPhy = nodes[idx].nextPhy;
            if (nodes[idx].nextPhy != kInvalidHandle) {
                nodes[nodes[idx].nextPhy].prevPhy = remIdx;
            }
            nodes[idx].nextPhy = remIdx;
            nodes[idx].size    = size;
            InsertFree(remIdx);
        }

        usedBytes += nodes[idx].size;
        ++allocationCount;
        return Allocation{nodes[idx].offset, nodes[idx].size, idx};
    }

    bool TLSFAllocator::Free(const Allocation &alloc) noexcept
    {
        if (!alloc.IsValid() || alloc.handle >= nodes.size()) {
            return false;
        }
        uint32_t idx = alloc.handle;
        if (!nodes[idx].inUse || nodes[idx].isFree || nodes[idx].offset != alloc.offset || nodes[idx].size != alloc.size) {
            return false;
        }

        usedBytes -= nodes[idx].size;
        --allocationCount;

        // Coalesce with physically previous free block.
        const uint32_t prev = nodes[idx].prevPhy;
        if (prev != kInvalidHandle && nodes[prev].isFree) {
            RemoveFree(prev);
            nodes[prev].size += nodes[idx].size;
            nodes[prev].nextPhy = nodes[idx].nextPhy;
            if (nodes[idx].nextPhy != kInvalidHandle) {
                nodes[nodes[idx].nextPhy].prevPhy = prev;
            }
            FreeNode(idx);
            idx = prev;
        }

        // Coalesce with physically next free block.
        const uint32_t next = nodes[idx].nextPhy;
        if (next != kInvalidHandle && nodes[next].isFree) {
            RemoveFree(next);
            nodes[idx].size += nodes[next].size;
            nodes[idx].nextPhy = nodes[next].nextPhy;
            if (nodes[next].nextPhy != kInvalidHandle) {
                nodes[nodes[next].nextPhy].prevPhy = idx;
            }
            FreeNode(next);
        }

        InsertFree(idx);
        return true;
    }

    TLSFAllocator::Stats TLSFAllocator::GetStats() const noexcept
    {
        Stats stats;
        stats.capacity        = capacity;
        stats.usedBytes       = usedBytes;
        stats.freeBytes       = capacity >= usedBytes ? (capacity - usedBytes) : 0u;
        stats.allocationCount = allocationCount;

        if (flBitmap != 0u) {
            const uint32_t topFl = BitScanReverse(flBitmap);
            const uint32_t topSl = BitScanReverse(slBitmaps[topFl]);
            uint32_t       cur   = freeLists[topFl][topSl];
            while (cur != kInvalidHandle) {
                if (nodes[cur].size > stats.largestFreeBlock) {
                    stats.largestFreeBlock = nodes[cur].size;
                }
                cur = nodes[cur].nextFree;
            }
        }
        if (stats.freeBytes > 0u) {
            stats.fragmentationRatio = 1.0f - static_cast<float>(stats.largestFreeBlock) / static_cast<float>(stats.freeBytes);
        }
        return stats;
    }
}
