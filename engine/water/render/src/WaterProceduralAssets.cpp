//
// Created on 2026/12/29.
//

#include "WaterRenderInternal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <water/geometry/InfiniteOceanGeometry.h>

namespace sky::water {
    namespace {
        uint32_t HashU32(uint32_t x, uint32_t y, uint32_t seed) noexcept
        {
            uint32_t h = x * 374761393u + y * 668265263u + seed * 2147483647u;
            h          = (h ^ (h >> 13u)) * 1274126177u;
            return h ^ (h >> 16u);
        }

        float HashFloat(uint32_t x, uint32_t y, uint32_t seed) noexcept
        {
            return static_cast<float>(HashU32(x, y, seed) & 0xFFFFFFu) * (1.f / 16777216.f);
        }

        void EvalPeriodicNoiseGrad(float u, float v, uint32_t period, uint32_t seed, float &valOut, float &dxOut, float &dyOut) noexcept
        {
            const float    pf = static_cast<float>(period);
            const float    px = u * pf;
            const float    py = v * pf;
            const float    ix = std::floor(px);
            const float    iy = std::floor(py);
            const float    fx = px - ix;
            const float    fy = py - iy;
            const uint32_t x0 = static_cast<uint32_t>(static_cast<int32_t>(ix) % static_cast<int32_t>(period));
            const uint32_t y0 = static_cast<uint32_t>(static_cast<int32_t>(iy) % static_cast<int32_t>(period));
            const uint32_t x1 = (x0 + 1u) % period;
            const uint32_t y1 = (y0 + 1u) % period;

            const float ux  = fx * fx * fx * (fx * (fx * 6.f - 15.f) + 10.f);
            const float uy  = fy * fy * fy * (fy * (fy * 6.f - 15.f) + 10.f);
            const float dux = 30.f * fx * fx * (fx * (fx - 2.f) + 1.f);
            const float duy = 30.f * fy * fy * (fy * (fy - 2.f) + 1.f);

            const float a  = HashFloat(x0, y0, seed);
            const float b  = HashFloat(x1, y0, seed);
            const float c  = HashFloat(x0, y1, seed);
            const float d  = HashFloat(x1, y1, seed);
            const float k1 = b - a;
            const float k2 = c - a;
            const float k3 = a - b - c + d;

            valOut = a + k1 * ux + k2 * uy + k3 * ux * uy;
            dxOut  = (k1 + k3 * uy) * dux * pf;
            dyOut  = (k2 + k3 * ux) * duy * pf;
        }

        float EvalPeriodicVoronoiEdge(float u, float v, uint32_t period, uint32_t seed) noexcept
        {
            const float   pf = static_cast<float>(period);
            const float   px = u * pf;
            const float   py = v * pf;
            const int32_t bx = static_cast<int32_t>(std::floor(px));
            const int32_t by = static_cast<int32_t>(std::floor(py));
            const float   fx = px - static_cast<float>(bx);
            const float   fy = py - static_cast<float>(by);
            const int32_t pI = static_cast<int32_t>(period);

            float d1 = 1e6f;
            float d2 = 1e6f;
            for (int32_t oy = -1; oy <= 1; ++oy) {
                for (int32_t ox = -1; ox <= 1; ++ox) {
                    const uint32_t cx = static_cast<uint32_t>(((bx + ox) % pI + pI) % pI);
                    const uint32_t cy = static_cast<uint32_t>(((by + oy) % pI + pI) % pI);
                    const float    rx = static_cast<float>(ox) + 0.14f + 0.72f * HashFloat(cx, cy, seed);
                    const float    ry = static_cast<float>(oy) + 0.14f + 0.72f * HashFloat(cx, cy, seed ^ 0x9E3779B9u);
                    const float    dx = rx - fx;
                    const float    dy = ry - fy;
                    const float    d  = std::sqrt(dx * dx + dy * dy);
                    if (d < d1) {
                        d2 = d1;
                        d1 = d;
                    } else if (d < d2) {
                        d2 = d;
                    }
                }
            }
            return std::max(0.f, d2 - d1);
        }

        template <class MapT, class KeyT>
        void EvictCacheIfFull(MapT &cache, size_t maxEntries, const KeyT &incomingKey, uint64_t currentTick)
        {
            if (cache.size() < maxEntries || cache.contains(incomingKey))
                return;
            std::erase_if(cache, [&](const auto &entry) { return entry.second.lastUsedSeq < currentTick; });
            if (cache.size() >= maxEntries && !cache.empty())
                cache.erase(cache.begin());
        }
    } // namespace

