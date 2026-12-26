#include <aurora/adaptor/renderer/AssetResourceFeeder.h>

#include "AssetResourceFeederImpl.h"

#include <framework/asset/AssetBulkCodec.h>

#include <algorithm>
#include <cstring>
#include <limits>

namespace sky::aurora {

    namespace {

        bool IsSupportedMaterialTextureFormat(PixelFormat format)
        {
            switch (format) {
            case PixelFormat::RGBA8_UNORM:
            case PixelFormat::RGBA16_SFLOAT:
            case PixelFormat::RGBA8_SRGB:
            case PixelFormat::BC5_UNORM_BLOCK:
            case PixelFormat::BC7_UNORM_BLOCK:
            case PixelFormat::BC7_SRGB_BLOCK:
            case PixelFormat::ASTC_4x4_UNORM_BLOCK:
            case PixelFormat::ASTC_4x4_SRGB_BLOCK:
            case PixelFormat::ASTC_6x6_UNORM_BLOCK:
            case PixelFormat::ASTC_6x6_SRGB_BLOCK:
            case PixelFormat::ASTC_8x8_UNORM_BLOCK:
            case PixelFormat::ASTC_8x8_SRGB_BLOCK: return true;
            default: return false;
            }
        }

    } // namespace

    namespace detail {

        bool ComputeSceneImageBulkSpan(const Asset<Texture> &asset,
                                       RendererInfo          info,
                                       SceneImageUsage       usage,
                                       bool                 &outNeedsBulk,
                                       uint64_t             &outOffset,
                                       uint64_t             &outSize,
                                       RendererError        &outError)
        {
            (void)info;
            outNeedsBulk = false;
            outOffset    = 0;
            outSize      = 0;
            if (usage != SceneImageUsage::ENVIRONMENT && usage != SceneImageUsage::MATERIAL) {
                outError = RendererError{RendererErrorCode::INVALID_ARGUMENT, "Unknown scene image usage"};
                return false;
            }
            const auto &data        = asset.Data();
            const bool  envValid    = data.format == PixelFormat::RGBA8_UNORM || data.format == PixelFormat::RGBA16_SFLOAT;
            const bool  formatValid = usage == SceneImageUsage::ENVIRONMENT ? envValid : IsSupportedMaterialTextureFormat(data.format);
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
                                           .format      = data.format};
            const auto              bytes = RenderImageByteSize(layout);
            if (!asset.GetUuid() || data.version != ImageAssetData::CURRENT_VERSION || !bytes || *bytes > 64ull * 1024 * 1024 ||
                data.dataSize > 64ull * 1024 * 1024 || data.slices.size() != data.mipLevels ||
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

        std::variant<RendererError, DecodedTextureData> ConvertSceneTextureDataWithBulk(const Asset<Texture>    &asset,
                                                                                        RendererInfo             info,
                                                                                        SceneImageUsage          usage,
                                                                                        std::span<const uint8_t> bulkBytes,
                                                                                        uint64_t                 bulkBaseOffset,
                                                                                        RenderImageLayout       *outLayout)
        {
            bool          needsBulk = false;
            uint64_t      spanOff   = 0;
            uint64_t      spanSize  = 0;
            RendererError error;
            if (!ComputeSceneImageBulkSpan(asset, info, usage, needsBulk, spanOff, spanSize, error)) {
                return error;
            }

            const auto             &data = asset.Data();
            const RenderImageLayout layout{.width       = data.width,
                                           .height      = data.height,
                                           .mipLevels   = data.mipLevels,
                                           .arrayLayers = data.arrayLayers,
                                           .format      = data.format};

            DecodedTextureData result;
            result.desc.imageType   = ImageType::IMAGE_2D;
            result.desc.format      = data.format;
            result.desc.extent      = {data.width, data.height, 1u};
            result.desc.mipLevels   = data.mipLevels;
            result.desc.arrayLayers = data.arrayLayers;
            result.desc.samples     = SampleCount::X1;
            result.desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
            result.desc.memory      = MemoryType::GPU_ONLY;
            result.mips.reserve(data.mipLevels);

            for (uint32_t mip = 0; mip < data.mipLevels; ++mip) {
                const auto     found = std::ranges::find_if(data.slices, [&](const auto &slice) { return slice.mipLevel == mip; });
                const uint64_t size  = found->size;

                DecodedImageMip entry;
                entry.mipLevel   = mip;
                entry.arrayLayer = 0;
                entry.extent     = {std::max(1u, data.width >> mip), std::max(1u, data.height >> mip), 1u};
                entry.rowPitch   = 0;
                entry.bytes.resize(size);

                if (size > 0) {
                    if (data.rawData.empty()) {
                        if (found->offset < bulkBaseOffset) {
                            return RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Environment mip bulk read is incomplete"};
                        }
                        const uint64_t rel = found->offset - bulkBaseOffset;
                        if (rel > bulkBytes.size() || size > bulkBytes.size() - rel) {
                            return RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Environment mip bulk read is incomplete"};
                        }
                        std::memcpy(entry.bytes.data(), bulkBytes.data() + rel, size);
                    } else {
                        std::memcpy(entry.bytes.data(), data.rawData.data() + found->offset, size);
                    }
                }

                if (usage == SceneImageUsage::ENVIRONMENT && data.format == PixelFormat::RGBA16_SFLOAT) {
                    for (size_t offset = 0; offset < entry.bytes.size(); offset += sizeof(uint16_t)) {
                        uint16_t value = 0;
                        std::memcpy(&value, entry.bytes.data() + offset, sizeof(value));
                        if ((value & 0x7c00u) == 0x7c00u || (((value & 0x8000u) != 0u) && ((value & 0x7fffu) != 0u))) {
                            return RendererError{.code    = RendererErrorCode::INVALID_ARGUMENT,
                                                 .message = "Environment radiance must be finite and nonnegative"};
                        }
                    }
                }
                result.mips.push_back(std::move(entry));
            }

            if (outLayout) {
                *outLayout = layout;
            }
            return result;
        }

    } // namespace detail

    std::variant<RendererError, DecodedTextureData>
    ConvertSceneTextureData(const Asset<Texture> &asset, RendererInfo info, SceneImageUsage usage, RenderImageLayout *outLayout)
    {
        bool          needsBulk = false;
        uint64_t      spanOff   = 0;
        uint64_t      spanSize  = 0;
        RendererError error;
        if (!detail::ComputeSceneImageBulkSpan(asset, info, usage, needsBulk, spanOff, spanSize, error)) {
            return error;
        }
        std::vector<uint8_t> bulk;
        if (needsBulk && !ReadBulkExact(asset, spanOff, spanSize, bulk)) {
            return RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Environment mip bulk read is incomplete"};
        }
        return detail::ConvertSceneTextureDataWithBulk(asset, info, usage, bulk, spanOff, outLayout);
    }

} // namespace sky::aurora
