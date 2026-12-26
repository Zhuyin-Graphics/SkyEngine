#pragma once

#include <aurora/backend/BackendTypes.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/rhi/Core.h>

#include <algorithm>
#include <limits>
#include <optional>

namespace sky::aurora {

    inline std::optional<FrameError> ValidateTextureSubRegion(const BackendImageDesc &desc, const TextureSubRegionUpdate &update) noexcept
    {
        if (!update.pixels || update.pixels->empty()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region pixels must not be empty"};
        }
        if (update.mipLevel >= desc.mipLevels || update.arrayLayer >= desc.arrayLayers) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region mipLevel or arrayLayer out of range"};
        }
        if (update.extent.width == 0u || update.extent.height == 0u || update.extent.depth == 0u) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region extent must be nonzero"};
        }
        if (update.offset.x < 0 || update.offset.y < 0 || update.offset.z < 0) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region offset must be non-negative"};
        }
        const uint32_t mipW = update.mipLevel >= 32u ? 1u : std::max(1u, desc.extent.width >> update.mipLevel);
        const uint32_t mipH = update.mipLevel >= 32u ? 1u : std::max(1u, desc.extent.height >> update.mipLevel);
        const uint32_t mipD = update.mipLevel >= 32u ? 1u : std::max(1u, desc.extent.depth >> update.mipLevel);
        if (static_cast<uint32_t>(update.offset.x) >= mipW || static_cast<uint32_t>(update.offset.y) >= mipH ||
            static_cast<uint32_t>(update.offset.z) >= mipD ||
            update.extent.width > mipW - static_cast<uint32_t>(update.offset.x) ||
            update.extent.height > mipH - static_cast<uint32_t>(update.offset.y) ||
            update.extent.depth > mipD - static_cast<uint32_t>(update.offset.z)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region exceeds mip bounds"};
        }
        const auto &fmt = GetImageFormatInfo(desc.format);
        if (fmt.blockSize == 0u) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region format has invalid block size"};
        }
        const uint32_t bw      = std::max(1u, fmt.blockWidth);
        const uint32_t bh      = std::max(1u, fmt.blockHeight);
        const uint64_t blocksW = (static_cast<uint64_t>(update.extent.width) + bw - 1u) / bw;
        const uint64_t rows    = (static_cast<uint64_t>(update.extent.height) + bh - 1u) / bh;
        if (blocksW > std::numeric_limits<uint64_t>::max() / fmt.blockSize) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region row size overflows"};
        }
        const uint64_t tightRow = blocksW * fmt.blockSize;
        if (update.rowPitch != 0u && update.rowPitch < tightRow) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region rowPitch is smaller than tight row size"};
        }
        const uint64_t srcPitch = update.rowPitch != 0u ? static_cast<uint64_t>(update.rowPitch) : tightRow;
        if (rows == 0u || rows > std::numeric_limits<uint64_t>::max() / update.extent.depth) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region slice count overflows"};
        }
        const uint64_t totalSlices = rows * update.extent.depth;
        if (totalSlices == 0u) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region has zero rows"};
        }
        if (srcPitch > 0u && (totalSlices - 1u) > (std::numeric_limits<uint64_t>::max() - tightRow) / srcPitch) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region byte size overflows"};
        }
        const uint64_t minBytes = (totalSlices - 1u) * srcPitch + tightRow;
        if (update.pixels->size() < minBytes) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture sub-region pixel buffer is truncated"};
        }
        return std::nullopt;
    }

} // namespace sky::aurora
