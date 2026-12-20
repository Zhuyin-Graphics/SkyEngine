//
// Created by Zach Lee on 2023/8/27.
//

#include <core/memory/LinearStorage.h>
#include <core/memory/Allocator.h>
#include <core/memory/MemorySanitizer.h>
#include <core/platform/Platform.h>
#include <core/util/Memory.h>

#include <algorithm>

namespace sky {

    void LinearStorage::AlignedDeleter::operator()(uint8_t *ptr) const noexcept
    {
        if (ptr != nullptr) {
            AlignFree(ptr);
        }
    }

    LinearStorage::LinearStorage(size_t blockSize_) : blockSize(blockSize_)
    {
        if (blockSize > 0) {
            AddBlock();
        }
    }

    bool LinearStorage::AddBlock() noexcept
    {
        auto *raw = static_cast<uint8_t *>(AlignMalloc(blockSize, kBlockBaseAlignment));
        if (raw == nullptr) {
            return false;
        }
        SKY_ASAN_POISON(raw, blockSize);
        Block block;
        block.data.reset(raw);
        block.offset = 0;
        blocks.emplace_back(std::move(block));
        return true;
    }

    uint8_t *LinearStorage::AllocateOversize(size_t size, size_t alignment) noexcept
    {
        const size_t allocAlign = std::max(alignment, kBlockBaseAlignment);
        const size_t allocSize  = std::max<size_t>(size, 1);
        auto        *raw        = static_cast<uint8_t *>(AlignMalloc(allocSize, allocAlign));
        if (raw == nullptr) {
            return nullptr;
        }
        OversizeBlock block;
        block.data.reset(raw);
        block.size = size;
        oversizeBlocks.emplace_back(std::move(block));
        return raw;
    }

    uint8_t *LinearStorage::Allocate(size_t size, size_t alignment) noexcept
    {
        if (alignment == 0) {
            alignment = 1;
        }
        if ((alignment & (alignment - 1)) != 0) {
            SKY_ASSERT(false && "LinearStorage alignment must be power of two");
            return nullptr;
        }

        if (blockSize == 0) {
            return AllocateOversize(size, alignment);
        }

        if (blocks.empty() && !AddBlock()) {
            return nullptr;
        }

        // Fast path: align the real pointer address rather than relative block offset.
        auto           &blk         = blocks[currentIndex];
        const uintptr_t baseAddr    = reinterpret_cast<uintptr_t>(blk.data.get());
        const uintptr_t alignedAddr = Align(baseAddr + blk.offset, static_cast<uintptr_t>(alignment));
        const size_t    alignedOff  = static_cast<size_t>(alignedAddr - baseAddr);

        if (alignedOff <= blockSize && size <= blockSize - alignedOff) {
            blk.offset = alignedOff + size;
            if (size > 0) {
                SKY_ASAN_UNPOISON(reinterpret_cast<void *>(alignedAddr), size);
            }
            return reinterpret_cast<uint8_t *>(alignedAddr);
        }

        // Oversize or over-aligned requests bypass standard blocks so hot block slack stays usable.
        if (size > blockSize || alignment > kBlockBaseAlignment) {
            return AllocateOversize(size, alignment);
        }

        ++currentIndex;
        if (currentIndex >= blocks.size() && !AddBlock()) {
            --currentIndex;
            return nullptr;
        }

        auto &newBlk  = blocks[currentIndex];
        newBlk.offset = size;
        if (size > 0) {
            SKY_ASAN_UNPOISON(newBlk.data.get(), size);
        }
        return newBlk.data.get();
    }

    void LinearStorage::Reset() noexcept
    {
        oversizeBlocks.clear();
        for (auto &blk : blocks) {
            SKY_ASAN_POISON(blk.data.get(), blockSize);
            blk.offset = 0;
        }
        currentIndex = 0;
    }

    void LinearStorage::Shrink() noexcept
    {
        if (!blocks.empty() && blocks.size() > currentIndex + 1) {
            blocks.erase(blocks.begin() + static_cast<ptrdiff_t>(currentIndex + 1), blocks.end());
        }
    }

    size_t LinearStorage::GetCurrentUsedSize() const noexcept
    {
        size_t total = 0;
        if (!blocks.empty()) {
            total += currentIndex * blockSize;
            if (currentIndex < blocks.size()) {
                total += blocks[currentIndex].offset;
            }
        }
        for (const auto &blk : oversizeBlocks) {
            total += blk.size;
        }
        return total;
    }

    LinearStorage::Mark LinearStorage::GetMark() const noexcept
    {
        const size_t offset = currentIndex < blocks.size() ? blocks[currentIndex].offset : 0;
        return Mark{currentIndex, offset, oversizeBlocks.size()};
    }

    void LinearStorage::Rewind(const Mark &mark) noexcept
    {
        SKY_ASSERT(mark.oversizeCount <= oversizeBlocks.size());
        if (mark.oversizeCount < oversizeBlocks.size()) {
            oversizeBlocks.resize(mark.oversizeCount);
        }

        if (blocks.empty()) {
            SKY_ASSERT(mark.blockIndex == 0 && mark.offset == 0);
            return;
        }

        SKY_ASSERT(mark.blockIndex < blocks.size());
        SKY_ASSERT(mark.offset <= blockSize);

        // Retain standard blocks after mark with offset=0 to prevent mid-frame reallocation churn.
        for (size_t i = mark.blockIndex + 1; i <= currentIndex && i < blocks.size(); ++i) {
            if (blocks[i].offset > 0) {
                SKY_ASAN_POISON(blocks[i].data.get(), blocks[i].offset);
                blocks[i].offset = 0;
            }
        }

        auto &target = blocks[mark.blockIndex];
        if (target.offset > mark.offset) {
            SKY_ASAN_POISON(target.data.get() + mark.offset, target.offset - mark.offset);
        }
        target.offset = mark.offset;
        currentIndex  = mark.blockIndex;
    }

} // namespace sky