    namespace detail {
        const WaterDetailMipChain &GetWaterDetailMipChain256()
        {
            static const WaterDetailMipChain chain = [] {
                constexpr uint32_t   kSize = 256u;
                WaterDetailMipChain  result;
                std::vector<uint8_t> prevMip(static_cast<size_t>(kSize) * kSize * 4u);
                const auto           toByte = [](float x) noexcept -> uint8_t {
                    return static_cast<uint8_t>(std::clamp(std::lround(std::clamp(x, 0.f, 1.f) * 255.f), 0l, 255l));
                };
                const auto smoothstep = [](float edge0, float edge1, float x) noexcept -> float {
                    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.f, 1.f);
                    return t * t * (3.f - 2.f * t);
                };

                for (uint32_t y = 0u; y < kSize; ++y) {
                    const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(kSize);
                    for (uint32_t x = 0u; x < kSize; ++x) {
                        const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(kSize);

                        constexpr std::array<uint32_t, 4> kPeriods = {{6u, 12u, 24u, 48u}};
                        constexpr std::array<float, 4>    kWeights = {{1.0f, 0.56f, 0.30f, 0.16f}};
                        float                             gx       = 0.f;
                        float                             gy       = 0.f;
                        float                             fbm      = 0.f;
                        for (size_t o = 0u; o < kPeriods.size(); ++o) {
                            float val = 0.f;
                            float dx  = 0.f;
                            float dy  = 0.f;
                            EvalPeriodicNoiseGrad(u, v, kPeriods[o], static_cast<uint32_t>(11u + o * 17u), val, dx, dy);
                            const float invP = 1.f / static_cast<float>(kPeriods[o]);
                            gx += dx * invP * kWeights[o];
                            gy += dy * invP * kWeights[o];
                            fbm += val * (kWeights[o] / 2.02f);
                        }

                        const float vCoarse = EvalPeriodicVoronoiEdge(u, v, 8u, 101u);
                        const float vFine   = EvalPeriodicVoronoiEdge(u, v, 16u, 211u);
                        const float lace0   = 1.f - smoothstep(0.03f, 0.28f, vCoarse);
                        const float lace1   = 1.f - smoothstep(0.03f, 0.26f, vFine);
                        const float clump   = smoothstep(0.20f, 0.82f, fbm);
                        const float foam    = std::clamp(lace0 * 0.48f + lace1 * 0.34f + clump * 0.28f, 0.f, 1.f);

                        const float cWall0  = std::pow(1.f - std::clamp(vCoarse * 1.9f, 0.f, 1.f), 3.0f);
                        const float cWall1  = std::pow(1.f - std::clamp(vFine * 2.1f, 0.f, 1.f), 3.4f);
                        const float caustic = std::clamp(cWall0 * 0.65f + cWall1 * 0.55f, 0.f, 1.f);

                        const size_t idx = (static_cast<size_t>(y) * kSize + x) * 4u;
                        prevMip[idx + 0] = toByte(0.5f + gx * 0.34f);
                        prevMip[idx + 1] = toByte(0.5f + gy * 0.34f);
                        prevMip[idx + 2] = toByte(foam);
                        prevMip[idx + 3] = toByte(caustic);
                    }
                }

                uint64_t totalBytes = 0u;
                for (uint32_t mip = 0u; mip < 9u; ++mip) {
                    const uint32_t ext      = std::max(1u, kSize >> mip);
                    result.mipExtents[mip]  = ext;
                    result.mipOffsets[mip]  = totalBytes;
                    const uint64_t mipBytes = static_cast<uint64_t>(ext) * ext * 4u;
                    totalBytes += (mipBytes + 255ull) & ~255ull;
                }
                result.stagingBytes.assign(static_cast<size_t>(totalBytes), 0u);
                std::memcpy(result.stagingBytes.data() + result.mipOffsets[0], prevMip.data(), prevMip.size());

                for (uint32_t mip = 1u; mip < 9u; ++mip) {
                    const uint32_t       prevExt = result.mipExtents[mip - 1u];
                    const uint32_t       curExt  = result.mipExtents[mip];
                    std::vector<uint8_t> curMip(static_cast<size_t>(curExt) * curExt * 4u);
                    for (uint32_t y = 0u; y < curExt; ++y) {
                        for (uint32_t x = 0u; x < curExt; ++x) {
                            const size_t p00 = (static_cast<size_t>(y * 2u) * prevExt + (x * 2u)) * 4u;
                            const size_t p10 = (static_cast<size_t>(y * 2u) * prevExt + (x * 2u + 1u)) * 4u;
                            const size_t p01 = (static_cast<size_t>(y * 2u + 1u) * prevExt + (x * 2u)) * 4u;
                            const size_t p11 = (static_cast<size_t>(y * 2u + 1u) * prevExt + (x * 2u + 1u)) * 4u;
                            const size_t dst = (static_cast<size_t>(y) * curExt + x) * 4u;
                            for (size_t c = 0u; c < 4u; ++c) {
                                const uint32_t sum = prevMip[p00 + c] + prevMip[p10 + c] + prevMip[p01 + c] + prevMip[p11 + c];
                                curMip[dst + c]    = static_cast<uint8_t>((sum + 2u) >> 2u);
                            }
                        }
                    }
                    std::memcpy(result.stagingBytes.data() + result.mipOffsets[mip], curMip.data(), curMip.size());
                    prevMip = std::move(curMip);
                }
                return result;
            }();
            return chain;
        }

