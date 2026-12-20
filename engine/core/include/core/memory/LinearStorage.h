//
// Created by Zach Lee on 2023/8/27.
//

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace sky {

    class LinearStorage {
    public:
        static constexpr size_t kBlockBaseAlignment = 64;

        LinearStorage() noexcept = default;
        explicit LinearStorage(size_t blockSize);
        ~LinearStorage() = default;

        LinearStorage(const LinearStorage &)            = delete;
        LinearStorage &operator=(const LinearStorage &) = delete;
        LinearStorage(LinearStorage &&) noexcept        = default;
        LinearStorage &operator=(LinearStorage &&) noexcept = default;

        uint8_t *Allocate(size_t size, size_t alignment = 1) noexcept;
        void     Reset() noexcept;
        void     Shrink() noexcept;

        size_t GetBlockSize() const noexcept { return blockSize; }
        size_t GetBlockCount() const noexcept { return blocks.size(); }
        size_t GetOversizeBlockCount() const noexcept { return oversizeBlocks.size(); }
        size_t GetTotalCapacity() const noexcept { return blocks.size() * blockSize; }
        size_t GetCurrentUsedSize() const noexcept;

        struct Mark {
            size_t blockIndex    = 0;
            size_t offset        = 0;
            size_t oversizeCount = 0;
        };

        Mark GetMark() const noexcept;
        void Rewind(const Mark &mark) noexcept;

    private:
        struct AlignedDeleter {
            void operator()(uint8_t *ptr) const noexcept;
        };

        using AlignedBuffer = std::unique_ptr<uint8_t, AlignedDeleter>;

        struct Block {
            AlignedBuffer data;
            size_t        offset = 0;
        };

        struct OversizeBlock {
            AlignedBuffer data;
            size_t        size = 0;
        };

        bool     AddBlock() noexcept;
        uint8_t *AllocateOversize(size_t size, size_t alignment) noexcept;

        size_t                     blockSize    = 0;
        size_t                     currentIndex = 0;
        std::vector<Block>         blocks;
        std::vector<OversizeBlock> oversizeBlocks;
    };

} // namespace sky
