#include <aurora/adaptor/renderer/SceneAssetSource.h>

#include "SceneAssetInternal.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace sky::aurora {
    namespace detail {
        bool ComputeSceneImageBulkSpan(const Asset<Texture> &asset,
                                       RendererInfo          info,
                                       SceneImageUsage       usage,
                                       bool                 &outNeedsBulk,
                                       uint64_t             &outOffset,
                                       uint64_t             &outSize,
                                       RendererError        &outError)
        {
            outNeedsBulk = false;
            outOffset    = 0;
            outSize      = 0;
            if (usage != SceneImageUsage::ENVIRONMENT && usage != SceneImageUsage::MATERIAL) {
                outError = RendererError{RendererErrorCode::INVALID_ARGUMENT, "Unknown scene image usage"};
                return false;
            }
            const auto &data         = asset.Data();
            const auto  renderFormat = PixelFormatToRenderImage(data.format);
            const bool  envValid     = data.format == PixelFormat::RGBA8_UNORM || data.format == PixelFormat::RGBA16_SFLOAT;
            const bool  formatValid  = usage == SceneImageUsage::ENVIRONMENT ? envValid : renderFormat.has_value();
            if (data.type != ImageAssetType::TEXTURE_2D || data.depth != 1 || data.arrayLayers != 1 || !formatValid) {
                outError = RendererError{.code    = RendererErrorCode::UNSUPPORTED,
                                         .message = usage == SceneImageUsage::ENVIRONMENT
                                                        ? "Environment inputs require linear RGBA8/RGBA16_FLOAT 2D images"
                                                        : "Material textures require RGBA8/RGBA16_FLOAT/BC5/BC7/ASTC 2D images"};
                return false;
            }
            const RenderImageLayout layout{.width       = data.width,
                                           .height      = data.height,
                                           .mipLevels   = data.mipLevels,
                                           .arrayLayers = data.arrayLayers,
                                           .format      = *renderFormat};
            const auto              bytes = RenderImageByteSize(layout);
            if (!asset.GetUuid() || (info.deviceEpoch == 0u) || data.version != ImageAssetData::CURRENT_VERSION || !bytes ||
                *bytes > 64ull * 1024 * 1024 || data.dataSize > 64ull * 1024 * 1024 || data.slices.size() != data.mipLevels ||
                (!data.rawData.empty() && data.rawData.size() != data.dataSize)) {
                outError = RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Environment image metadata or byte budget is invalid"};
                return false;
            }
            std::vector<std::pair<uint64_t, uint64_t>> ranges;
            uint64_t                                   minOffset = std::numeric_limits<uint64_t>::max();
            uint64_t                                   maxEnd    = 0;
            for (uint32_t mip = 0; mip < data.mipLevels; ++mip) {
                const auto     found    = std::ranges::find_if(data.slices, [&](const auto &slice) { return slice.mipLevel == mip; });
                const auto     mipBytes = RenderImageMipByteSize(layout, mip);
                const uint64_t size     = mipBytes ? *mipBytes : 0u;
                if (found == data.slices.end() || (found->layer != 0u) || (found->depth != 0u) || found->size != size ||
                    found->offset > data.dataSize || size > data.dataSize - found->offset ||
                    std::ranges::any_of(ranges, [&](auto range) { return found->offset < range.second && range.first < found->offset + size; })) {
                    outError = RendererError{.code    = RendererErrorCode::INVALID_ARGUMENT,
                                             .message = "Environment mip slices are incomplete, overlapping or out of bounds"};
                    return false;
                }
                ranges.emplace_back(found->offset, found->offset + size);
                if (size > 0) {
                    minOffset = std::min<uint64_t>(minOffset, found->offset);
                    maxEnd    = std::max<uint64_t>(maxEnd, static_cast<uint64_t>(found->offset) + size);
                }
            }
            if (data.rawData.empty() && minOffset < maxEnd) {
                outNeedsBulk = true;
                outOffset    = minOffset;
                outSize      = maxEnd - minOffset;
            }
            return true;
        }

        std::variant<RendererError, RenderResourcePayload> ConvertSceneImageWithBulk(const Asset<Texture>    &asset,
                                                                                     RendererInfo             info,
                                                                                     SceneImageUsage          usage,
                                                                                     std::span<const uint8_t> bulkBytes,
                                                                                     uint64_t                 bulkBaseOffset)
        {
            bool          needsBulk = false;
            uint64_t      spanOff   = 0;
            uint64_t      spanSize  = 0;
            RendererError error;
            if (!ComputeSceneImageBulkSpan(asset, info, usage, needsBulk, spanOff, spanSize, error)) {
                return error;
            }
            const auto             &data         = asset.Data();
            const auto              renderFormat = PixelFormatToRenderImage(data.format);
            const RenderImageLayout layout{.width       = data.width,
                                           .height      = data.height,
                                           .mipLevels   = data.mipLevels,
                                           .arrayLayers = data.arrayLayers,
                                           .format      = *renderFormat};
            const auto              bytes = RenderImageByteSize(layout);

            RenderResourcePayload result;
            result.resource       = {.product      = asset.GetUuid(),
                                     .revision     = 1,
                                     .usageVariant = usage == SceneImageUsage::ENVIRONMENT ? 2u : 3u,
                                     .deviceEpoch  = info.deviceEpoch};
            result.format         = Name(usage == SceneImageUsage::ENVIRONMENT ? "linear-environment" : "material-image");
            result.metadata.image = layout;
            result.bytes.resize(*bytes);

            uint64_t destination = 0;
            for (uint32_t mip = 0; mip < data.mipLevels; ++mip) {
                const auto     found = std::ranges::find_if(data.slices, [&](const auto &slice) { return slice.mipLevel == mip; });
                const uint64_t size  = found->size;
                if (data.rawData.empty()) {
                    if (size > 0) {
                        if (found->offset < bulkBaseOffset) {
                            return RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Environment mip bulk read is incomplete"};
                        }
                        const uint64_t rel = found->offset - bulkBaseOffset;
                        if (rel > bulkBytes.size() || size > bulkBytes.size() - rel) {
                            return RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Environment mip bulk read is incomplete"};
                        }
                        std::memcpy(result.bytes.data() + destination, bulkBytes.data() + rel, size);
                    }
                } else {
                    std::memcpy(result.bytes.data() + destination, data.rawData.data() + found->offset, size);
                }
                destination += size;
            }
            if (usage == SceneImageUsage::ENVIRONMENT && layout.format == RenderImageFormat::RGBA16_FLOAT) {
                for (size_t offset = 0; offset < result.bytes.size(); offset += sizeof(uint16_t)) {
                    uint16_t value;
                    std::memcpy(&value, result.bytes.data() + offset, sizeof(value));
                    if ((value & 0x7c00) == 0x7c00 || (((value & 0x8000) != 0) && ((value & 0x7fff) != 0))) {
                        return RendererError{.code    = RendererErrorCode::INVALID_ARGUMENT,
                                             .message = "Environment radiance must be finite and nonnegative"};
                    }
                }
            }
            return result;
        }
    } // namespace detail

    std::variant<RendererError, RenderResourcePayload> ConvertSceneImage(const Asset<Texture> &asset, RendererInfo info, SceneImageUsage usage)
    {
        bool          needsBulk = false;
        uint64_t      spanOff   = 0;
        uint64_t      spanSize  = 0;
        RendererError error;
        if (!detail::ComputeSceneImageBulkSpan(asset, info, usage, needsBulk, spanOff, spanSize, error)) {
            return error;
        }
        std::vector<uint8_t> bulk;
        if (needsBulk) {
            bulk = asset.ReadBulk(spanOff, spanSize);
            if (bulk.size() != spanSize) {
                return RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Environment mip bulk read is incomplete"};
            }
        }
        return detail::ConvertSceneImageWithBulk(asset, info, usage, bulk, spanOff);
    }
} // namespace sky::aurora