        const TemplateMeshCpu &GetPolarFunnelTemplateCpu(uint32_t tier)
        {
            static const std::array<TemplateMeshCpu, 4> kTiers = [] {
                constexpr std::array<std::pair<uint32_t, uint32_t>, 4> kDims  = {{{64u, 128u}, {40u, 80u}, {24u, 48u}, {12u, 24u}}};
                constexpr float                                        kGamma = 1.65f;
                std::array<TemplateMeshCpu, 4>                         out;
                for (size_t t = 0u; t < kDims.size(); ++t) {
                    const uint32_t rings   = kDims[t].first;
                    const uint32_t sectors = kDims[t].second;
                    auto          &mesh    = out[t];
                    mesh.vertices.reserve(static_cast<size_t>(rings + 1u) * (sectors + 1u));
                    mesh.indices.reserve(static_cast<size_t>(rings) * sectors * 6u);
                    for (uint32_t r = 0u; r <= rings; ++r) {
                        const float u      = static_cast<float>(r) / static_cast<float>(rings);
                        const float rRatio = std::pow(u, kGamma);
                        for (uint32_t s = 0u; s <= sectors; ++s) {
                            const float ang = static_cast<float>(s) / static_cast<float>(sectors);
                            mesh.vertices.push_back(WaterMeshVertex{{rRatio, ang, 0.f, 0.f}, {0.f, 1.f, 0.f, 0.f}});
                        }
                    }
                    const uint32_t stride = sectors + 1u;
                    for (uint32_t r = 0u; r < rings; ++r) {
                        for (uint32_t s = 0u; s < sectors; ++s) {
                            const uint16_t i00 = static_cast<uint16_t>(r * stride + s);
                            const uint16_t i10 = static_cast<uint16_t>(i00 + 1u);
                            const uint16_t i01 = static_cast<uint16_t>(i00 + stride);
                            const uint16_t i11 = static_cast<uint16_t>(i01 + 1u);
                            mesh.indices.push_back(i00);
                            mesh.indices.push_back(i10);
                            mesh.indices.push_back(i01);
                            mesh.indices.push_back(i10);
                            mesh.indices.push_back(i11);
                            mesh.indices.push_back(i01);
                        }
                    }
                    uint64_t h = HashBytesFnv1a64(mesh.vertices.data(), mesh.vertices.size() * sizeof(WaterMeshVertex));
                    h          = HashBytesFnv1a64(mesh.indices.data(), mesh.indices.size() * sizeof(uint16_t), h);
                    mesh.meshHash = (h == 0u) ? 1u : h;
                }
                return out;
            }();
            return kTiers[std::min<uint32_t>(tier, 3u)];
        }

