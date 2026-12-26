#include <aurora/adaptor/renderer/SceneAssetSource.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>

namespace sky::aurora {
    namespace {
        float SrgbToLinear(float c)
        {
            c = std::clamp(c, 0.f, 1.f);
            return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
        }

        float HalfToFloat(uint16_t h)
        {
            const uint32_t sign = (uint32_t(h) & 0x8000u) << 16;
            const uint32_t exp  = (h >> 10) & 0x1fu;
            const uint32_t mant = h & 0x03ffu;
            uint32_t       bits = 0;
            if (exp == 0) {
                if (mant != 0) {
                    uint32_t m = mant;
                    int32_t  e = -14;
                    while ((m & 0x0400u) == 0) {
                        m <<= 1;
                        --e;
                    }
                    m &= 0x03ffu;
                    bits = sign | (uint32_t(e + 127) << 23) | (m << 13);
                } else {
                    bits = sign;
                }
            } else if (exp == 31) {
                bits = sign | 0x7f800000u | (mant << 13);
            } else {
                bits = sign | ((exp + 112u) << 23) | (mant << 13);
            }
            float out = 0.f;
            std::memcpy(&out, &bits, sizeof(out));
            return out;
        }

        // Decodes anchor texel 0 (always subset 0) of a 128-bit BC7 block for 1x1 mip average extraction.
        std::optional<Vector4> DecodeBc7Pixel0(const uint8_t block[16], bool srgb)
        {
            const uint32_t mode = static_cast<uint32_t>(std::countr_zero(block[0]));
            if (mode > 7u)
                return std::nullopt;
            struct ModeInfo {
                uint8_t ns, pb, rb, isb, cb, ab, epb, spb, ib, ib2;
            };
            static constexpr std::array<ModeInfo, 8> kModes{{
                {3, 4, 0, 0, 4, 0, 1, 0, 3, 0},
                {2, 6, 0, 0, 6, 0, 0, 1, 3, 0},
                {3, 6, 0, 0, 5, 0, 0, 0, 2, 0},
                {2, 6, 0, 0, 7, 0, 1, 0, 2, 0},
                {1, 0, 2, 1, 5, 6, 0, 0, 2, 3},
                {1, 0, 2, 0, 7, 8, 0, 0, 2, 2},
                {1, 0, 0, 0, 7, 7, 1, 0, 4, 0},
                {2, 6, 0, 0, 5, 5, 1, 0, 2, 0},
            }};
            const auto                              &m        = kModes[mode];
            uint32_t                                 pos      = mode + 1u;
            const auto                               readBits = [&](uint32_t count) -> uint32_t {
                uint32_t val = 0;
                for (uint32_t i = 0; i < count; ++i) {
                    const uint32_t bit = pos++;
                    val |= ((uint32_t(block[bit >> 3]) >> (bit & 7u)) & 1u) << i;
                }
                return val;
            };
            pos += m.pb;
            const uint32_t rot           = readBits(m.rb);
            const uint32_t isb           = readBits(m.isb);
            const uint32_t skipEndpoints = (2u * m.ns - 2u);
            uint32_t       e0[4]{0, 0, 0, 255};
            uint32_t       e1[4]{0, 0, 0, 255};
            for (uint32_t ch = 0; ch < 3u; ++ch) {
                e0[ch] = readBits(m.cb);
                e1[ch] = readBits(m.cb);
                pos += skipEndpoints * m.cb;
            }
            if (m.ab > 0) {
                e0[3] = readBits(m.ab);
                e1[3] = readBits(m.ab);
                pos += skipEndpoints * m.ab;
            }
            uint32_t p0 = 0, p1 = 0;
            if (m.epb) {
                p0 = readBits(1);
                p1 = readBits(1);
                pos += 2u * m.ns - 2u;
            } else if (m.spb) {
                p0 = p1 = readBits(1);
                pos += m.ns - 1u;
            }
            const auto unquantize = [](uint32_t v, uint32_t bits, uint32_t p, bool hasP) -> uint32_t {
                if (hasP) {
                    v = (v << 1) | p;
                    ++bits;
                }
                return bits >= 8u ? (v & 0xffu) : ((v << (8u - bits)) | (v >> (2u * bits - 8u)));
            };
            const bool hasP = m.epb || m.spb;
            for (uint32_t ch = 0; ch < 3u; ++ch) {
                e0[ch] = unquantize(e0[ch], m.cb, p0, hasP);
                e1[ch] = unquantize(e1[ch], m.cb, p1, hasP);
            }
            if (m.ab > 0) {
                e0[3] = unquantize(e0[3], m.ab, p0, hasP);
                e1[3] = unquantize(e1[3], m.ab, p1, hasP);
            }
            const uint32_t idx0 = readBits(m.ib - 1u);
            uint32_t       idx1 = idx0;
            if (m.ib2 > 0) {
                pos += 15u * m.ib;
                idx1 = readBits(m.ib2 - 1u);
            }
            const uint32_t colorIdx  = (m.ib2 > 0 && isb != 0) ? idx1 : idx0;
            const uint32_t colorBits = (m.ib2 > 0 && isb != 0) ? m.ib2 : m.ib;
            const uint32_t alphaIdx  = (m.ib2 > 0) ? (isb != 0 ? idx0 : idx1) : idx0;
            const uint32_t alphaBits = (m.ib2 > 0) ? (isb != 0 ? m.ib : m.ib2) : m.ib;
            const auto     weight    = [](uint32_t idx, uint32_t bits) -> uint32_t {
                static constexpr uint32_t kW2[4]{0, 21, 43, 64};
                static constexpr uint32_t kW3[8]{0, 9, 18, 27, 37, 46, 55, 64};
                static constexpr uint32_t kW4[16]{0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
                if (bits == 2u)
                    return kW2[idx & 3u];
                if (bits == 3u)
                    return kW3[idx & 7u];
                return kW4[idx & 15u];
            };
            const uint32_t cw = weight(colorIdx, colorBits);
            const uint32_t aw = weight(alphaIdx, alphaBits);
            uint32_t       rgba[4];
            for (uint32_t ch = 0; ch < 3u; ++ch)
                rgba[ch] = ((64u - cw) * e0[ch] + cw * e1[ch] + 32u) >> 6;
            rgba[3] = ((64u - aw) * e0[3] + aw * e1[3] + 32u) >> 6;
            if (rot >= 1u && rot <= 3u)
                std::swap(rgba[rot - 1u], rgba[3]);
            const auto toLin = [&](uint32_t ch) {
                const float v = static_cast<float>(ch) / 255.f;
                return srgb ? SrgbToLinear(v) : v;
            };
            return Vector4{toLin(rgba[0]), toLin(rgba[1]), toLin(rgba[2]), static_cast<float>(rgba[3]) / 255.f};
        }

        std::optional<Vector4> ComputeImageAverageColor(const RenderImageLayout &layout, const std::vector<uint8_t> &bytes)
        {
            if (layout.mipLevels == 0u || layout.mipLevels > 32u || bytes.empty())
                return std::nullopt;
            uint64_t lastOffset = 0;
            uint64_t lastSize   = 0;
            for (uint32_t mip = 0; mip < layout.mipLevels; ++mip) {
                const auto mipBytes = RenderImageMipByteSize(layout, mip);
                if (!mipBytes)
                    return std::nullopt;
                if (mip + 1u == layout.mipLevels)
                    lastSize = *mipBytes;
                else
                    lastOffset += *mipBytes;
            }
            if (lastOffset > bytes.size() || lastSize > bytes.size() - lastOffset)
                return std::nullopt;
            const uint8_t *data = bytes.data() + lastOffset;
            const uint32_t w    = std::max(1u, layout.width >> (layout.mipLevels - 1u));
            const uint32_t h    = std::max(1u, layout.height >> (layout.mipLevels - 1u));
            if (layout.format == RenderImageFormat::BC7_UNORM || layout.format == RenderImageFormat::BC7_SRGB) {
                if (lastSize < 16u)
                    return std::nullopt;
                return DecodeBc7Pixel0(data, layout.format == RenderImageFormat::BC7_SRGB);
            }
            if (layout.format == RenderImageFormat::RGBA8_UNORM || layout.format == RenderImageFormat::RGBA8_SRGB) {
                const uint64_t count = uint64_t(w) * h;
                if (count == 0u || lastSize < count * 4u)
                    return std::nullopt;
                const bool srgb = layout.format == RenderImageFormat::RGBA8_SRGB;
                double     sum[4]{0, 0, 0, 0};
                for (uint64_t i = 0; i < count; ++i) {
                    const uint8_t *px = data + i * 4u;
                    for (uint32_t c = 0; c < 3u; ++c) {
                        const float v = static_cast<float>(px[c]) / 255.f;
                        sum[c] += srgb ? SrgbToLinear(v) : v;
                    }
                    sum[3] += static_cast<float>(px[3]) / 255.f;
                }
                const double inv = 1.0 / static_cast<double>(count);
                return Vector4{static_cast<float>(sum[0] * inv), static_cast<float>(sum[1] * inv), static_cast<float>(sum[2] * inv),
                               static_cast<float>(sum[3] * inv)};
            }
            if (layout.format == RenderImageFormat::RGBA16_FLOAT) {
                const uint64_t count = uint64_t(w) * h;
                if (count == 0u || lastSize < count * 8u)
                    return std::nullopt;
                double sum[4]{0, 0, 0, 0};
                for (uint64_t i = 0; i < count; ++i) {
                    uint16_t raw[4];
                    std::memcpy(raw, data + i * 8u, sizeof(raw));
                    for (uint32_t c = 0; c < 4u; ++c) {
                        const float v = HalfToFloat(raw[c]);
                        if (std::isfinite(v))
                            sum[c] += std::max(0.f, v);
                    }
                }
                const double inv = 1.0 / static_cast<double>(count);
                return Vector4{static_cast<float>(sum[0] * inv), static_cast<float>(sum[1] * inv), static_cast<float>(sum[2] * inv),
                               static_cast<float>(sum[3] * inv)};
            }
            return std::nullopt;
        }
    } // namespace

