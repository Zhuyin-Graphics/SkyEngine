//
// Shared SPRD v3 bulk slice bounds checking, aligned packing, and exact-length reading helpers.
//

#pragma once

#include <framework/asset/Asset.h>

#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

namespace sky {

    inline constexpr bool BulkSliceFits(uint64_t offset, uint64_t size, uint64_t totalBulkSize) noexcept
    {
        return offset <= totalBulkSize && size <= totalBulkSize - offset;
    }

    inline constexpr bool SliceRelativeBulk(std::span<const uint8_t>  bulkSpan,
                                            uint64_t                  spanBaseOffset,
                                            uint64_t                  sliceOffset,
                                            uint64_t                  sliceSize,
                                            std::span<const uint8_t> &outSlice) noexcept
    {
        if (sliceOffset < spanBaseOffset || !BulkSliceFits(sliceOffset - spanBaseOffset, sliceSize, bulkSpan.size())) {
            return false;
        }
        outSlice = bulkSpan.subspan(static_cast<size_t>(sliceOffset - spanBaseOffset), static_cast<size_t>(sliceSize));
        return true;
    }

    inline bool AppendBulkBytes(std::vector<uint8_t>    &bulk,
                                std::span<const uint8_t> bytes,
                                uint64_t                &outOffset,
                                uint64_t                &outSize,
                                uint64_t                 alignment = 1)
    {
        if (alignment == 0u || (alignment & (alignment - 1u)) != 0u) {
            return false;
        }
        const uint64_t curSize = bulk.size();
        const uint64_t mask    = alignment - 1u;
        if (curSize > std::numeric_limits<uint64_t>::max() - mask) {
            return false;
        }
        const uint64_t alignedOffset = (curSize + mask) & ~mask;
        const uint64_t padBytes      = alignedOffset - curSize;
        if (bytes.size() > std::numeric_limits<uint64_t>::max() - alignedOffset) {
            return false;
        }
        const uint64_t finalSize = alignedOffset + bytes.size();
        if (finalSize > bulk.max_size()) {
            return false;
        }
        if (padBytes != 0u) {
            bulk.resize(static_cast<size_t>(alignedOffset), 0u);
        }
        if (!bytes.empty()) {
            bulk.insert(bulk.end(), bytes.begin(), bytes.end());
        }
        outOffset = alignedOffset;
        outSize   = bytes.size();
        return true;
    }

    inline bool ReadBulkExact(const AssetBase &asset, uint64_t offset, uint64_t size, std::vector<uint8_t> &out)
    {
        if (!BulkSliceFits(offset, size, asset.GetBulkSize()) || size > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
            return false;
        }
        if (size == 0u) {
            out.clear();
            return true;
        }
        std::vector<uint8_t> bytes = asset.ReadBulk(offset, size);
        if (bytes.size() != size) {
            return false;
        }
        out = std::move(bytes);
        return true;
    }

    inline bool ReadBulkExact(const AssetBase &asset, uint64_t offset, uint64_t size, uint8_t *out)
    {
        if (!BulkSliceFits(offset, size, asset.GetBulkSize()) || size > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
            return false;
        }
        if (size == 0u) {
            return true;
        }
        if (out == nullptr) {
            return false;
        }
        const std::vector<uint8_t> bytes = asset.ReadBulk(offset, size);
        if (bytes.size() != size) {
            return false;
        }
        std::memcpy(out, bytes.data(), bytes.size());
        return true;
    }

} // namespace sky
