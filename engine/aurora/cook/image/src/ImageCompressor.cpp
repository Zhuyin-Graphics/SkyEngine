//
// Block compression via registered IImageBlockEncoder plugins (see ImageCompressor.h).
//

#include <aurora/cook/image/ImageCompressor.h>

#include <aurora/cook/image/IImageBlockEncoder.h>
#include <core/logger/Logger.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <vector>

static const char *TAG = "AuroraImageCompressor";

namespace sky::aurora::cook {

    void ImageCompressor::DoWork()
    {
        succeeded = false;
        error.clear();

        const auto clearOutputMip = [this]() {
            if (payload.compressed && payload.mip < payload.compressed->mips.size()) {
                auto &dst = payload.compressed->mips[payload.mip];
                dst.data.reset();
                dst.dataLength = 0;
                dst.rowPitch   = 0;
            }
        };

        if (!ValidateImageCookSettings(payload.config, error)) {
            clearOutputMip();
            LOG_E(TAG, "%s", error.c_str());
            return;
        }

        const PixelFormat targetFormat = ResolveImageFormat(payload.config);
        const auto       &info         = GetImageFormatInfo(targetFormat);
        if (!info.isCompressed) {
            succeeded = true;
            return;
        }

        if (!payload.image || !payload.compressed || payload.mip >= payload.image->mips.size() || payload.mip >= payload.compressed->mips.size()) {
            clearOutputMip();
            error = "image compression payload is missing or mip index is out of range";
            LOG_E(TAG, "%s", error.c_str());
            return;
        }
        if (payload.image->format != PixelFormat::RGBA8_UNORM && payload.image->format != PixelFormat::RGBA8_SRGB) {
            clearOutputMip();
            error = "LDR block compression requires RGBA8 input format";
            LOG_E(TAG, "%s", error.c_str());
            return;
        }

        const ImageMipData &src = payload.image->mips[payload.mip];
        if (!src.data || src.width == 0 || src.height == 0 || src.depth != 1) {
            clearOutputMip();
            error = "image compression requires a non-empty 2D mip slice";
            LOG_E(TAG, "%s", error.c_str());
            return;
        }

        const uint64_t minRowBytes = static_cast<uint64_t>(src.width) * 4u;
        if (src.rowPitch < minRowBytes || static_cast<uint64_t>(src.rowPitch) * src.height > src.dataLength) {
            clearOutputMip();
            error = "image compression source mip stride or buffer length is invalid";
            LOG_E(TAG, "%s", error.c_str());
            return;
        }

        const auto encoder = ImageBlockEncoderRegistry::Get()->Acquire(payload.config.encode);
        if (!encoder) {
            clearOutputMip();
            error = FormatMissingBlockEncoderError(payload.config.encode);
            LOG_E(TAG, "%s", error.c_str());
            return;
        }

        const uint32_t blockW = info.blockWidth;
        const uint32_t blockH = info.blockHeight;
        if (blockW == 0 || blockH == 0 || info.blockSize == 0) {
            clearOutputMip();
            error = "target compressed pixel format has invalid block dimensions";
            LOG_E(TAG, "%s", error.c_str());
            return;
        }

        const uint64_t blocksX64  = (static_cast<uint64_t>(src.width) + blockW - 1u) / blockW;
        const uint64_t blocksY64  = (static_cast<uint64_t>(src.height) + blockH - 1u) / blockH;
        const uint64_t extW64     = blocksX64 * blockW;
        const uint64_t extH64     = blocksY64 * blockH;
        const uint64_t dataSize64 = blocksX64 * blocksY64 * info.blockSize;
        if (extW64 > std::numeric_limits<uint32_t>::max() || extH64 > std::numeric_limits<uint32_t>::max() ||
            extW64 * 4u > std::numeric_limits<uint32_t>::max() || dataSize64 == 0 || dataSize64 > std::numeric_limits<uint32_t>::max()) {
            clearOutputMip();
            error = "image compression dimensions exceed supported bounds";
            LOG_E(TAG, "%s", error.c_str());
            return;
        }

        const uint32_t extW     = static_cast<uint32_t>(extW64);
        const uint32_t extH     = static_cast<uint32_t>(extH64);
        const uint32_t blocksX  = static_cast<uint32_t>(blocksX64);
        const uint32_t dataSize = static_cast<uint32_t>(dataSize64);

        // Block-aligned, edge-replicated surface for codecs requiring multiple-of-block extents.
        const uint8_t       *srcPtr    = src.data.get();
        uint32_t             srcStride = src.rowPitch;
        std::vector<uint8_t> padded;

        if (extW != src.width || extH != src.height) {
            padded.resize(static_cast<size_t>(extW) * extH * 4u);
            for (uint32_t y = 0; y < extH; ++y) {
                const uint8_t *row = srcPtr + static_cast<size_t>(std::min(y, src.height - 1u)) * srcStride;
                uint8_t       *dst = padded.data() + static_cast<size_t>(y) * extW * 4u;
                for (uint32_t x = 0; x < extW; ++x) {
                    std::memcpy(dst + static_cast<size_t>(x) * 4u, row + static_cast<size_t>(std::min(x, src.width - 1u)) * 4u, 4u);
                }
            }
            srcPtr    = padded.data();
            srcStride = extW * 4u;
        }

        auto &dst      = payload.compressed->mips[payload.mip];
        dst.rowPitch   = blocksX * info.blockSize;
        dst.dataLength = dataSize;
        dst.data       = std::make_unique<uint8_t[]>(dataSize);

        ImageBlockEncodeRequest encodeRequest{};
        encodeRequest.encode    = payload.config.encode;
        encodeRequest.quality   = payload.config.quality;
        encodeRequest.blockSize = blockW;
        encodeRequest.srgb      = payload.config.srgb;
        encodeRequest.hasAlpha  = payload.hasAlpha;
        encodeRequest.srcPixels = srcPtr;
        encodeRequest.srcStride = srcStride;
        encodeRequest.width     = extW;
        encodeRequest.height    = extH;
        encodeRequest.dstBlocks = dst.data.get();
        encodeRequest.dstSize   = dataSize;

        succeeded = encoder->Encode(encodeRequest, error);
        if (!succeeded) {
            if (error.empty()) {
                error = "image block encoder failed";
            }
            clearOutputMip();
            LOG_E(TAG, "%s", error.c_str());
        }
    }

} // namespace sky::aurora::cook