    std::variant<RendererError, RenderResourcePayload> ConvertSceneImage(const Asset<Texture> &asset, RendererInfo info, SceneImageUsage usage)
    {
        if (usage != SceneImageUsage::ENVIRONMENT && usage != SceneImageUsage::MATERIAL)
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Unknown scene image usage"};
        const auto &data         = asset.Data();
        const auto  renderFormat = PixelFormatToRenderImage(data.format);
        const bool  envValid     = data.format == PixelFormat::RGBA8_UNORM || data.format == PixelFormat::RGBA16_SFLOAT;
        const bool  formatValid  = usage == SceneImageUsage::ENVIRONMENT ? envValid : renderFormat.has_value();
        if (data.type != ImageAssetType::TEXTURE_2D || data.depth != 1 || data.arrayLayers != 1 || !formatValid) {
            return RendererError{.code    = RendererErrorCode::UNSUPPORTED,
                                 .message = usage == SceneImageUsage::ENVIRONMENT
                                                ? "Environment inputs require linear RGBA8/RGBA16_FLOAT 2D images"
                                                : "Material textures require RGBA8/RGBA16_FLOAT/BC5/BC7/ASTC 2D images"};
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
            return RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Environment image metadata or byte budget is invalid"};
        }
        RenderResourcePayload result;
        result.resource       = {.product      = asset.GetUuid(),
                                 .revision     = 1,
                                 .usageVariant = usage == SceneImageUsage::ENVIRONMENT ? 2u : 3u,
                                 .deviceEpoch  = info.deviceEpoch};
        result.format         = Name(usage == SceneImageUsage::ENVIRONMENT ? "linear-environment" : "material-image");
        result.metadata.image = layout;
        result.bytes.resize(*bytes);
        std::vector<std::pair<uint64_t, uint64_t>> ranges;
        uint64_t                                   destination = 0;
        for (uint32_t mip = 0; mip < data.mipLevels; ++mip) {
            const auto     found    = std::ranges::find_if(data.slices, [&](const auto &slice) { return slice.mipLevel == mip; });
            const auto     mipBytes = RenderImageMipByteSize(layout, mip);
            const uint64_t size     = mipBytes ? *mipBytes : 0u;
            if (found == data.slices.end() || (found->layer != 0u) || (found->depth != 0u) || found->size != size || found->offset > data.dataSize ||
                size > data.dataSize - found->offset ||
                std::ranges::any_of(ranges, [&](auto range) { return found->offset < range.second && range.first < found->offset + size; })) {
                return RendererError{.code    = RendererErrorCode::INVALID_ARGUMENT,
                                     .message = "Environment mip slices are incomplete, overlapping or out of bounds"};
            }
            ranges.emplace_back(found->offset, found->offset + size);
            if (data.rawData.empty()) {
                const auto bulk = asset.ReadBulk(found->offset, size);
                if (bulk.size() != size) {
                    return RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Environment mip bulk read is incomplete"};
                }
                std::memcpy(result.bytes.data() + destination, bulk.data(), size);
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
        if (usage == SceneImageUsage::MATERIAL) {
            result.metadata.averageColor = ComputeImageAverageColor(layout, result.bytes);
        }
        return result;
    }
} // namespace sky::aurora
