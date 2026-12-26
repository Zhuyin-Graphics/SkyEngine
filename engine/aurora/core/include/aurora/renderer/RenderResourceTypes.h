#pragma once

#include <algorithm>
#include <aurora/renderer/RenderRasterData.h>
#include <aurora/renderer/RenderResourceHandles.h>
#include <aurora/renderer/RendererTypes.h>
#include <bit>
#include <cmath>
#include <core/name/Name.h>
#include <core/shapes/AABB.h>
#include <core/util/Uuid.h>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace sky::aurora {

    struct RenderResourceBinding {
        RenderResourceKey resource;
        uint64_t          bindingRevision = 0;
    };

    struct RenderImageLayout {
        uint32_t    width = 0, height = 0, mipLevels = 1, arrayLayers = 1;
        PixelFormat format = PixelFormat::RGBA8_UNORM;
    };
    inline std::optional<uint64_t> RenderImageMipByteSize(const RenderImageLayout &image, uint32_t mip)
    {
        const auto pf = image.format;
        if (pf == PixelFormat::UNDEFINED || pf >= PixelFormat::MAX || !image.width || !image.height || mip >= image.mipLevels)
            return {};
        const auto    &info = GetImageFormatInfo(pf);
        const uint32_t w    = std::max(1u, image.width >> mip);
        const uint32_t h    = std::max(1u, image.height >> mip);
        const uint64_t bx   = (uint64_t(w) + std::max(1u, info.blockWidth) - 1) / std::max(1u, info.blockWidth);
        const uint64_t by   = (uint64_t(h) + std::max(1u, info.blockHeight) - 1) / std::max(1u, info.blockHeight);
        if (bx > UINT64_MAX / std::max<uint64_t>(1, by))
            return {};
        const uint64_t blocks = bx * by;
        if (blocks > UINT64_MAX / std::max<uint64_t>(1, info.blockSize))
            return {};
        return blocks * info.blockSize;
    }
    // Complete 2D payloads are tightly packed, layer-major then mip-major, with no row padding.
    inline std::optional<uint64_t> RenderImageByteSize(const RenderImageLayout &image)
    {
        const auto pf = image.format;
        if (!image.width || !image.height || !image.arrayLayers || !image.mipLevels ||
            image.mipLevels > std::bit_width(std::max(image.width, image.height)) || pf == PixelFormat::UNDEFINED || pf >= PixelFormat::MAX)
            return {};
        uint64_t bytes = 0;
        for (uint32_t mip = 0; mip < image.mipLevels; ++mip) {
            const auto mipBytes = RenderImageMipByteSize(image, mip);
            if (!mipBytes || *mipBytes > UINT64_MAX - bytes)
                return {};
            bytes += *mipBytes;
        }
        if (bytes > UINT64_MAX / image.arrayLayers)
            return {};
        return bytes * image.arrayLayers;
    }
    struct RenderResourceMetadata {
        std::optional<AABB>              bounds;
        std::vector<float>               lodDistances;
        std::optional<RenderImageLayout> image;
        std::vector<uint32_t>            lodSectionCounts;
    };

    inline bool IsValidRenderResourceMetadata(const RenderResourceMetadata &metadata)
    {
        if (metadata.lodDistances.size() > 7 || metadata.lodSectionCounts.size() > 8 ||
            (metadata.image && !RenderImageByteSize(*metadata.image)))
            return false;
        float previous = 0;
        for (float distance : metadata.lodDistances) {
            if (!std::isfinite(distance) || distance <= previous)
                return false;
            previous = distance;
        }
        if (!metadata.bounds)
            return true;
        const auto &box = *metadata.bounds;
        return std::isfinite(box.min.x) && std::isfinite(box.min.y) && std::isfinite(box.min.z) && std::isfinite(box.max.x) &&
               std::isfinite(box.max.y) && std::isfinite(box.max.z) && box.min.x <= box.max.x && box.min.y <= box.max.y && box.min.z <= box.max.z;
    }

    struct ResourceStateChanged {
        RenderResourceKey resource;
        ResidencyState    state            = ResidencyState::UNLOADED;
        uint64_t          submissionSerial = 0;
        RendererError     error; // meaningful for FAILED
    };

} // namespace sky::aurora