        const TemplateMeshCpu &GetPlungingRibbonTemplateCpu(uint32_t tier)
        {
            static const std::array<TemplateMeshCpu, 4> kTiers = [] {
                constexpr std::array<std::pair<uint32_t, uint32_t>, 4> kDims = {{{144u, 72u}, {96u, 48u}, {56u, 28u}, {28u, 16u}}};
                std::array<TemplateMeshCpu, 4>                         out;
                for (size_t t = 0u; t < kDims.size(); ++t) {
                    const uint32_t     uSubdiv = kDims[t].first;
                    const uint32_t     vSubdiv = kDims[t].second;
                    std::vector<float> vCoords(vSubdiv + 1u, 0.f);
                    float              invSum = 0.f;
                    for (uint32_t j = 0u; j < vSubdiv; ++j) {
                        const float s       = (static_cast<float>(j) + 0.5f) / static_cast<float>(vSubdiv);
                        const float d       = (s - 0.565f) / 0.18f;
                        const float density = 1.0f + 2.8f * std::exp(-d * d);
                        invSum += 1.0f / density;
                        vCoords[j + 1u] = invSum;
                    }
                    for (uint32_t j = 1u; j <= vSubdiv; ++j)
                        vCoords[j] /= invSum;
                    vCoords[vSubdiv] = 1.f;

                    auto &mesh = out[t];
                    mesh.vertices.reserve(static_cast<size_t>(uSubdiv + 1u) * (vSubdiv + 1u));
                    mesh.indices.reserve(static_cast<size_t>(uSubdiv) * vSubdiv * 6u);
                    for (uint32_t j = 0u; j <= vSubdiv; ++j) {
                        const float v = vCoords[j];
                        for (uint32_t i = 0u; i <= uSubdiv; ++i) {
                            const float u = static_cast<float>(i) / static_cast<float>(uSubdiv);
                            mesh.vertices.push_back(WaterMeshVertex{{u, v, 0.f, 0.f}, {0.f, 1.f, 0.f, 0.f}});
                        }
                    }
                    const uint32_t stride = uSubdiv + 1u;
                    for (uint32_t j = 0u; j < vSubdiv; ++j) {
                        for (uint32_t i = 0u; i < uSubdiv; ++i) {
                            const uint16_t i00 = static_cast<uint16_t>(j * stride + i);
                            const uint16_t i10 = static_cast<uint16_t>(i00 + 1u);
                            const uint16_t i01 = static_cast<uint16_t>(i00 + stride);
                            const uint16_t i11 = static_cast<uint16_t>(i01 + 1u);
                            mesh.indices.push_back(i00);
                            mesh.indices.push_back(i10);
                            mesh.indices.push_back(i01);
                            mesh.indices.push_back(i10);
                            mesh.indices.push_back(i11);
                            mesh.indices.push_back(i01);
                        }
                    }
                    uint64_t h = HashBytesFnv1a64(mesh.vertices.data(), mesh.vertices.size() * sizeof(WaterMeshVertex));
                    h          = HashBytesFnv1a64(mesh.indices.data(), mesh.indices.size() * sizeof(uint16_t), h);
                    mesh.meshHash = (h == 0u) ? 1u : h;
                }
                return out;
            }();
            return kTiers[std::min<uint32_t>(tier, 3u)];
        }
    } // namespace detail

    std::variant<aurora::FrameError, aurora::GraphImageHandle>
    WaterRenderAccess::CreateFallback1x1(aurora::FrameGraphBuildContext &context, const char *label, aurora::ClearValue clearColor)
    {
        aurora::Image::Descriptor desc;
        desc.format        = aurora::PixelFormat::RGBA16_SFLOAT;
        desc.extent        = {1u, 1u, 1u};
        desc.usage         = aurora::ImageUsageFlagBit::RENDER_TARGET | aurora::ImageUsageFlagBit::SAMPLED;
        const auto created = context.CreateImage(desc);
        if (const auto *error = std::get_if<aurora::FrameError>(&created))
            return *error;
        const auto             handle = std::get<aurora::GraphImageHandle>(created);
        aurora::ClearImagePass clear;
        clear.image        = handle;
        clear.color        = clearColor;
        clear.profileLabel = label;
        if (auto cleared = context.ClearImage(std::move(clear)); std::holds_alternative<aurora::FrameError>(cleared))
            return std::get<aurora::FrameError>(cleared);
        return handle;
    }

    std::variant<aurora::FrameError, aurora::GraphImageHandle>
    WaterRenderAccess::EnsurePersistentColor1x1(aurora::FrameGraphBuildContext         &context,
                                                WaterRenderFeature::PersistentColor1x1 &slot,
                                                const char                             *label,
                                                std::array<uint8_t, 4>                  rgba8,
                                                aurora::ClearValue                      clearColor)
    {
        if (slot.supported) {
            aurora::Image::Descriptor desc;
            desc.format    = aurora::PixelFormat::RGBA8_UNORM;
            desc.extent    = {1u, 1u, 1u};
            desc.mipLevels = 1u;
            desc.usage     = aurora::ImageUsageFlagBit::SAMPLED | aurora::ImageUsageFlagBit::TRANSFER_DST;
            if (!slot.image.IsValid()) {
                auto created = context.CreatePersistentImage(desc);
                if (const auto *error = std::get_if<aurora::FrameError>(&created)) {
                    if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                        slot.supported = false;
                    } else {
                        return *error;
                    }
                } else {
                    slot.image = std::get<aurora::FramePersistentImage>(std::move(created));
                }
            }
            if (slot.supported) {
                auto imported = context.ImportPersistentImage(slot.image, aurora::ImageLayout::SHADER_READ_ONLY);
                if (const auto *error = std::get_if<aurora::FrameError>(&imported)) {
                    if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                        slot.supported = false;
                    } else {
                        return *error;
                    }
                } else {
                    const auto impInfo = std::get<aurora::FrameImportedImage>(imported);
                    if (!impInfo.initialized && slot.uploadedGraph != impInfo.image.graph) {
                        auto staged = context.Upload(std::as_bytes(std::span<const uint8_t>(rgba8)),
                                                     aurora::BufferUsageFlagBit::STORAGE, 256u);
                        if (const auto *error = std::get_if<aurora::FrameError>(&staged))
                            return *error;
                        const auto                  stageRange = std::get<aurora::RasterBufferRange>(staged);
                        aurora::BufferImageCopyPass copyPass;
                        copyPass.buffer    = stageRange.buffer;
                        copyPass.image     = impInfo.image;
                        copyPass.direction = aurora::ImageCopyDirection::BUFFER_TO_IMAGE;
                        copyPass.region    = aurora::BufferImageCopy{
                            .bufferOffset      = stageRange.offset,
                            .bufferRowLength   = 0u,
                            .bufferImageHeight = 0u,
                            .subRange          = {0u, 0u, 1u, aurora::AspectFlagBit::COLOR_BIT},
                            .imageOffset       = {0, 0, 0},
                            .imageExtent       = {1u, 1u, 1u},
                        };
                        copyPass.profileLabel = label;
                        if (auto res = context.Copy(std::move(copyPass)); std::holds_alternative<aurora::FrameError>(res))
                            return std::get<aurora::FrameError>(res);
                        if (auto res = context.Export(impInfo.image); std::holds_alternative<aurora::FrameError>(res))
                            return std::get<aurora::FrameError>(res);
                        slot.uploadedGraph = impInfo.image.graph;
                    }
                    return impInfo.image;
                }
            }
        }
        return CreateFallback1x1(context, label, clearColor);
    }

    std::variant<aurora::FrameError, aurora::GraphImageHandle>
    WaterRenderAccess::EnsureDetailTexture(WaterRenderFeature &feature, aurora::FrameGraphBuildContext &context)
    {
        aurora::GraphImageHandle detailTexHandle;
        if (feature.detailImageSupported) {
            constexpr uint32_t        kDetailSize = 256u;
            constexpr uint32_t        kDetailMips = 9u;
            aurora::Image::Descriptor detailDesc;
            detailDesc.format    = aurora::PixelFormat::RGBA8_UNORM;
            detailDesc.extent    = {kDetailSize, kDetailSize, 1u};
            detailDesc.mipLevels = kDetailMips;
            detailDesc.usage     = aurora::ImageUsageFlagBit::SAMPLED | aurora::ImageUsageFlagBit::TRANSFER_DST;
            if (!feature.detailImage.IsValid()) {
                auto created = context.CreatePersistentImage(detailDesc);
                if (const auto *error = std::get_if<aurora::FrameError>(&created)) {
                    if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                        feature.detailImageSupported = false;
                    } else {
                        return *error;
                    }
                } else {
                    feature.detailImage = std::get<aurora::FramePersistentImage>(std::move(created));
                }
            }
            if (feature.detailImageSupported) {
                auto imported = context.ImportPersistentImage(feature.detailImage, aurora::ImageLayout::SHADER_READ_ONLY);
                if (const auto *error = std::get_if<aurora::FrameError>(&imported)) {
                    if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                        feature.detailImageSupported = false;
                    } else {
                        return *error;
                    }
                } else {
                    const auto impInfo = std::get<aurora::FrameImportedImage>(imported);
                    detailTexHandle    = impInfo.image;
                    if (!impInfo.initialized && feature.detailImageUploadedGraph != detailTexHandle.graph) {
                        const auto &detailChain = detail::GetWaterDetailMipChain256();
                        auto        staged      = context.Upload(std::as_bytes(std::span<const uint8_t>(detailChain.stagingBytes)),
                                                                 aurora::BufferUsageFlagBit::STORAGE, 256u);
                        if (const auto *error = std::get_if<aurora::FrameError>(&staged))
                            return *error;
                        const auto stageRange = std::get<aurora::RasterBufferRange>(staged);
                        for (uint32_t mip = 0u; mip < kDetailMips; ++mip) {
                            const uint32_t              mipExt = detailChain.mipExtents[mip];
                            aurora::BufferImageCopyPass copyPass;
                            copyPass.buffer    = stageRange.buffer;
                            copyPass.image     = detailTexHandle;
                            copyPass.direction = aurora::ImageCopyDirection::BUFFER_TO_IMAGE;
                            copyPass.region    = aurora::BufferImageCopy{
                                .bufferOffset      = stageRange.offset + detailChain.mipOffsets[mip],
                                .bufferRowLength   = 0u,
                                .bufferImageHeight = 0u,
                                .subRange          = {mip, 0u, 1u, aurora::AspectFlagBit::COLOR_BIT},
                                .imageOffset       = {0, 0, 0},
                                .imageExtent       = {mipExt, mipExt, 1u},
                            };
                            copyPass.profileLabel = "water.detail.upload";
                            if (auto res = context.Copy(std::move(copyPass)); std::holds_alternative<aurora::FrameError>(res))
                                return std::get<aurora::FrameError>(res);
                        }
                        if (auto res = context.Export(detailTexHandle); std::holds_alternative<aurora::FrameError>(res))
                            return std::get<aurora::FrameError>(res);
                        feature.detailImageUploadedGraph = detailTexHandle.graph;
                    }
                }
            }
        }
        if (!detailTexHandle.graph) {
            return CreateFallback1x1(context, "water.detail.fallback", aurora::ClearValue{0.5f, 0.5f, 0.5f, 0.0f});
        }
        return detailTexHandle;
    }

    std::variant<aurora::FrameError, aurora::RasterBufferRange>
    WaterRenderAccess::UploadWaterBuffer(aurora::FrameGraphBuildContext &context,
                                         bool                           &persistentBuffersSupported,
                                         aurora::StagedPersistentBuffer &slot,
                                         detail::BuildBufferDedupMap    &dedup,
                                         std::span<const std::byte>      data,
                                         aurora::BufferUsageFlags        usage,
                                         aurora::CopyBufferState         finalState,
                                         uint64_t                        contentHash,
                                         const char                     *debugName,
                                         const char                     *copyLabel,
                                         uint64_t                        minCapacity)
    {
        const uint64_t dataBytes = static_cast<uint64_t>(data.size());
        if (const auto it = dedup.find(&slot);
            it != dedup.end() && it->second.size == dataBytes && (contentHash == 0u || it->second.hash == contentHash)) {
            return it->second.range;
        }

        if (persistentBuffersSupported) {
            aurora::StagedPersistentBuffer::UploadDesc desc{};
            desc.usage         = usage;
            desc.finalState    = finalState;
            desc.minCapacity   = minCapacity;
            desc.alignCapacity = 256u;
            desc.allowShrink   = false;
            desc.debugName     = debugName;
            desc.copyLabel     = copyLabel;
            auto res           = slot.EnsureUploaded(context, data, desc, contentHash);
            if (const auto *handle = std::get_if<aurora::GraphBufferHandle>(&res)) {
                const aurora::RasterBufferRange range{*handle, 0u, dataBytes};
                dedup[&slot] = {contentHash, dataBytes, range};
                return range;
            }
            const auto &error = std::get<aurora::FrameError>(res);
            if (error.code != aurora::FrameErrorCode::UNSUPPORTED) {
                return error;
            }
            persistentBuffersSupported = false;
            slot.Reset();
        }

        auto uploaded = context.Upload(data, usage);
        if (const auto *error = std::get_if<aurora::FrameError>(&uploaded))
            return *error;
        const auto range = std::get<aurora::RasterBufferRange>(uploaded);
        dedup[&slot]     = {contentHash, dataBytes, range};
        return range;
    }

    std::variant<aurora::FrameError, detail::ResolvedMeshBinding>
    WaterRenderAccess::UploadWaterMesh(aurora::FrameGraphBuildContext        &context,
                                       bool                                  &persistentBuffersSupported,
                                       WaterRenderFeature::PersistentMeshGpu &entry,
                                       detail::BuildBufferDedupMap           &dedup,
                                       std::span<const std::byte>             vertexData,
                                       uint32_t                               vertexCount,
                                       std::span<const std::byte>             indexData,
                                       uint32_t                               indexCount,
                                       aurora::IndexType                      indexType,
                                       uint64_t                               meshHash,
                                       const char                            *vbLabel,
                                       const char                            *ibLabel)
    {
        auto vbRes = UploadWaterBuffer(context, persistentBuffersSupported, entry.vb, dedup, vertexData,
                                       aurora::BufferUsageFlagBit::VERTEX, aurora::CopyBufferState::RASTER_READ, meshHash, vbLabel, vbLabel);
        if (const auto *error = std::get_if<aurora::FrameError>(&vbRes))
            return *error;

        auto ibRes = UploadWaterBuffer(context, persistentBuffersSupported, entry.ib, dedup, indexData,
                                       aurora::BufferUsageFlagBit::INDEX, aurora::CopyBufferState::RASTER_READ, meshHash, ibLabel, ibLabel);
        if (const auto *error = std::get_if<aurora::FrameError>(&ibRes))
            return *error;

        entry.vertexCount = vertexCount;
        entry.indexCount  = indexCount;
        entry.vertexBytes = static_cast<uint64_t>(vertexData.size());
        entry.indexBytes  = static_cast<uint64_t>(indexData.size());
        entry.indexType   = indexType;
        entry.meshHash    = meshHash;
        return detail::ResolvedMeshBinding{
            .vbRange    = std::get<aurora::RasterBufferRange>(vbRes),
            .ibRange    = std::get<aurora::RasterBufferRange>(ibRes),
            .indexType  = indexType,
            .indexCount = indexCount,
        };
    }

    std::variant<aurora::FrameError, detail::ResolvedMeshBinding>
    WaterRenderAccess::ResolveUnitGridMesh(WaterRenderFeature             &feature,
                                           aurora::FrameGraphBuildContext &context,
                                           detail::BuildBufferDedupMap    &dedup,
                                           uint32_t                        nx,
                                           uint32_t                        nz)
    {
        const uint32_t gridKey = (nx << 16u) | nz;
        EvictCacheIfFull(feature.unitGridCache, detail::kMaxUnitGridCacheEntries, gridKey, feature.buildTick);
        auto &entry       = feature.unitGridCache[gridKey];
        entry.lastUsedSeq = feature.buildTick;

        const uint64_t gridHash = (static_cast<uint64_t>(gridKey) << 32u) | 0x57475244ull;
        if (feature.persistentBuffersSupported && entry.meshHash == gridHash && entry.indexCount > 0u &&
            entry.vb.IsCommitted() && !entry.vb.IsDirty() && entry.ib.IsCommitted() && !entry.ib.IsDirty()) {
            const auto vbDedup = dedup.find(&entry.vb);
            const auto ibDedup = dedup.find(&entry.ib);
            if (vbDedup != dedup.end() && ibDedup != dedup.end() &&
                vbDedup->second.hash == gridHash && ibDedup->second.hash == gridHash) {
                return detail::ResolvedMeshBinding{
                    .vbRange    = vbDedup->second.range,
                    .ibRange    = ibDedup->second.range,
                    .indexType  = entry.indexType,
                    .indexCount = entry.indexCount,
                };
            }
            const auto vbImp = entry.vb.ImportExisting(context, aurora::CopyBufferState::RASTER_READ);
            const auto ibImp = entry.ib.ImportExisting(context, aurora::CopyBufferState::RASTER_READ);
            if (const auto *vbHandle = std::get_if<aurora::GraphBufferHandle>(&vbImp)) {
                if (const auto *ibHandle = std::get_if<aurora::GraphBufferHandle>(&ibImp)) {
                    const aurora::RasterBufferRange vbRange{*vbHandle, 0u, entry.vertexBytes};
                    const aurora::RasterBufferRange ibRange{*ibHandle, 0u, entry.indexBytes};
                    dedup[&entry.vb] = {gridHash, entry.vertexBytes, vbRange};
                    dedup[&entry.ib] = {gridHash, entry.indexBytes, ibRange};
                    return detail::ResolvedMeshBinding{
                        .vbRange    = vbRange,
                        .ibRange    = ibRange,
                        .indexType  = entry.indexType,
                        .indexCount = entry.indexCount,
                    };
                }
            }
        }
        const auto     grid     = BuildWaterUnitGrid(nx, nz);
        return UploadWaterMesh(context, feature.persistentBuffersSupported, entry, dedup,
                               std::as_bytes(std::span<const WaterMeshVertex>(grid.vertices)),
                               static_cast<uint32_t>(grid.vertices.size()),
                               std::as_bytes(std::span<const uint16_t>(grid.indices)),
                               static_cast<uint32_t>(grid.indices.size()),
                               aurora::IndexType::U16, gridHash, "water.mesh.vb.upload", "water.mesh.ib.upload");
    }

    std::variant<aurora::FrameError, detail::ResolvedMeshBinding>
    WaterRenderAccess::ResolveCustomMeshGpu(WaterRenderFeature             &feature,
                                            aurora::FrameGraphBuildContext &context,
                                            detail::BuildBufferDedupMap    &dedup,
                                            uint64_t                        customMeshKey,
                                            const WaterMeshPatch           &patch)
    {
        const uint64_t meshHash = detail::HashCustomMeshPatch(patch);
        const uint64_t cacheKey = (customMeshKey != 0u) ? customMeshKey : meshHash;
        EvictCacheIfFull(feature.customMeshGpuCache, detail::kMaxCustomMeshGpuEntries, cacheKey, feature.buildTick);
        auto &entry       = feature.customMeshGpuCache[cacheKey];
        entry.lastUsedSeq = feature.buildTick;

        return UploadWaterMesh(context, feature.persistentBuffersSupported, entry, dedup,
                               std::as_bytes(std::span<const WaterMeshVertex>(patch.vertices)),
                               static_cast<uint32_t>(patch.vertices.size()),
                               std::as_bytes(std::span<const uint32_t>(patch.indices)),
                               static_cast<uint32_t>(patch.indices.size()),
                               aurora::IndexType::U32, meshHash, "water.custom.vb.upload", "water.custom.ib.upload");
    }

    std::variant<aurora::FrameError, detail::ResolvedMeshBinding>
    WaterRenderAccess::ResolvePolarFunnelMesh(WaterRenderFeature             &feature,
                                              aurora::FrameGraphBuildContext &context,
                                              detail::BuildBufferDedupMap    &dedup,
                                              uint32_t                        tier)
    {
        const uint32_t clampedTier = std::min<uint32_t>(tier, 3u);
        const auto    &cpuMesh     = detail::GetPolarFunnelTemplateCpu(clampedTier);
        auto          &gpuSlot     = feature.polarFunnelGpu[clampedTier];
        gpuSlot.lastUsedSeq        = feature.buildTick;
        return UploadWaterMesh(context, feature.persistentBuffersSupported, gpuSlot, dedup,
                               std::as_bytes(std::span<const WaterMeshVertex>(cpuMesh.vertices)),
                               static_cast<uint32_t>(cpuMesh.vertices.size()),
                               std::as_bytes(std::span<const uint16_t>(cpuMesh.indices)),
                               static_cast<uint32_t>(cpuMesh.indices.size()),
                               aurora::IndexType::U16, cpuMesh.meshHash, "water.funnel.vb.upload", "water.funnel.ib.upload");
    }

    std::variant<aurora::FrameError, detail::ResolvedMeshBinding>
    WaterRenderAccess::ResolvePlungingRibbonMesh(WaterRenderFeature             &feature,
                                                 aurora::FrameGraphBuildContext &context,
                                                 detail::BuildBufferDedupMap    &dedup,
                                                 uint32_t                        tier)
    {
        const uint32_t clampedTier = std::min<uint32_t>(tier, 3u);
        const auto    &cpuMesh     = detail::GetPlungingRibbonTemplateCpu(clampedTier);
        auto          &gpuSlot     = feature.plungingRibbonGpu[clampedTier];
        gpuSlot.lastUsedSeq        = feature.buildTick;
        return UploadWaterMesh(context, feature.persistentBuffersSupported, gpuSlot, dedup,
                               std::as_bytes(std::span<const WaterMeshVertex>(cpuMesh.vertices)),
                               static_cast<uint32_t>(cpuMesh.vertices.size()),
                               std::as_bytes(std::span<const uint16_t>(cpuMesh.indices)),
                               static_cast<uint32_t>(cpuMesh.indices.size()),
                               aurora::IndexType::U16, cpuMesh.meshHash, "water.ribbon.vb.upload", "water.ribbon.ib.upload");
    }

    std::variant<aurora::FrameError, aurora::RasterBufferRange>
    WaterRenderAccess::ResolveIdentityInstanceBuffer(WaterRenderFeature             &feature,
                                                     aurora::FrameGraphBuildContext &context,
                                                     detail::BuildBufferDedupMap    &dedup)
    {
        const WaterPatchInstance identityInst{{0.f, 0.f, 0.f, 1.f}, {1.f, 0.f, 1.f, 0.f}};
        const uint64_t           hash = detail::HashBytesFnv1a64(&identityInst, sizeof(identityInst));
        feature.identityInstanceGpu.lastUsedSeq = feature.buildTick;
        return UploadWaterBuffer(context, feature.persistentBuffersSupported, feature.identityInstanceGpu.buffer, dedup,
                                 std::as_bytes(std::span{&identityInst, 1}), aurora::BufferUsageFlagBit::VERTEX,
                                 aurora::CopyBufferState::RASTER_READ, hash, "water.instance.identity", "water.instance.identity");
    }

    std::variant<aurora::FrameError, aurora::RasterBufferRange>
    WaterRenderAccess::ResolveStaticInstanceBuffer(WaterRenderFeature             &feature,
                                                   aurora::FrameGraphBuildContext &context,
                                                   detail::BuildBufferDedupMap    &dedup,
                                                   const WaterPatchInstance       &inst)
    {
        const uint64_t instKey = detail::HashBytesFnv1a64(&inst, sizeof(WaterPatchInstance));
        EvictCacheIfFull(feature.staticInstanceCache, detail::kMaxStaticInstanceEntries, instKey, feature.buildTick);
        auto &slot       = feature.staticInstanceCache[instKey];
        slot.lastUsedSeq = feature.buildTick;
        return UploadWaterBuffer(context, feature.persistentBuffersSupported, slot.buffer, dedup,
                                 std::as_bytes(std::span{&inst, 1}), aurora::BufferUsageFlagBit::VERTEX,
                                 aurora::CopyBufferState::RASTER_READ, instKey, "water.instance.static", "water.instance.static");
    }
} // namespace sky::water
