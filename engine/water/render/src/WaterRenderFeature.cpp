//
// Created on 2026/12/17.
//

#include <water/render/WaterRenderFeature.h>

#include "WaterDepthPass.h"
#include "WaterFftHorizontalPass.h"
#include "WaterFftMipPass.h"
#include "WaterFftVerticalPass.h"
#include "WaterHiZPass.h"
#include "WaterMeshletCullPass.h"
#include "WaterPayload.h"
#include "WaterSceneCopyPass.h"
#include "WaterSurfacePass.h"
#include <algorithm>
#include <array>
#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/pipeline/SceneMedium.h>
#include <aurora/renderer/FrameSubpassChain.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/shader/ShaderTechnique.h>
#include <cmath>
#include <cstring>
#include <limits>
#include <span>
#include <vector>
#include <water/geometry/InfiniteOceanGeometry.h>

namespace sky::water {
    namespace {
        constexpr float kPi      = 3.14159265359f;
        constexpr float kGravity = 9.81f;

        Vector3 NormalizeSafe(Vector3 v, const Vector3 &fallback)
        {
            const float lenSq = v.x * v.x + v.y * v.y + v.z * v.z;
            if (!std::isfinite(lenSq) || lenSq <= 1e-8f)
                return fallback;
            const float inv = 1.f / std::sqrt(lenSq);
            return {v.x * inv, v.y * inv, v.z * inv};
        }

        uint32_t PrevPow2(uint32_t v) noexcept
        {
            uint32_t p = 1u;
            while ((p << 1u) <= v)
                p <<= 1u;
            return p;
        }

        uint32_t SelectOceanMeshletSubdiv(uint32_t requestedSubdiv) noexcept
        {
            return std::max(2u, std::clamp(requestedSubdiv / 2u, 2u, 32u) & ~1u);
        }

        uint64_t HashBytesFnv1a64(const void *data, size_t size) noexcept
        {
            const auto *bytes = static_cast<const uint8_t *>(data);
            uint64_t    hash  = 14695981039346656037ull;
            for (size_t i = 0; i < size; ++i) {
                hash ^= bytes[i];
                hash *= 1099511628211ull;
            }
            return hash;
        }

        uint64_t MakeViewKey(aurora::ViewId viewId, aurora::ViewportId outputId) noexcept
        {
            const std::array<uint32_t, 4> words = {{viewId.index, viewId.generation, outputId.index, outputId.generation}};
            return HashBytesFnv1a64(words.data(), sizeof(words));
        }

        uint64_t MakeViewBodyKey(uint64_t viewKey, uint32_t bodyIdx) noexcept
        {
            const std::array<uint64_t, 2> words = {{viewKey, static_cast<uint64_t>(bodyIdx)}};
            return HashBytesFnv1a64(words.data(), sizeof(words));
        }

        Matrix4 ComputeNormalMatrix(const Matrix4 &m) noexcept
        {
            const Vector3 mr0{m.v[0], m.v[4], m.v[8]};
            const Vector3 mr1{m.v[1], m.v[5], m.v[9]};
            const Vector3 mr2{m.v[2], m.v[6], m.v[10]};
            const Vector3 cr0 = mr1.Cross(mr2);
            const Vector3 cr1 = mr2.Cross(mr0);
            const Vector3 cr2 = mr0.Cross(mr1);
            const float   det = mr0.Dot(cr0);
            const float   s   = (det < 0.f) ? -1.f : 1.f;

            Matrix4 nm = aurora::RenderIdentityMatrix();
            nm.v[0]    = cr0.x * s;
            nm.v[4]    = cr0.y * s;
            nm.v[8]    = cr0.z * s;
            nm.v[1]    = cr1.x * s;
            nm.v[5]    = cr1.y * s;
            nm.v[9]    = cr1.z * s;
            nm.v[2]    = cr2.x * s;
            nm.v[6]    = cr2.y * s;
            nm.v[10]   = cr2.z * s;
            return nm;
        }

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

        struct WaterDetailMipChain {
            std::vector<uint8_t>        stagingBytes;
            std::array<uint64_t, 9>     mipOffsets{};
            std::array<uint32_t, 9>     mipExtents{};
        };

        const WaterDetailMipChain &GetWaterDetailMipChain256()
        {
            static const WaterDetailMipChain chain = [] {
                constexpr uint32_t  kSize = 256u;
                WaterDetailMipChain result;
                std::vector<uint8_t> prevMip(static_cast<size_t>(kSize) * kSize * 4u);
                const auto           toByte = [](float x) noexcept -> uint8_t {
                    return static_cast<uint8_t>(std::clamp(std::lround(std::clamp(x, 0.f, 1.f) * 255.f), 0l, 255l));
                };
                const auto smoothstep = [](float edge0, float edge1, float x) noexcept -> float {
                    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.f, 1.f);
                    return t * t * (3.f - 2.f * t);
                };

                for (uint32_t y = 0; y < kSize; ++y) {
                    const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(kSize);
                    for (uint32_t x = 0; x < kSize; ++x) {
                        const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(kSize);

                        constexpr std::array<uint32_t, 4> kPeriods = {{6u, 12u, 24u, 48u}};
                        constexpr std::array<float, 4>    kWeights = {{1.0f, 0.56f, 0.30f, 0.16f}};
                        float gx = 0.f;
                        float gy = 0.f;
                        float fbm = 0.f;
                        for (size_t o = 0; o < kPeriods.size(); ++o) {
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

                        const float cWall0 = std::pow(1.f - std::clamp(vCoarse * 1.9f, 0.f, 1.f), 3.0f);
                        const float cWall1 = std::pow(1.f - std::clamp(vFine * 2.1f, 0.f, 1.f), 3.4f);
                        const float caustic = std::clamp(cWall0 * 0.65f + cWall1 * 0.55f, 0.f, 1.f);

                        const size_t idx = (static_cast<size_t>(y) * kSize + x) * 4u;
                        prevMip[idx + 0] = toByte(0.5f + gx * 0.34f);
                        prevMip[idx + 1] = toByte(0.5f + gy * 0.34f);
                        prevMip[idx + 2] = toByte(foam);
                        prevMip[idx + 3] = toByte(caustic);
                    }
                }

                uint64_t totalBytes = 0;
                for (uint32_t mip = 0; mip < 9u; ++mip) {
                    const uint32_t ext = std::max(1u, kSize >> mip);
                    result.mipExtents[mip] = ext;
                    result.mipOffsets[mip] = totalBytes;
                    const uint64_t mipBytes = static_cast<uint64_t>(ext) * ext * 4u;
                    totalBytes += (mipBytes + 255ull) & ~255ull;
                }
                result.stagingBytes.assign(static_cast<size_t>(totalBytes), 0u);
                std::memcpy(result.stagingBytes.data() + result.mipOffsets[0], prevMip.data(), prevMip.size());

                for (uint32_t mip = 1; mip < 9u; ++mip) {
                    const uint32_t prevExt = result.mipExtents[mip - 1u];
                    const uint32_t curExt  = result.mipExtents[mip];
                    std::vector<uint8_t> curMip(static_cast<size_t>(curExt) * curExt * 4u);
                    for (uint32_t y = 0; y < curExt; ++y) {
                        for (uint32_t x = 0; x < curExt; ++x) {
                            const size_t p00 = (static_cast<size_t>(y * 2u) * prevExt + (x * 2u)) * 4u;
                            const size_t p10 = (static_cast<size_t>(y * 2u) * prevExt + (x * 2u + 1u)) * 4u;
                            const size_t p01 = (static_cast<size_t>(y * 2u + 1u) * prevExt + (x * 2u)) * 4u;
                            const size_t p11 = (static_cast<size_t>(y * 2u + 1u) * prevExt + (x * 2u + 1u)) * 4u;
                            const size_t dst = (static_cast<size_t>(y) * curExt + x) * 4u;
                            for (size_t c = 0; c < 4u; ++c) {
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

        struct TemplateMeshCpu {
            std::vector<WaterMeshVertex> vertices;
            std::vector<uint16_t>        indices;
        };

        const TemplateMeshCpu &GetPolarFunnelTemplateCpu(uint32_t tier)
        {
            static const std::array<TemplateMeshCpu, 4> kTiers = [] {
                constexpr std::array<std::pair<uint32_t, uint32_t>, 4> kDims = {{{64u, 128u}, {40u, 80u}, {24u, 48u}, {12u, 24u}}};
                constexpr float                                        kGamma = 1.65f;
                std::array<TemplateMeshCpu, 4>                         out;
                for (size_t t = 0; t < kDims.size(); ++t) {
                    const uint32_t rings   = kDims[t].first;
                    const uint32_t sectors = kDims[t].second;
                    auto          &mesh    = out[t];
                    mesh.vertices.reserve(static_cast<size_t>(rings + 1u) * (sectors + 1u));
                    mesh.indices.reserve(static_cast<size_t>(rings) * sectors * 6u);
                    for (uint32_t r = 0; r <= rings; ++r) {
                        const float u      = static_cast<float>(r) / static_cast<float>(rings);
                        const float rRatio = std::pow(u, kGamma);
                        for (uint32_t s = 0; s <= sectors; ++s) {
                            const float ang = static_cast<float>(s) / static_cast<float>(sectors);
                            mesh.vertices.push_back(WaterMeshVertex{{rRatio, ang, 0.f, 0.f}, {0.f, 1.f, 0.f, 0.f}});
                        }
                    }
                    const uint32_t stride = sectors + 1u;
                    for (uint32_t r = 0; r < rings; ++r) {
                        for (uint32_t s = 0; s < sectors; ++s) {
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
                for (size_t t = 0; t < kDims.size(); ++t) {
                    const uint32_t uSubdiv = kDims[t].first;
                    const uint32_t vSubdiv = kDims[t].second;
                    std::vector<float> vCoords(vSubdiv + 1u, 0.f);
                    float              invSum = 0.f;
                    for (uint32_t j = 0; j < vSubdiv; ++j) {
                        const float s       = (static_cast<float>(j) + 0.5f) / static_cast<float>(vSubdiv);
                        const float d       = (s - 0.565f) / 0.18f;
                        const float density = 1.0f + 2.8f * std::exp(-d * d);
                        invSum += 1.0f / density;
                        vCoords[j + 1u] = invSum;
                    }
                    for (uint32_t j = 1; j <= vSubdiv; ++j)
                        vCoords[j] /= invSum;
                    vCoords[vSubdiv] = 1.f;

                    auto &mesh = out[t];
                    mesh.vertices.reserve(static_cast<size_t>(uSubdiv + 1u) * (vSubdiv + 1u));
                    mesh.indices.reserve(static_cast<size_t>(uSubdiv) * vSubdiv * 6u);
                    for (uint32_t j = 0; j <= vSubdiv; ++j) {
                        const float v = vCoords[j];
                        for (uint32_t i = 0; i <= uSubdiv; ++i) {
                            const float u = static_cast<float>(i) / static_cast<float>(uSubdiv);
                            mesh.vertices.push_back(WaterMeshVertex{{u, v, 0.f, 0.f}, {0.f, 1.f, 0.f, 0.f}});
                        }
                    }
                    const uint32_t stride = uSubdiv + 1u;
                    for (uint32_t j = 0; j < vSubdiv; ++j) {
                        for (uint32_t i = 0; i < uSubdiv; ++i) {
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
                }
                return out;
            }();
            return kTiers[std::min<uint32_t>(tier, 3u)];
        }

        bool IsAabbVisibleInFrustum(const Vector3 &bMin, const Vector3 &bMax, const std::array<Vector4, 6> &planes) noexcept
        {
            for (const auto &p : planes) {
                const float px = (p.x >= 0.f) ? bMax.x : bMin.x;
                const float py = (p.y >= 0.f) ? bMax.y : bMin.y;
                const float pz = (p.z >= 0.f) ? bMax.z : bMin.z;
                if (p.x * px + p.y * py + p.z * pz + p.w < 0.f)
                    return false;
            }
            return true;
        }

        bool IsMeshletInsideAnyWhirlpoolHole(float                    mMinX,
                                             float                    mMinZ,
                                             float                    mMaxX,
                                             float                    mMaxZ,
                                             float                    xzPad,
                                             std::span<const Vector4> holes) noexcept
        {
            for (const auto &hole : holes) {
                if (hole.w <= 0.5f)
                    continue;
                const float innerR = hole.z - xzPad;
                if (innerR <= 0.f)
                    continue;
                const float innerRSq = innerR * innerR;
                const float dx0      = mMinX - hole.x;
                const float dx1      = mMaxX - hole.x;
                const float dz0      = mMinZ - hole.y;
                const float dz1      = mMaxZ - hole.y;
                if ((dx0 * dx0 + dz0 * dz0) < innerRSq && (dx1 * dx1 + dz0 * dz0) < innerRSq &&
                    (dx0 * dx0 + dz1 * dz1) < innerRSq && (dx1 * dx1 + dz1 * dz1) < innerRSq) {
                    return true;
                }
            }
            return false;
        }

        bool IsMeshletInsideAnyBreakingHole(float                    mMinX,
                                            float                    mMinZ,
                                            float                    mMaxX,
                                            float                    mMaxZ,
                                            float                    xzPad,
                                            std::span<const Vector4> posDirs,
                                            std::span<const Vector4> extents) noexcept
        {
            const size_t count = std::min(posDirs.size(), extents.size());
            for (size_t i = 0; i < count; ++i) {
                const auto &ext = extents[i];
                if (ext.z <= 0.5f)
                    continue;
                const float innerL = ext.x - xzPad;
                const float innerW = ext.y - xzPad;
                if (innerL <= 0.f || innerW <= 0.f)
                    continue;
                const auto &pd     = posDirs[i];
                const float dLenSq = pd.z * pd.z + pd.w * pd.w;
                const float invLen = dLenSq > 1e-8f ? (1.f / std::sqrt(dLenSq)) : 0.f;
                const float dirX   = dLenSq > 1e-8f ? pd.z * invLen : 1.f;
                const float dirZ   = dLenSq > 1e-8f ? pd.w * invLen : 0.f;
                const float rightX = -dirZ;
                const float rightZ = dirX;
                const auto  inside = [&](float x, float z) noexcept {
                    const float rx = x - pd.x;
                    const float rz = z - pd.y;
                    return std::abs(rx * rightX + rz * rightZ) < innerL && std::abs(rx * dirX + rz * dirZ) < innerW;
                };
                if (inside(mMinX, mMinZ) && inside(mMaxX, mMinZ) && inside(mMinX, mMaxZ) && inside(mMaxX, mMaxZ))
                    return true;
            }
            return false;
        }

        void FillDepthAnomalyParams(shared::WaterDepthParams  &depthParams,
                                    const WaterRenderBodyDraw &bodyDraw,
                                    double                     wavePhaseSeconds) noexcept
        {
            const uint32_t wpCount = std::min(bodyDraw.whirlpoolCount, WaterStateLimits::MAX_OCEAN_WHIRLPOOLS);
            const uint32_t bwCount = std::min(bodyDraw.breakingWaveCount, WaterStateLimits::MAX_OCEAN_BREAKING_WAVES);
            depthParams.anomalyMeta = {0.f, 0.f, static_cast<float>(wpCount), static_cast<float>(bwCount)};
            for (uint32_t i = 0u; i < wpCount; ++i) {
                const auto &wp   = bodyDraw.whirlpools[i];
                const float seam = wp.seamRadiusRatio * wp.outerRadius;
                const float mode = wp.enabled ? 1.f : 0.f;
                depthParams.whirlpoolGeom[i]           = {wp.centerXZ.x, wp.centerXZ.y, wp.outerRadius, wp.coreRadius};
                depthParams.whirlpoolSeamAndSpeed[i]   = {seam, wp.tangentialSpeed, wp.inflowSpeed, wp.drawdownDepth};
                depthParams.whirlpoolSpiralAndFlags[i] = {static_cast<float>(wp.spiralArms), wp.spiralTwist, wp.spiralWaveAmp, 0.f};
                depthParams.whirlpoolFoamAndSeed[i]    = {wp.foamIntensity, wp.throatMist, static_cast<float>(wp.seed), mode};
            }
            for (uint32_t i = 0u; i < bwCount; ++i) {
                const auto &bw    = bodyDraw.breakingWaves[i];
                const float phase = ResolveBreakingWavePhase(bw, wavePhaseSeconds);
                const float mode  = bw.enabled ? (bw.mode == BreakingWaveMode::PLUNGING_RIBBON ? 3.f : 1.f) : 0.f;
                depthParams.breakingPosAndDir[i]    = {bw.centerXZ.x, bw.centerXZ.y, bw.directionXZ.x, bw.directionXZ.y};
                depthParams.breakingShape[i]        = {bw.crestLength, bw.wavelength, bw.waveHeight, bw.curlStrength};
                depthParams.breakingTiming[i]       = {phase, bw.barrelThickness, bw.trailLength, mode};
                depthParams.breakingFoamAndSpray[i] = {bw.foamIntensity, bw.sprayIntensity, 0.f, 0.f};
            }
        }

        std::optional<aurora::FrameError> BuildDepthAttributes(const aurora::ShaderReflection               &reflection,
                                                               std::array<aurora::RasterVertexAttribute, 4> &outAttrs)
        {
            const auto &inputs = reflection.vertexInputs;
            struct AttrSpec {
                const char *semantic;
                uint32_t    semanticIndex;
                uint32_t    binding;
                uint32_t    offset;
            };
            constexpr std::array<AttrSpec, 4> kAttrs = {{
                {"POSITION", 0u, 0u, 0u},
                {"TEXCOORD", 0u, 0u, 16u},
                {"TEXCOORD", 1u, 1u, 0u},
                {"TEXCOORD", 2u, 1u, 16u},
            }};
            for (uint32_t idx = 0; idx < kAttrs.size(); ++idx) {
                const auto       &spec        = kAttrs[idx];
                const std::string indexedName = std::string(spec.semantic) + std::to_string(spec.semanticIndex);
                const auto        found       = std::find_if(inputs.begin(), inputs.end(), [&](const auto &input) {
                    return (input.semantic == spec.semantic && input.semanticIndex == spec.semanticIndex) ||
                           input.semantic == indexedName;
                });
                if (found == inputs.end())
                    return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, "WaterDepth vertex input is missing"};
                outAttrs[idx] = {found->location, spec.binding, spec.offset, aurora::Format::F_RGBA32, spec.semantic,
                                 spec.semanticIndex};
            }
            return {};
        }

        void ResolveLighting(const aurora::SceneRenderStageContext &stage,
                             const Vector3                       &cameraPos,
                             Vector4                             &outSunDirAndIntensity,
                             Vector4                             &outSunColorAndHasScene,
                             Vector4                             &outSkyZenithAndAmbient,
                             Vector4                             &outSkyHorizonAndTime,
                             bool                                 hasSceneColor,
                             double                               wavePhaseSeconds)
        {
            Vector3 sunDir{0.45f, 0.72f, 0.52f};
            Vector3 sunColor{1.0f, 0.96f, 0.88f};
            float   sunIntensity = 3.0f;
            bool    foundSun     = false;

            for (const auto &l : stage.view.lights) {
                if (l.light.kind != aurora::RenderLightKind::DIRECTIONAL)
                    continue;
                sunDir       = NormalizeSafe({-l.light.direction.x, -l.light.direction.y, -l.light.direction.z}, sunDir);
                sunColor     = l.light.color;
                const float scale = (l.light.unit == aurora::RenderLightUnit::PHOTOMETRIC) ? (1.f / aurora::PHYSICAL_LUMINANCE_SCALE) : 1.f;
                sunIntensity = std::max(0.f, l.light.intensity * scale);
                foundSun     = true;
                break;
            }

            Vector3 skyHorizon{0.62f, 0.78f, 0.92f};
            Vector3 skyZenith{0.16f, 0.36f, 0.72f};
            float   ambient = 0.25f;

            const auto *bb = static_cast<const aurora::SceneBlackboard *>(stage.blackboard);
            if (bb && bb->medium) {
                const auto &medium = *bb->medium;
                if (!foundSun) {
                    sunDir           = NormalizeSafe(medium.volume.sunDirection, sunDir);
                    const auto &r    = medium.volume.sunRadiance;
                    const float peak = std::max({r.x, r.y, r.z});
                    if (peak > 1e-4f) {
                        sunColor     = {r.x / peak, r.y / peak, r.z / peak};
                        sunIntensity = peak;
                    }
                }
                const Vector3 skyEst = aurora::EvaluateSceneSkyRadiance(medium, cameraPos);
                if (std::isfinite(skyEst.x) && std::isfinite(skyEst.y) && std::isfinite(skyEst.z) &&
                    (skyEst.x + skyEst.y + skyEst.z) > 1e-4f) {
                    skyZenith  = skyEst;
                    skyHorizon = skyEst * 1.45f + Vector3{0.15f, 0.22f, 0.28f};
                }
                ambient = std::clamp(medium.volume.ambient, 0.05f, 1.f);
            }

            sunDir                 = NormalizeSafe(sunDir, {0.45f, 0.72f, 0.52f});
            outSunDirAndIntensity  = {sunDir.x, sunDir.y, sunDir.z, sunIntensity};
            outSunColorAndHasScene = {sunColor.x, sunColor.y, sunColor.z, hasSceneColor ? 1.f : 0.f};
            outSkyZenithAndAmbient = {skyZenith.x, skyZenith.y, skyZenith.z, ambient};
            outSkyHorizonAndTime   = {skyHorizon.x, skyHorizon.y, skyHorizon.z, static_cast<float>(wavePhaseSeconds)};
        }
    } // namespace

    void WaterRenderFeature::RegisterCustomMesh(uint64_t key, std::shared_ptr<const WaterMeshPatch> patch)
    {
        if (key == 0u || !patch || patch->vertices.empty() || patch->indices.empty())
            return;
        std::lock_guard<std::mutex> lock(customMeshMutex);
        if (registeredCustomMeshes.size() >= 256u && !registeredCustomMeshes.contains(key))
            registeredCustomMeshes.erase(registeredCustomMeshes.begin());
        registeredCustomMeshes[key] = std::move(patch);
    }

    bool WaterRenderFeature::HasCustomMesh(uint64_t key) const
    {
        if (key == 0u)
            return false;
        std::lock_guard<std::mutex> lock(customMeshMutex);
        return registeredCustomMeshes.contains(key);
    }

    void WaterRenderFeature::PruneCustomMeshes(std::span<const uint64_t> activeKeys)
    {
        std::lock_guard<std::mutex> lock(customMeshMutex);
        std::erase_if(registeredCustomMeshes, [&](const auto &entry) {
            return std::find(activeKeys.begin(), activeKeys.end(), entry.first) == activeKeys.end();
        });
    }

    std::optional<aurora::FrameError> WaterRenderFeature::PreparePersistentMesh(aurora::FrameFeaturePrepareContext &context,
                                                                                PersistentMeshGpu                &entry,
                                                                                const void                       *vertexData,
                                                                                uint32_t                          vertexCount,
                                                                                uint64_t                          vertexBytes,
                                                                                const void                       *indexData,
                                                                                uint32_t                          indexCount,
                                                                                uint64_t                          indexBytes,
                                                                                aurora::IndexType                 indexType)
    {
        if (entry.vb.IsValid() && entry.ib.IsValid())
            return {};

        const auto createStaged = [&](const void *srcData, uint64_t bytes, aurora::BufferUsageFlags gpuUsage,
                                      aurora::BufferHandle &stagingOut,
                                      aurora::BufferHandle &gpuOut) -> std::optional<aurora::FrameError> {
            aurora::Buffer::Descriptor stageDesc;
            stageDesc.size   = bytes;
            stageDesc.usage  = aurora::BufferUsageFlagBit::TRANSFER_SRC;
            stageDesc.memory = aurora::MemoryType::CPU_TO_GPU;
            auto stageRes    = context.CreatePersistentBuffer(stageDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&stageRes)) {
                if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                    persistentBuffersSupported = false;
                    return {};
                }
                return *error;
            }
            const auto staging = std::get<aurora::BufferHandle>(stageRes);
            const auto wrote   = context.WritePersistentBuffer(
                staging, 0u, std::as_bytes(std::span<const uint8_t>(static_cast<const uint8_t *>(srcData), static_cast<size_t>(bytes))));
            if (const auto *error = std::get_if<aurora::FrameError>(&wrote)) {
                (void)context.DestroyPersistentBuffer(staging);
                if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                    persistentBuffersSupported = false;
                    return {};
                }
                return *error;
            }

            aurora::Buffer::Descriptor gpuDesc;
            gpuDesc.size   = bytes;
            gpuDesc.usage  = gpuUsage | aurora::BufferUsageFlagBit::TRANSFER_DST;
            gpuDesc.memory = aurora::MemoryType::GPU_ONLY;
            auto gpuRes    = context.CreatePersistentBuffer(gpuDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&gpuRes)) {
                (void)context.DestroyPersistentBuffer(staging);
                if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                    persistentBuffersSupported = false;
                    return {};
                }
                return *error;
            }
            stagingOut = staging;
            gpuOut     = std::get<aurora::BufferHandle>(gpuRes);
            return {};
        };

        PersistentMeshGpu next;
        next.vertexCount = vertexCount;
        next.indexCount  = indexCount;
        next.vertexBytes = vertexBytes;
        next.indexBytes  = indexBytes;
        next.indexType   = indexType;
        next.uploaded    = false;

        const auto destroyNext = [&]() {
            if (next.vbStaging.IsValid())
                (void)context.DestroyPersistentBuffer(next.vbStaging);
            if (next.vb.IsValid())
                (void)context.DestroyPersistentBuffer(next.vb);
            if (next.ibStaging.IsValid())
                (void)context.DestroyPersistentBuffer(next.ibStaging);
            if (next.ib.IsValid())
                (void)context.DestroyPersistentBuffer(next.ib);
        };

        if (const auto err = createStaged(vertexData, vertexBytes, aurora::BufferUsageFlagBit::VERTEX, next.vbStaging, next.vb)) {
            destroyNext();
            return err;
        }
        if (!persistentBuffersSupported) {
            destroyNext();
            return {};
        }
        if (const auto err = createStaged(indexData, indexBytes, aurora::BufferUsageFlagBit::INDEX, next.ibStaging, next.ib)) {
            destroyNext();
            return err;
        }
        if (!persistentBuffersSupported) {
            destroyNext();
            return {};
        }

        entry = std::move(next);
        return {};
    }

    std::optional<aurora::RendererError> WaterRenderFeature::Validate(const aurora::FrameExtensionPayload &payload) const
    {
        const auto decoded = DecodeWaterPayload(payload);
        if (const auto *error = std::get_if<aurora::RendererError>(&decoded))
            return *error;
        return {};
    }

    aurora::FrameOperationResult WaterRenderFeature::Prepare(aurora::FrameFeaturePrepareContext &context)
    {
        const auto info       = context.GetRendererInfo();
        const bool sameDevice = preparedBackend && backend == info.backend;
        if (sameDevice) {
            for (const auto &handle : retiredBuffers) {
                if (handle.IsValid())
                    (void)context.DestroyPersistentBuffer(handle);
            }
            retiredBuffers.clear();
        } else {
            retiredBuffers.clear();
            flowSampler                = {};
            sceneColorSampler          = {};
            depthSampler               = {};
            depthShaders               = {};
            depthAttributesByVariant   = {};
            surfaceShaders             = {};
            reactiveShaders            = {};
            detailImage                = {};
            detailImageSupported       = true;
            detailImageUploadedGraph   = 0;
            fftH0Image                 = {};
            fftH0Supported             = true;
            fftH0Key                   = {};
            flowFallback.Reset();
            fftFallback.Reset();
            sceneFallback.Reset();
            identityInstanceGpu.Reset();
            oceanSeedGpuCache.clear();
            staticInstanceCache.clear();
            oceanOctreeCache.clear();
            unitGridCache.clear();
            customMeshGpuCache.clear();
            polarFunnelGpu             = {};
            plungingRibbonGpu          = {};
            persistentBuffersSupported = true;
        }
        if (files.mode == aurora::ShaderResourceMode::DEVELOPMENT && !files.sources)
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Water shader sources are unavailable"};

        struct StaticProgramSpec {
            Program     slot;
            const char *path;
            const char *vertexEntry;
            const char *fragmentEntry;
            const char *computeEntry;
        };
        constexpr std::array<StaticProgramSpec, 9> kStaticPrograms = {{
            {Program::FFT_INIT, "water/WaterFftHorizontal.slang", nullptr, nullptr, "CSInitSpectrum"},
            {Program::FFT_HORIZ, "water/WaterFftHorizontal.slang", nullptr, nullptr, "CSMain"},
            {Program::FFT_VERT, "water/WaterFftVertical.slang", nullptr, nullptr, "CSMain"},
            {Program::FFT_MIP, "water/WaterFftMip.slang", nullptr, nullptr, "CSMain"},
            {Program::HIZ_BASE, "water/WaterHiZ.slang", nullptr, nullptr, "CSBuildBase"},
            {Program::HIZ_MIP, "water/WaterHiZ.slang", nullptr, nullptr, "CSMipChain"},
            {Program::MESHLET_INIT, "water/WaterMeshletCull.slang", nullptr, nullptr, "CSInit"},
            {Program::MESHLET_CULL, "water/WaterMeshletCull.slang", nullptr, nullptr, "CSMain"},
            {Program::SCENE_COPY, "water/WaterSceneCopy.slang", "VSMain", "FSMain", nullptr},
        }};

        auto prepared          = sameDevice ? shaders : decltype(shaders){};
        bool needStaticShaders = !sameDevice;
        for (const auto &spec : kStaticPrograms) {
            if (!prepared[static_cast<size_t>(spec.slot)].IsValid())
                needStaticShaders = true;
        }
        if (needStaticShaders) {
            std::vector<aurora::ShaderHandle> newlyCreated;
            const auto destroyNewlyCreated = [&]() {
                for (const auto &h : newlyCreated)
                    (void)context.DestroyShader(h);
            };
            for (const auto &spec : kStaticPrograms) {
                const auto slotIdx = static_cast<size_t>(spec.slot);
                if (prepared[slotIdx].IsValid())
                    continue;
                aurora::ShaderTechnique technique;
                if (spec.computeEntry) {
                    technique.compute = {.relativePath = spec.path, .entry = spec.computeEntry};
                } else {
                    technique.vertex   = {.relativePath = spec.path, .entry = spec.vertexEntry};
                    technique.fragment = {.relativePath = spec.path, .entry = spec.fragmentEntry};
                }
                auto compiled = aurora::CompileShaderTechnique(files, info.backend, technique);
                if (const auto *error = std::get_if<aurora::RendererError>(&compiled)) {
                    destroyNewlyCreated();
                    return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, error->message};
                }
                auto created = context.CreateShader(std::get<aurora::RenderTechniqueData>(compiled));
                if (const auto *error = std::get_if<aurora::FrameError>(&created)) {
                    destroyNewlyCreated();
                    return *error;
                }
                const auto handle = std::get<aurora::ShaderHandle>(created);
                prepared[slotIdx] = handle;
                newlyCreated.push_back(handle);
            }
            shaders         = std::move(prepared);
            backend         = info.backend;
            preparedBackend = true;
        }

        if (!depthShaders[0].IsValid()) {
            aurora::ShaderTechnique depthTech;
            depthTech.vertex   = {.relativePath = "water/WaterDepth.slang", .entry = "VSMain"};
            depthTech.fragment = {.relativePath = "water/WaterDepth.slang", .entry = "FSMain"};
            depthTech.variant.entries.push_back({Name("WATER_DEBUG_VIEW"), 0u, aurora::ShaderVariantType::BOOL});
            auto compiled = aurora::CompileShaderTechnique(files, info.backend, depthTech);
            if (const auto *error = std::get_if<aurora::RendererError>(&compiled))
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, error->message};
            auto created = context.CreateShader(std::get<aurora::RenderTechniqueData>(compiled));
            if (const auto *error = std::get_if<aurora::FrameError>(&created))
                return *error;
            const auto shader = std::get<aurora::ShaderHandle>(created);
            const auto refl   = context.GetShaderReflection(shader);
            if (!refl) {
                (void)context.DestroyShader(shader);
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "WaterDepth shader reflection is unavailable"};
            }
            std::array<aurora::RasterVertexAttribute, 4> attrs;
            if (const auto attrErr = BuildDepthAttributes(*refl, attrs)) {
                (void)context.DestroyShader(shader);
                return *attrErr;
            }
            depthShaders[0]             = shader;
            depthAttributesByVariant[0] = std::move(attrs);
        }

        const auto destroyMeshEntry = [&](PersistentMeshGpu &mesh) {
            if (mesh.vbStaging.IsValid())
                (void)context.DestroyPersistentBuffer(mesh.vbStaging);
            if (mesh.ibStaging.IsValid())
                (void)context.DestroyPersistentBuffer(mesh.ibStaging);
            if (mesh.vb.IsValid())
                (void)context.DestroyPersistentBuffer(mesh.vb);
            if (mesh.ib.IsValid())
                (void)context.DestroyPersistentBuffer(mesh.ib);
        };
        const auto destroySlotEntry = [&](PersistentBufferSlot &slot) {
            if (slot.staging.IsValid())
                (void)context.DestroyPersistentBuffer(slot.staging);
            if (slot.gpu.IsValid())
                (void)context.DestroyPersistentBuffer(slot.gpu);
            slot.Reset();
        };

        if (persistentBuffersSupported) {
            const auto ensureUnitGrid = [&](uint32_t nx, uint32_t nz) -> std::optional<aurora::FrameError> {
                const uint32_t gridKey = (nx << 16u) | nz;
                if (unitGridCache.size() >= 32u && !unitGridCache.contains(gridKey)) {
                    for (auto &[k, v] : unitGridCache) {
                        (void)k;
                        destroyMeshEntry(v);
                    }
                    unitGridCache.clear();
                }
                auto &gridEntry = unitGridCache[gridKey];
                if (gridEntry.vb.IsValid())
                    return {};
                const auto grid = BuildWaterUnitGrid(nx, nz);
                return PreparePersistentMesh(context, gridEntry, grid.vertices.data(), static_cast<uint32_t>(grid.vertices.size()),
                                             static_cast<uint64_t>(grid.vertices.size()) * sizeof(WaterMeshVertex), grid.indices.data(),
                                             static_cast<uint32_t>(grid.indices.size()),
                                             static_cast<uint64_t>(grid.indices.size()) * sizeof(uint16_t), aurora::IndexType::U16);
            };

            const auto preparePersistentInstanceSlot = [&](PersistentBufferSlot     &slot,
                                                           const WaterPatchInstance &inst,
                                                           bool                      withStaging) -> std::optional<aurora::FrameError> {
                if (slot.gpu.IsValid())
                    return {};
                constexpr uint64_t   kBytes = sizeof(WaterPatchInstance);
                aurora::BufferHandle staging;
                if (withStaging) {
                    aurora::Buffer::Descriptor stageDesc;
                    stageDesc.size   = kBytes;
                    stageDesc.usage  = aurora::BufferUsageFlagBit::TRANSFER_SRC;
                    stageDesc.memory = aurora::MemoryType::CPU_TO_GPU;
                    auto stageRes    = context.CreatePersistentBuffer(stageDesc);
                    if (const auto *error = std::get_if<aurora::FrameError>(&stageRes)) {
                        if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                            persistentBuffersSupported = false;
                            return {};
                        }
                        return *error;
                    }
                    staging          = std::get<aurora::BufferHandle>(stageRes);
                    const auto wrote = context.WritePersistentBuffer(staging, 0u, std::as_bytes(std::span{&inst, 1}));
                    if (const auto *error = std::get_if<aurora::FrameError>(&wrote)) {
                        (void)context.DestroyPersistentBuffer(staging);
                        if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                            persistentBuffersSupported = false;
                            return {};
                        }
                        return *error;
                    }
                }
                aurora::Buffer::Descriptor gpuDesc;
                gpuDesc.size   = kBytes;
                gpuDesc.usage  = aurora::BufferUsageFlagBit::VERTEX | aurora::BufferUsageFlagBit::TRANSFER_DST;
                gpuDesc.memory = aurora::MemoryType::GPU_ONLY;
                auto gpuRes    = context.CreatePersistentBuffer(gpuDesc);
                if (const auto *error = std::get_if<aurora::FrameError>(&gpuRes)) {
                    if (staging.IsValid())
                        (void)context.DestroyPersistentBuffer(staging);
                    if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                        persistentBuffersSupported = false;
                        return {};
                    }
                    return *error;
                }
                slot.staging       = staging;
                slot.gpu           = std::get<aurora::BufferHandle>(gpuRes);
                slot.capacityBytes = kBytes;
                slot.validBytes    = kBytes;
                slot.contentHash   = HashBytesFnv1a64(&inst, static_cast<size_t>(kBytes));
                slot.uploaded      = false;
                return {};
            };

            const WaterPatchInstance identityInst{{0.f, 0.f, 0.f, 1.f}, {1.f, 0.f, 1.f, 0.f}};
            if (const auto err = preparePersistentInstanceSlot(identityInstanceGpu, identityInst, true))
                return *err;

            const auto ensureOceanSeedSlot = [&](uint64_t viewBodyKey) -> std::optional<aurora::FrameError> {
                if (!persistentBuffersSupported)
                    return {};
                if (oceanSeedGpuCache.size() >= 16u && !oceanSeedGpuCache.contains(viewBodyKey))
                    return {};
                auto &seedSlot = oceanSeedGpuCache[viewBodyKey];
                if (seedSlot.gpu.IsValid())
                    return {};
                constexpr uint64_t         kSeedCapBytes = 1024ull * sizeof(WaterPatchInstance);
                aurora::Buffer::Descriptor seedDesc;
                seedDesc.size   = kSeedCapBytes;
                seedDesc.usage  = aurora::BufferUsageFlagBit::STORAGE | aurora::BufferUsageFlagBit::TRANSFER_DST;
                seedDesc.memory = aurora::MemoryType::GPU_ONLY;
                auto created    = context.CreatePersistentBuffer(seedDesc);
                if (const auto *error = std::get_if<aurora::FrameError>(&created)) {
                    if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                        persistentBuffersSupported = false;
                        oceanSeedGpuCache.erase(viewBodyKey);
                        return {};
                    }
                    return *error;
                }
                seedSlot.Reset();
                seedSlot.gpu           = std::get<aurora::BufferHandle>(created);
                seedSlot.capacityBytes = kSeedCapBytes;
                return {};
            };

            const auto *preparedInputs = context.GetInputs().prepared.get();
            if (persistentBuffersSupported && preparedInputs) for (const auto &extPayload : preparedInputs->extensions) {
                if (extPayload.feature != GetName())
                    continue;
                const auto inspected = InspectWaterPayloadGeometry(extPayload);
                if (const auto *summary = std::get_if<WaterPayloadGeometrySummary>(&inspected)) {
                    const uint32_t activeDraws = summary->enabled ? summary->drawCount : 0u;
                    for (uint32_t bodyIdx = 0; bodyIdx < activeDraws; ++bodyIdx) {
                        const auto &geomEntry = summary->entries[bodyIdx];
                        const uint64_t meshKey = geomEntry.customMeshKey;
                        if (meshKey != 0u) {
                            if (customMeshGpuCache.size() >= 128u && !customMeshGpuCache.contains(meshKey)) {
                                for (auto &[k, v] : customMeshGpuCache) {
                                    (void)k;
                                    destroyMeshEntry(v);
                                }
                                customMeshGpuCache.clear();
                            }
                            auto &gpuEntry = customMeshGpuCache[meshKey];
                            if (!gpuEntry.vb.IsValid()) {
                                std::shared_ptr<const WaterMeshPatch> cpuPatch;
                                {
                                    std::lock_guard<std::mutex> lock(customMeshMutex);
                                    const auto it = registeredCustomMeshes.find(meshKey);
                                    if (it != registeredCustomMeshes.end())
                                        cpuPatch = it->second;
                                }
                                if (cpuPatch && !cpuPatch->vertices.empty() && !cpuPatch->indices.empty()) {
                                    const auto err = PreparePersistentMesh(
                                        context, gpuEntry, cpuPatch->vertices.data(),
                                        static_cast<uint32_t>(cpuPatch->vertices.size()),
                                        static_cast<uint64_t>(cpuPatch->vertices.size()) * sizeof(WaterMeshVertex),
                                        cpuPatch->indices.data(), static_cast<uint32_t>(cpuPatch->indices.size()),
                                        static_cast<uint64_t>(cpuPatch->indices.size()) * sizeof(uint32_t), aurora::IndexType::U32);
                                    if (err)
                                        return *err;
                                    if (!persistentBuffersSupported)
                                        break;
                                }
                            }
                            continue;
                        }
                        if (geomEntry.hasInlineCustomMesh)
                            continue;
                        if (geomEntry.type == WaterGeometryType::INFINITE_OCEAN_MESH) {
                            const uint32_t meshletSubdiv = SelectOceanMeshletSubdiv(geomEntry.subdivX);
                            if (const auto err = ensureUnitGrid(meshletSubdiv, meshletSubdiv))
                                return *err;
                            for (const auto &viewData : preparedInputs->views) {
                                if (std::find(extPayload.outputs.begin(), extPayload.outputs.end(), viewData.view.output) ==
                                    extPayload.outputs.end()) {
                                    continue;
                                }
                                const uint64_t vbKey = MakeViewBodyKey(MakeViewKey(viewData.id, viewData.view.output), bodyIdx);
                                if (const auto err = ensureOceanSeedSlot(vbKey))
                                    return *err;
                            }
                            for (const auto &outId : extPayload.outputs) {
                                const bool hasMatchingView = std::any_of(
                                    preparedInputs->views.begin(), preparedInputs->views.end(),
                                    [&](const auto &viewData) { return viewData.view.output == outId; });
                                if (!hasMatchingView) {
                                    const uint64_t fallbackVbKey = MakeViewBodyKey(MakeViewKey({}, outId), bodyIdx);
                                    if (const auto err = ensureOceanSeedSlot(fallbackVbKey))
                                        return *err;
                                }
                            }
                        } else {
                            const uint32_t nx = std::clamp(geomEntry.subdivX, 1u, 64u);
                            const uint32_t nz = std::clamp(geomEntry.subdivZ, 1u, 64u);
                            if (const auto err = ensureUnitGrid(nx, nz))
                                return *err;
                            if (!geomEntry.followCamera && persistentBuffersSupported) {
                                const WaterPatchInstance staticInst{
                                    {geomEntry.centerOffset.x - geomEntry.extentX * 0.5f, geomEntry.elevation,
                                     geomEntry.centerOffset.z - geomEntry.extentZ * 0.5f, geomEntry.extentX},
                                    {geomEntry.extentZ, 0.f, static_cast<float>(nx | (nz << 8u)), 1.f},
                                };
                                const uint64_t instKey = HashBytesFnv1a64(&staticInst, sizeof(WaterPatchInstance));
                                if (staticInstanceCache.size() >= 64u && !staticInstanceCache.contains(instKey)) {
                                    for (auto &[k, v] : staticInstanceCache) {
                                        (void)k;
                                        destroySlotEntry(v);
                                    }
                                    staticInstanceCache.clear();
                                }
                                if (const auto err = preparePersistentInstanceSlot(staticInstanceCache[instKey], staticInst, true))
                                    return *err;
                            }
                        }
                        if (!persistentBuffersSupported)
                            break;
                    }
                }
            }

            for (uint32_t tier = 0u; tier < 4u && persistentBuffersSupported; ++tier) {
                if (!polarFunnelGpu[tier].vb.IsValid()) {
                    const auto &mesh = GetPolarFunnelTemplateCpu(tier);
                    if (const auto err = PreparePersistentMesh(
                            context, polarFunnelGpu[tier], mesh.vertices.data(), static_cast<uint32_t>(mesh.vertices.size()),
                            static_cast<uint64_t>(mesh.vertices.size()) * sizeof(WaterMeshVertex), mesh.indices.data(),
                            static_cast<uint32_t>(mesh.indices.size()), static_cast<uint64_t>(mesh.indices.size()) * sizeof(uint16_t),
                            aurora::IndexType::U16))
                        return *err;
                }
            }
            for (uint32_t tier = 0u; tier < 4u && persistentBuffersSupported; ++tier) {
                if (!plungingRibbonGpu[tier].vb.IsValid()) {
                    const auto &mesh = GetPlungingRibbonTemplateCpu(tier);
                    if (const auto err = PreparePersistentMesh(
                            context, plungingRibbonGpu[tier], mesh.vertices.data(), static_cast<uint32_t>(mesh.vertices.size()),
                            static_cast<uint64_t>(mesh.vertices.size()) * sizeof(WaterMeshVertex), mesh.indices.data(),
                            static_cast<uint32_t>(mesh.indices.size()), static_cast<uint64_t>(mesh.indices.size()) * sizeof(uint16_t),
                            aurora::IndexType::U16))
                        return *err;
                }
            }
        }
        return aurora::FrameOperationComplete{};
    }

    aurora::FrameOperationResult WaterRenderFeature::Build(aurora::FrameGraphBuildContext        &context,
                                                           const aurora::SceneRenderStageContext &stage,
                                                           const aurora::FrameExtensionPayload   &payload)
    {
        auto decoded = DecodeWaterPayload(payload);
        if (const auto *error = std::get_if<aurora::RendererError>(&decoded))
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, error->message};

        const auto target = context.GetOutput(stage.view.view.output);
        if (!shaders[static_cast<size_t>(Program::FFT_INIT)].IsValid() ||
            !shaders[static_cast<size_t>(Program::FFT_HORIZ)].IsValid() ||
            !shaders[static_cast<size_t>(Program::FFT_VERT)].IsValid() ||
            !shaders[static_cast<size_t>(Program::FFT_MIP)].IsValid() ||
            !shaders[static_cast<size_t>(Program::HIZ_BASE)].IsValid() ||
            !shaders[static_cast<size_t>(Program::HIZ_MIP)].IsValid() ||
            !shaders[static_cast<size_t>(Program::MESHLET_INIT)].IsValid() ||
            !shaders[static_cast<size_t>(Program::MESHLET_CULL)].IsValid() ||
            !shaders[static_cast<size_t>(Program::SCENE_COPY)].IsValid() || !depthShaders[0].IsValid() || !target ||
            !stage.depth.graph || !stage.extent.width || !stage.extent.height) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Water shader or scene attachments are unavailable"};
        }

        const auto &wire = std::get<WaterPayload>(decoded);
        if (!wire.enabled || wire.drawCount == 0u)
            return aurora::FrameOperationComplete{};

        const auto caps      = context.GetBackendCapabilities();
        const auto colorDesc = context.GetImageDescriptor(stage.color);

        uint32_t stageColorBytes = 8u;
        if (colorDesc) {
            switch (colorDesc->format) {
            case aurora::PixelFormat::RGBA8_UNORM:
            case aurora::PixelFormat::BGRA8_UNORM:
                stageColorBytes = 4u;
                break;
            case aurora::PixelFormat::RGBA16_SFLOAT:
                stageColorBytes = 8u;
                break;
            case aurora::PixelFormat::RGBA32_SFLOAT:
            default:
                stageColorBytes = 16u;
                break;
            }
        }
        const uint32_t compositeDebugMode = static_cast<uint32_t>(wire.compositeShading.debugView);
        const bool     wantDebug          = compositeDebugMode != 0u;
        const uint32_t totalTileBytes     = 8u + 4u + 4u + stageColorBytes + (stage.temporalResponse.graph ? 4u : 0u);
        const bool     useTileLocalRead   = caps.supportsTileLocalRead &&
                                      (caps.maxTileColorBytesPerPixel == 0u || totalTileBytes <= caps.maxTileColorBytesPerPixel);

        const auto compileSpecializedShader = [&](const char *path,
                                                  const char *vertEntry,
                                                  const char *fragEntry,
                                                  bool tileLocalRead,
                                                  bool includeTileKey,
                                                  bool debugVariant,
                                                  aurora::ShaderHandle &outShader) -> aurora::FrameOperationResult {
            aurora::ShaderTechnique technique;
            technique.vertex   = {.relativePath = path, .entry = vertEntry};
            technique.fragment = {.relativePath = path, .entry = fragEntry};
            if (includeTileKey)
                technique.variant.entries.push_back(
                    {Name("AURORA_TILE_LOCAL_READ"), tileLocalRead ? 1u : 0u, aurora::ShaderVariantType::BOOL});
            technique.variant.entries.push_back(
                {Name("WATER_DEBUG_VIEW"), debugVariant ? 1u : 0u, aurora::ShaderVariantType::BOOL});
            auto compiled = aurora::CompileShaderTechnique(files, backend, technique);
            if (const auto *error = std::get_if<aurora::RendererError>(&compiled))
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, error->message};
            auto created = context.CreateShader(std::get<aurora::RenderTechniqueData>(compiled));
            if (const auto *error = std::get_if<aurora::FrameError>(&created))
                return *error;
            outShader = std::get<aurora::ShaderHandle>(created);
            return aurora::FrameOperationComplete{};
        };

        const uint32_t depthVarIdx    = wantDebug ? 1u : 0u;
        const uint32_t surfaceVarIdx  = (useTileLocalRead ? 1u : 0u) | (wantDebug ? 2u : 0u);
        const uint32_t reactiveVarIdx = useTileLocalRead ? 1u : 0u;

        if (!depthShaders[depthVarIdx].IsValid()) {
            aurora::ShaderHandle compiledDepth;
            if (auto res = compileSpecializedShader("water/WaterDepth.slang", "VSMain", "FSMain", false, false, wantDebug,
                                                    compiledDepth);
                std::holds_alternative<aurora::FrameError>(res))
                return res;
            const auto refl = context.GetShaderReflection(compiledDepth);
            if (!refl) {
                (void)context.DestroyShader(compiledDepth);
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "WaterDepth shader reflection is unavailable"};
            }
            std::array<aurora::RasterVertexAttribute, 4> attrs;
            if (const auto attrErr = BuildDepthAttributes(*refl, attrs)) {
                (void)context.DestroyShader(compiledDepth);
                return *attrErr;
            }
            depthShaders[depthVarIdx]             = compiledDepth;
            depthAttributesByVariant[depthVarIdx] = std::move(attrs);
        }
        if (!surfaceShaders[surfaceVarIdx].IsValid()) {
            if (auto res = compileSpecializedShader("water/WaterSurface.slang", "VSMain", "FSMain", useTileLocalRead, true,
                                                    wantDebug, surfaceShaders[surfaceVarIdx]);
                std::holds_alternative<aurora::FrameError>(res))
                return res;
        }
        if (stage.temporalResponse.graph && !reactiveShaders[reactiveVarIdx].IsValid()) {
            if (auto res = compileSpecializedShader("water/WaterSurface.slang", "VSReactive", "FSReactive", useTileLocalRead, true,
                                                    false, reactiveShaders[reactiveVarIdx]);
                std::holds_alternative<aurora::FrameError>(res))
                return res;
        }
        const auto &activeDepthShader = depthShaders[depthVarIdx];
        const auto &activeDepthAttrs  = depthAttributesByVariant[depthVarIdx];

        auto        sceneToLogical = aurora::RenderIdentityMatrix();
        sceneToLogical.v[5]        = -1.f;
        const auto projClip        = target->logicalToClip * sceneToLogical * stage.view.view.projection;
        const auto viewProj        = projClip * stage.view.view.view;
        const auto invViewProj     = viewProj.Inverse();
        const auto camera          = stage.view.view.view.Inverse();
        for (uint32_t i = 0; i < 16; ++i) {
            if (!std::isfinite(invViewProj.v[i]) || !std::isfinite(camera.v[i]))
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, "Water requires invertible camera matrices"};
        }

        const bool  isPerspLayout = std::abs(projClip.v[2]) < 1e-5f && std::abs(projClip.v[3]) < 1e-5f &&
                                    std::abs(projClip.v[6]) < 1e-5f && std::abs(projClip.v[7]) < 1e-5f &&
                                    std::abs(projClip.v[15]) < 1e-5f && std::abs(projClip.v[11]) > 1e-5f;
        const float projA         = isPerspLayout ? (projClip.v[10] / projClip.v[11]) : 0.f;
        const float projB         = isPerspLayout ? (projClip.v[14] / projClip.v[11]) : 1.f;
        const bool  isFastPersp   = isPerspLayout && std::isfinite(projA) && std::isfinite(projB) && std::abs(projB) > 1e-5f &&
                                    std::abs(0.5f - projA) > 1e-3f;

        if (!flowSampler.IsValid()) {
            aurora::Sampler::Descriptor samplerDesc;
            samplerDesc.minFilter    = aurora::Filter::LINEAR;
            samplerDesc.magFilter    = aurora::Filter::LINEAR;
            samplerDesc.mipmapMode   = aurora::MipFilter::LINEAR;
            samplerDesc.addressModeU = aurora::WrapMode::REPEAT;
            samplerDesc.addressModeV = aurora::WrapMode::REPEAT;
            samplerDesc.addressModeW = aurora::WrapMode::REPEAT;
            const auto createdSampler = context.CreateSampler(samplerDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&createdSampler))
                return *error;
            flowSampler = std::get<aurora::SamplerHandle>(createdSampler);
        }

        if (!sceneColorSampler.IsValid()) {
            aurora::Sampler::Descriptor samplerDesc;
            samplerDesc.minFilter    = aurora::Filter::LINEAR;
            samplerDesc.magFilter    = aurora::Filter::LINEAR;
            samplerDesc.mipmapMode   = aurora::MipFilter::LINEAR;
            samplerDesc.addressModeU = aurora::WrapMode::CLAMP_TO_EDGE;
            samplerDesc.addressModeV = aurora::WrapMode::CLAMP_TO_EDGE;
            samplerDesc.addressModeW = aurora::WrapMode::CLAMP_TO_EDGE;
            const auto createdSampler = context.CreateSampler(samplerDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&createdSampler))
                return *error;
            sceneColorSampler = std::get<aurora::SamplerHandle>(createdSampler);
        }

        if (!depthSampler.IsValid()) {
            aurora::Sampler::Descriptor samplerDesc;
            samplerDesc.minFilter    = aurora::Filter::NEAREST;
            samplerDesc.magFilter    = aurora::Filter::NEAREST;
            samplerDesc.mipmapMode   = aurora::MipFilter::NEAREST;
            samplerDesc.addressModeU = aurora::WrapMode::CLAMP_TO_EDGE;
            samplerDesc.addressModeV = aurora::WrapMode::CLAMP_TO_EDGE;
            samplerDesc.addressModeW = aurora::WrapMode::CLAMP_TO_EDGE;
            const auto createdSampler = context.CreateSampler(samplerDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&createdSampler))
                return *error;
            depthSampler = std::get<aurora::SamplerHandle>(createdSampler);
        }

        const bool    reverseDepth = stage.view.view.depthMode == aurora::RenderDepthMode::REVERSE;
        const Vector3 cameraPos{camera.v[12], camera.v[13], camera.v[14]};
        const Vector4 cameraVec{cameraPos.x, cameraPos.y, cameraPos.z, stage.view.view.projection.v[15] != 0.f ? 1.f : 0.f};
        const Vector4 displayVec{1.f / stage.extent.width, 1.f / stage.extent.height, -1.f,
                                 static_cast<float>(wire.drawCount)};
        const Vector4 depthPolicy{reverseDepth ? 1.f : 0.f, projA, isFastPersp ? 1.f : 0.f, projB};

        const bool     hasSceneColor      = colorDesc && colorDesc->usage.TestBit(aurora::ImageUsageFlagBit::SAMPLED);

        std::optional<aurora::GraphImageHandle> fallback1x1;
        const auto getFallback1x1 = [&](const char *label, aurora::ClearValue clearColor)
            -> std::variant<aurora::FrameError, aurora::GraphImageHandle> {
            aurora::Image::Descriptor desc;
            desc.format = aurora::PixelFormat::RGBA16_SFLOAT;
            desc.extent = {1, 1, 1};
            desc.usage  = aurora::ImageUsageFlagBit::RENDER_TARGET | aurora::ImageUsageFlagBit::SAMPLED;
            const auto created = context.CreateImage(desc);
            if (const auto *error = std::get_if<aurora::FrameError>(&created))
                return *error;
            const auto handle = std::get<aurora::GraphImageHandle>(created);
            aurora::ClearImagePass clear;
            clear.image        = handle;
            clear.color        = clearColor;
            clear.profileLabel = label;
            if (auto cleared = context.ClearImage(std::move(clear)); std::holds_alternative<aurora::FrameError>(cleared))
                return std::get<aurora::FrameError>(cleared);
            return handle;
        };
        const auto getPersistent1x1 = [&](PersistentColor1x1 &slot, const char *label, std::array<uint8_t, 4> rgba8,
                                          aurora::ClearValue clearColor)
            -> std::variant<aurora::FrameError, aurora::GraphImageHandle> {
            if (slot.supported) {
                aurora::Image::Descriptor desc;
                desc.format    = aurora::PixelFormat::RGBA8_UNORM;
                desc.extent    = {1u, 1u, 1u};
                desc.mipLevels = 1u;
                desc.usage     = aurora::ImageUsageFlagBit::SAMPLED | aurora::ImageUsageFlagBit::TRANSFER_DST;
                if (!slot.image.HasBorrowers() && slot.uploadedGraph == 0u) {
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
                            const auto stageRange = std::get<aurora::RasterBufferRange>(staged);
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
            return getFallback1x1(label, clearColor);
        };

        struct ResolvedMeshBinding {
            aurora::RasterBufferRange vbRange;
            aurora::RasterBufferRange ibRange;
            aurora::IndexType         indexType  = aurora::IndexType::U16;
            uint32_t                  indexCount = 0;
        };
        std::unordered_map<const PersistentMeshGpu *, ResolvedMeshBinding>      importedPersistent;
        std::vector<PersistentMeshGpu *>                                        newlyUploadedPersistent;
        std::unordered_map<const PersistentBufferSlot *, aurora::RasterBufferRange> importedInstanceSlots;
        std::vector<PersistentBufferSlot *>                                     newlyUploadedSlots;
        struct PendingOceanSeedCommit {
            PersistentBufferSlot *slot  = nullptr;
            uint64_t              hash  = 0;
            uint64_t              bytes = 0;
        };
        std::vector<PendingOceanSeedCommit> pendingOceanSeedCommits;
        const uint64_t                      viewKey = MakeViewKey(stage.view.id, stage.view.view.output);

        const auto resolvePersistentInstance = [&](PersistentBufferSlot     &slot,
                                                   const WaterPatchInstance &inst,
                                                   const char               *label)
            -> std::variant<aurora::FrameError, aurora::RasterBufferRange> {
            const auto existing = importedInstanceSlots.find(&slot);
            if (existing != importedInstanceSlots.end())
                return existing->second;

            constexpr uint64_t kBytes = sizeof(WaterPatchInstance);
            if (persistentBuffersSupported && slot.gpu.IsValid() && (slot.uploaded || slot.staging.IsValid())) {
                const auto initState = slot.uploaded ? aurora::CopyBufferState::RASTER_READ : aurora::CopyBufferState::COMMON;
                const auto gpuImp    = context.ImportBuffer(slot.gpu, initState, aurora::CopyBufferState::RASTER_READ, slot.uploaded);
                if (const auto *error = std::get_if<aurora::FrameError>(&gpuImp)) {
                    if (error->code != aurora::FrameErrorCode::UNSUPPORTED)
                        return *error;
                    persistentBuffersSupported = false;
                } else {
                    const auto gpuHandle = std::get<aurora::GraphBufferHandle>(gpuImp);
                    if (!slot.uploaded) {
                        const auto stageImp = context.ImportBuffer(slot.staging, aurora::CopyBufferState::HOST_WRITE,
                                                                   aurora::CopyBufferState::HOST_WRITE, true);
                        if (const auto *error = std::get_if<aurora::FrameError>(&stageImp))
                            return *error;
                        if (auto res = context.Copy({std::get<aurora::GraphBufferHandle>(stageImp), gpuHandle, 0, 0, kBytes, false, label});
                            std::holds_alternative<aurora::FrameError>(res))
                            return std::get<aurora::FrameError>(res);
                        newlyUploadedSlots.push_back(&slot);
                    }
                    const aurora::RasterBufferRange range{gpuHandle, 0, kBytes};
                    importedInstanceSlots.emplace(&slot, range);
                    return range;
                }
            }

            const std::array<WaterPatchInstance, 1> single = {{inst}};
            return context.Upload(std::as_bytes(std::span<const WaterPatchInstance>(single)), aurora::BufferUsageFlagBit::VERTEX);
        };

        const auto resolvePersistentMesh = [&](PersistentMeshGpu &entry) -> std::variant<aurora::FrameError, ResolvedMeshBinding> {
            const auto existing = importedPersistent.find(&entry);
            if (existing != importedPersistent.end())
                return existing->second;

            const auto vbInit = entry.uploaded ? aurora::CopyBufferState::RASTER_READ : aurora::CopyBufferState::COMMON;
            const auto vbImp  = context.ImportBuffer(entry.vb, vbInit, aurora::CopyBufferState::RASTER_READ, entry.uploaded);
            if (const auto *error = std::get_if<aurora::FrameError>(&vbImp))
                return *error;
            const auto ibImp = context.ImportBuffer(entry.ib, vbInit, aurora::CopyBufferState::RASTER_READ, entry.uploaded);
            if (const auto *error = std::get_if<aurora::FrameError>(&ibImp))
                return *error;

            const auto vbHandle = std::get<aurora::GraphBufferHandle>(vbImp);
            const auto ibHandle = std::get<aurora::GraphBufferHandle>(ibImp);

            if (!entry.uploaded) {
                const auto vbStageImp =
                    context.ImportBuffer(entry.vbStaging, aurora::CopyBufferState::HOST_WRITE, aurora::CopyBufferState::HOST_WRITE, true);
                if (const auto *error = std::get_if<aurora::FrameError>(&vbStageImp))
                    return *error;
                if (auto res = context.Copy({std::get<aurora::GraphBufferHandle>(vbStageImp), vbHandle, 0, 0, entry.vertexBytes, false,
                                             "water.mesh.vb.upload"});
                    std::holds_alternative<aurora::FrameError>(res))
                    return std::get<aurora::FrameError>(res);

                const auto ibStageImp =
                    context.ImportBuffer(entry.ibStaging, aurora::CopyBufferState::HOST_WRITE, aurora::CopyBufferState::HOST_WRITE, true);
                if (const auto *error = std::get_if<aurora::FrameError>(&ibStageImp))
                    return *error;
                if (auto res = context.Copy({std::get<aurora::GraphBufferHandle>(ibStageImp), ibHandle, 0, 0, entry.indexBytes, false,
                                             "water.mesh.ib.upload"});
                    std::holds_alternative<aurora::FrameError>(res))
                    return std::get<aurora::FrameError>(res);

                newlyUploadedPersistent.push_back(&entry);
            }

            ResolvedMeshBinding binding{
                .vbRange    = {vbHandle, 0, entry.vertexBytes},
                .ibRange    = {ibHandle, 0, entry.indexBytes},
                .indexType  = entry.indexType,
                .indexCount = entry.indexCount,
            };
            importedPersistent.emplace(&entry, binding);
            return binding;
        };

        // Resolve persistent 9-mip 256x256 Voronoi/FBM detail texture once per device lifecycle.
        aurora::GraphImageHandle detailTexHandle;
        if (detailImageSupported) {
            constexpr uint32_t kDetailSize = 256u;
            constexpr uint32_t kDetailMips = 9u;
            aurora::Image::Descriptor detailDesc;
            detailDesc.format    = aurora::PixelFormat::RGBA8_UNORM;
            detailDesc.extent    = {kDetailSize, kDetailSize, 1u};
            detailDesc.mipLevels = kDetailMips;
            detailDesc.usage     = aurora::ImageUsageFlagBit::SAMPLED | aurora::ImageUsageFlagBit::TRANSFER_DST;
            if (!detailImage.HasBorrowers() && detailImageUploadedGraph == 0u) {
                auto created = context.CreatePersistentImage(detailDesc);
                if (const auto *error = std::get_if<aurora::FrameError>(&created)) {
                    if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                        detailImageSupported = false;
                    } else {
                        return *error;
                    }
                } else {
                    detailImage = std::get<aurora::FramePersistentImage>(std::move(created));
                }
            }
            if (detailImageSupported) {
                auto imported = context.ImportPersistentImage(detailImage, aurora::ImageLayout::SHADER_READ_ONLY);
                if (const auto *error = std::get_if<aurora::FrameError>(&imported)) {
                    if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                        detailImageSupported = false;
                    } else {
                        return *error;
                    }
                } else {
                    const auto impInfo = std::get<aurora::FrameImportedImage>(imported);
                    detailTexHandle    = impInfo.image;
                    if (!impInfo.initialized && detailImageUploadedGraph != detailTexHandle.graph) {
                        const auto &detailChain = GetWaterDetailMipChain256();
                        auto        staged = context.Upload(std::as_bytes(std::span<const uint8_t>(detailChain.stagingBytes)),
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
                                return res;
                        }
                        if (auto res = context.Export(detailTexHandle); std::holds_alternative<aurora::FrameError>(res))
                            return res;
                        detailImageUploadedGraph = detailTexHandle.graph;
                    }
                }
            }
        }
        if (!detailTexHandle.graph) {
            auto fb = getFallback1x1("water.detail.fallback", aurora::ClearValue{0.5f, 0.5f, 0.5f, 0.0f});
            if (const auto *error = std::get_if<aurora::FrameError>(&fb))
                return *error;
            detailTexHandle = std::get<aurora::GraphImageHandle>(fb);
        }

        // Build upfront 3-cascade compute FFT textures if the primary ocean body enables FFT and has wave energy.
        constexpr uint32_t kFftSize      = 256u;
        constexpr uint32_t kFftDerivMips = 5u;

        const uint32_t             activeDraws  = wire.drawCount;
        bool                       hasFftOcean  = false;
        const WaterRenderBodyDraw *primaryOcean = nullptr;
        for (uint32_t bodyIdx = 0; bodyIdx < activeDraws; ++bodyIdx) {
            if (wire.draws[bodyIdx].bodyType == WaterBodyType::OCEAN) {
                primaryOcean = &wire.draws[bodyIdx];
                hasFftOcean  = true;
                break;
            }
        }

        const OceanFftResolvedParams fftParams =
            (hasFftOcean && primaryOcean) ? ResolveOceanFftRuntimeParams(primaryOcean->fft, primaryOcean->gerstner, wire.wind)
                                          : OceanFftResolvedParams{};

        std::array<aurora::GraphImageHandle, 3> fftDispHandles{};
        std::array<aurora::GraphImageHandle, 3> fftDerivHandles{};
        bool                                    fftActive = false;

        if (fftParams.active) {
            const float                   phaseSec = static_cast<float>(wire.wavePhaseSeconds);
            const aurora::RasterImageView mip0View{aurora::ImageViewType::VIEW_2D, 0u, 1u, 0u, 1u};

            // Persistent 768x256 RGBA32_SFLOAT H0 spectrum atlas (3 cascades side-by-side).
            aurora::GraphImageHandle h0Handle{};
            bool                     needH0Init = true;
            bool                     h0Export   = false;
            if (fftH0Supported) {
                aurora::Image::Descriptor h0Desc;
                h0Desc.format = aurora::PixelFormat::RGBA32_SFLOAT;
                h0Desc.extent = {kFftSize * 3u, kFftSize, 1u};
                h0Desc.usage  = aurora::ImageUsageFlagBit::STORAGE | aurora::ImageUsageFlagBit::SAMPLED;
                if (!fftH0Image.HasBorrowers() && !fftH0Key.active) {
                    auto created = context.CreatePersistentImage(h0Desc);
                    if (const auto *error = std::get_if<aurora::FrameError>(&created)) {
                        if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                            fftH0Supported = false;
                        } else {
                            return *error;
                        }
                    } else {
                        fftH0Image = std::get<aurora::FramePersistentImage>(std::move(created));
                    }
                }
                if (fftH0Supported) {
                    auto imported = context.ImportPersistentImage(fftH0Image, aurora::ImageLayout::SHADER_READ_ONLY);
                    if (const auto *error = std::get_if<aurora::FrameError>(&imported)) {
                        if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                            fftH0Supported = false;
                        } else {
                            return *error;
                        }
                    } else {
                        const auto impInfo = std::get<aurora::FrameImportedImage>(imported);
                        h0Handle           = impInfo.image;
                        needH0Init         = !impInfo.initialized || !fftH0Key.MatchesH0(fftParams);
                        h0Export           = needH0Init;
                    }
                }
            }
            if (!h0Handle.graph) {
                aurora::Image::Descriptor h0Desc;
                h0Desc.format = aurora::PixelFormat::RGBA32_SFLOAT;
                h0Desc.extent = {kFftSize * 3u, kFftSize, 1u};
                h0Desc.usage  = aurora::ImageUsageFlagBit::STORAGE | aurora::ImageUsageFlagBit::SAMPLED;
                auto h0Res    = context.CreateImage(h0Desc);
                if (const auto *error = std::get_if<aurora::FrameError>(&h0Res))
                    return *error;
                h0Handle   = std::get<aurora::GraphImageHandle>(h0Res);
                needH0Init = true;
                h0Export   = false;
            }

            shared::WaterFftHorizontalParams hParams{};
            hParams.cascadeLengths       = {fftParams.cascadeLengths[0], fftParams.cascadeLengths[1], fftParams.cascadeLengths[2],
                                            fftParams.fetchMeters};
            hParams.cascadeKMin          = {fftParams.kMin[0], fftParams.kMin[1], fftParams.kMin[2], 0.f};
            hParams.cascadeKMax          = {fftParams.kMax[0], fftParams.kMax[1], fftParams.kMax[2], 0.f};
            hParams.cascadeSeeds         = {static_cast<float>(fftParams.seeds[0]), static_cast<float>(fftParams.seeds[1]),
                                            static_cast<float>(fftParams.seeds[2]), 0.f};
            hParams.cascadeAmpScales     = {fftParams.ampScales[0], fftParams.ampScales[1], fftParams.ampScales[2],
                                            fftParams.speedScale};
            hParams.cascadeDirAligns     = {fftParams.dirAligns[0], fftParams.dirAligns[1], fftParams.dirAligns[2], 0.f};
            hParams.cascadeWindXY01      = {fftParams.windCX[0], fftParams.windCZ[0], fftParams.windCX[1], fftParams.windCZ[1]};
            hParams.cascadeWindXY2AndEnv = {fftParams.windCX[2], fftParams.windCZ[2], fftParams.effectiveWind, phaseSec};

            auto hUni = context.WriteUniform(1u, 0u, std::as_bytes(std::span{&hParams, 1}), aurora::ShaderResourceType::UNIFORM_BUFFER);
            if (const auto *error = std::get_if<aurora::FrameError>(&hUni))
                return *error;
            const auto hUniRange = std::get<aurora::RasterUniformBinding>(hUni).range;

            if (needH0Init) {
                aurora::FrameComputePass initSpecPass;
                initSpecPass.shader       = shaders[static_cast<size_t>(Program::FFT_INIT)];
                initSpecPass.dispatch     = aurora::CmdDispatch{3u, kFftSize, 1u};
                initSpecPass.profileLabel = "water.fft.init";
                aurora::ComputeBindingDraft initDraft;
                initDraft.buffers.push_back({1u, 0u, hUniRange, 0u, aurora::FrameAccessMode::READ});
                initDraft.images.push_back({1u, 1u, h0Handle, mip0View, aurora::FrameAccessMode::WRITE});
                if (auto bound = aurora::SetComputeBindings(initSpecPass, std::move(initDraft));
                    std::holds_alternative<aurora::FrameError>(bound))
                    return bound;
                if (auto dispatched = context.Compute(std::move(initSpecPass));
                    std::holds_alternative<aurora::FrameError>(dispatched))
                    return dispatched;
                if (h0Export) {
                    if (auto res = context.Export(h0Handle); std::holds_alternative<aurora::FrameError>(res))
                        return res;
                    fftH0Key = fftParams;
                }
            }

            aurora::Image::Descriptor tempDesc;
            tempDesc.format = aurora::PixelFormat::RGBA32_SFLOAT;
            tempDesc.extent = {kFftSize * 3u, kFftSize, 1u};
            tempDesc.usage  = aurora::ImageUsageFlagBit::STORAGE | aurora::ImageUsageFlagBit::SAMPLED;
            auto t0Res      = context.CreateImage(tempDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&t0Res))
                return *error;
            auto t1Res = context.CreateImage(tempDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&t1Res))
                return *error;
            const auto fftTemp0 = std::get<aurora::GraphImageHandle>(t0Res);
            const auto fftTemp1 = std::get<aurora::GraphImageHandle>(t1Res);

            aurora::Image::Descriptor dispDesc;
            dispDesc.format = aurora::PixelFormat::RGBA16_SFLOAT;
            dispDesc.extent = {kFftSize, kFftSize, 1u};
            dispDesc.usage  = aurora::ImageUsageFlagBit::STORAGE | aurora::ImageUsageFlagBit::SAMPLED;

            aurora::Image::Descriptor derivDesc;
            derivDesc.format    = aurora::PixelFormat::RGBA16_SFLOAT;
            derivDesc.extent    = {kFftSize, kFftSize, 1u};
            derivDesc.mipLevels = kFftDerivMips;
            derivDesc.usage     = aurora::ImageUsageFlagBit::STORAGE | aurora::ImageUsageFlagBit::SAMPLED;

            for (uint32_t c = 0u; c < 3u; ++c) {
                auto dRes = context.CreateImage(dispDesc);
                if (const auto *error = std::get_if<aurora::FrameError>(&dRes))
                    return *error;
                fftDispHandles[c] = std::get<aurora::GraphImageHandle>(dRes);

                auto rRes = context.CreateImage(derivDesc);
                if (const auto *error = std::get_if<aurora::FrameError>(&rRes))
                    return *error;
                fftDerivHandles[c] = std::get<aurora::GraphImageHandle>(rRes);
            }

            // Batched horizontal 1D IFFT for all 3 cascades (1 pass).
            aurora::FrameComputePass hPass;
            hPass.shader       = shaders[static_cast<size_t>(Program::FFT_HORIZ)];
            hPass.dispatch     = aurora::CmdDispatch{3u, kFftSize, 1u};
            hPass.profileLabel = "water.fft.horiz";
            aurora::ComputeBindingDraft hDraft;
            hDraft.buffers.push_back({1u, 0u, hUniRange, 0u, aurora::FrameAccessMode::READ});
            hDraft.images.push_back({1u, 2u, h0Handle, mip0View, aurora::FrameAccessMode::READ});
            hDraft.images.push_back({1u, 3u, fftTemp0, mip0View, aurora::FrameAccessMode::WRITE});
            hDraft.images.push_back({1u, 4u, fftTemp1, mip0View, aurora::FrameAccessMode::WRITE});
            if (auto bound = aurora::SetComputeBindings(hPass, std::move(hDraft));
                std::holds_alternative<aurora::FrameError>(bound))
                return bound;
            if (auto dispatched = context.Compute(std::move(hPass)); std::holds_alternative<aurora::FrameError>(dispatched))
                return dispatched;

            // Batched vertical 1D IFFT + displacement/Jacobian/slope unpack for all 3 cascades (1 pass).
            shared::WaterFftVerticalParams vParams{};
            vParams.lambdas    = {fftParams.lambdas[0], fftParams.lambdas[1], fftParams.lambdas[2], 0.f};
            vParams.foamBiases = {fftParams.foamBiases[0], fftParams.foamBiases[1], fftParams.foamBiases[2], fftParams.foamScale};

            auto vUni = context.WriteUniform(1u, 0u, std::as_bytes(std::span{&vParams, 1}), aurora::ShaderResourceType::UNIFORM_BUFFER);
            if (const auto *error = std::get_if<aurora::FrameError>(&vUni))
                return *error;
            aurora::FrameComputePass vPass;
            vPass.shader       = shaders[static_cast<size_t>(Program::FFT_VERT)];
            vPass.dispatch     = aurora::CmdDispatch{3u, kFftSize, 1u};
            vPass.profileLabel = "water.fft.vert";
            aurora::ComputeBindingDraft vDraft;
            vDraft.buffers.push_back({1u, 0u, std::get<aurora::RasterUniformBinding>(vUni).range, 0u, aurora::FrameAccessMode::READ});
            vDraft.images.push_back({1u, 1u, fftTemp0, mip0View, aurora::FrameAccessMode::READ});
            vDraft.images.push_back({1u, 2u, fftTemp1, mip0View, aurora::FrameAccessMode::READ});
            vDraft.images.push_back({1u, 3u, fftDispHandles[0], mip0View, aurora::FrameAccessMode::WRITE});
            vDraft.images.push_back({1u, 4u, fftDispHandles[1], mip0View, aurora::FrameAccessMode::WRITE});
            vDraft.images.push_back({1u, 5u, fftDispHandles[2], mip0View, aurora::FrameAccessMode::WRITE});
            vDraft.images.push_back({1u, 6u, fftDerivHandles[0], mip0View, aurora::FrameAccessMode::WRITE});
            vDraft.images.push_back({1u, 7u, fftDerivHandles[1], mip0View, aurora::FrameAccessMode::WRITE});
            vDraft.images.push_back({1u, 8u, fftDerivHandles[2], mip0View, aurora::FrameAccessMode::WRITE});
            if (auto bound = aurora::SetComputeBindings(vPass, std::move(vDraft));
                std::holds_alternative<aurora::FrameError>(bound))
                return bound;
            if (auto dispatched = context.Compute(std::move(vPass)); std::holds_alternative<aurora::FrameError>(dispatched))
                return dispatched;

            // Single-pass hierarchical mipmap generation for derivatives (256 -> mips 1..4; drops tail passes).
            for (uint32_t c = 0u; c < 3u; ++c) {
                aurora::FrameComputePass mPass;
                mPass.shader       = shaders[static_cast<size_t>(Program::FFT_MIP)];
                mPass.dispatch     = aurora::CmdDispatch{16u, 16u, 1u};
                mPass.profileLabel = "water.fft.mip";
                aurora::ComputeBindingDraft mDraft;
                mDraft.images.push_back({1u, 0u, fftDerivHandles[c], mip0View, aurora::FrameAccessMode::READ});
                for (uint32_t mip = 1u; mip < kFftDerivMips; ++mip) {
                    const aurora::RasterImageView dstView{aurora::ImageViewType::VIEW_2D, mip, 1u, 0u, 1u};
                    mDraft.images.push_back({1u, mip, fftDerivHandles[c], dstView, aurora::FrameAccessMode::WRITE});
                }
                if (auto bound = aurora::SetComputeBindings(mPass, std::move(mDraft));
                    std::holds_alternative<aurora::FrameError>(bound))
                    return bound;
                if (auto dispatched = context.Compute(std::move(mPass)); std::holds_alternative<aurora::FrameError>(dispatched))
                    return dispatched;
            }
            fftActive = true;
        }

        std::optional<aurora::GraphImageHandle> fftFallback1x1;
        if (!fftActive) {
            auto fb = getPersistent1x1(fftFallback, "water.fft.fallback", {0u, 0u, 0u, 0u}, aurora::ClearValue{0.f, 0.f, 0.f, 0.f});
            if (const auto *error = std::get_if<aurora::FrameError>(&fb))
                return *error;
            fftFallback1x1 = std::get<aurora::GraphImageHandle>(fb);
            for (uint32_t c = 0u; c < 3u; ++c) {
                fftDispHandles[c]  = *fftFallback1x1;
                fftDerivHandles[c] = *fftFallback1x1;
            }
        }

        const bool  isPerspective = stage.view.view.projection.v[15] == 0.f && std::abs(stage.view.view.projection.v[5]) > 1e-4f;
        const float refHeight     = std::min(static_cast<float>(stage.extent.height), 1080.f);
        const float projScaleY    = isPerspective ? (std::abs(stage.view.view.projection.v[5]) * refHeight * 0.5f) : 0.f;

        std::array<Vector4, 6> frustumPlanes{};
        {
            const Vector4 r0{viewProj[0][0], viewProj[1][0], viewProj[2][0], viewProj[3][0]};
            const Vector4 r1{viewProj[0][1], viewProj[1][1], viewProj[2][1], viewProj[3][1]};
            const Vector4 r2{viewProj[0][2], viewProj[1][2], viewProj[2][2], viewProj[3][2]};
            const Vector4 r3{viewProj[0][3], viewProj[1][3], viewProj[2][3], viewProj[3][3]};
            frustumPlanes[0] = r3 + r0; // left
            frustumPlanes[1] = r3 - r0; // right
            frustumPlanes[2] = r3 + r1; // bottom
            frustumPlanes[3] = r3 - r1; // top
            frustumPlanes[4] = r2;      // near ([0, w])
            frustumPlanes[5] = r3 - r2; // far ([0, w])
        }

        // Build conservative Hi-Z pyramid lazily once per frame when compute soft-meshlets run.
        constexpr uint32_t       kHizMips = 5u;
        bool                     hizBuilt = false;
        bool                     hizReady = false;
        uint32_t                 hizW     = 1u;
        uint32_t                 hizH     = 1u;
        aurora::GraphImageHandle hizTex{};
        const auto ensureHiz = [&]() -> std::variant<aurora::FrameError, bool> {
            if (hizBuilt)
                return hizReady;
            hizBuilt = true;
            if (!stage.depth.graph || stage.extent.width < 16u || stage.extent.height < 16u) {
                auto fb = getFallback1x1("water.hiz.fallback", aurora::ClearValue{reverseDepth ? 0.f : 1.f, 0.f, 0.f, 0.f});
                if (const auto *error = std::get_if<aurora::FrameError>(&fb))
                    return *error;
                hizTex   = std::get<aurora::GraphImageHandle>(fb);
                hizReady = false;
                return false;
            }
            hizW = PrevPow2(std::clamp(stage.extent.width / 4u, 16u, 256u));
            hizH = PrevPow2(std::clamp(stage.extent.height / 4u, 16u, 128u));

            aurora::Image::Descriptor hizDesc;
            hizDesc.format    = aurora::PixelFormat::R32_SFLOAT;
            hizDesc.extent    = {hizW, hizH, 1u};
            hizDesc.mipLevels = kHizMips;
            hizDesc.usage     = aurora::ImageUsageFlagBit::STORAGE | aurora::ImageUsageFlagBit::SAMPLED;
            auto hizRes       = context.CreateImage(hizDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&hizRes))
                return *error;
            hizTex = std::get<aurora::GraphImageHandle>(hizRes);

            shared::WaterHiZParams hizParams{};
            hizParams.dimsAndMode = {static_cast<float>(stage.extent.width), static_cast<float>(stage.extent.height),
                                     static_cast<float>(hizW), static_cast<float>(hizH)};
            hizParams.flags       = {reverseDepth ? 1.f : 0.f, 0.f, 0.f, 0.f};
            auto hizUni = context.WriteUniform(1u, 0u, std::as_bytes(std::span{&hizParams, 1}), aurora::ShaderResourceType::UNIFORM_BUFFER);
            if (const auto *error = std::get_if<aurora::FrameError>(&hizUni))
                return *error;
            const auto hizUniRange = std::get<aurora::RasterUniformBinding>(hizUni).range;
            const aurora::RasterImageView mip0View{aurora::ImageViewType::VIEW_2D, 0u, 1u, 0u, 1u};

            aurora::FrameComputePass basePass;
            basePass.shader       = shaders[static_cast<size_t>(Program::HIZ_BASE)];
            basePass.dispatch     = aurora::CmdDispatch{hizW / 8u, hizH / 8u, 1u};
            basePass.profileLabel = "water.hiz.base";
            aurora::ComputeBindingDraft bDraft;
            bDraft.buffers.push_back({1u, 0u, hizUniRange, 0u, aurora::FrameAccessMode::READ});
            bDraft.images.push_back({1u, 1u, stage.depth, mip0View, aurora::FrameAccessMode::READ});
            bDraft.images.push_back({1u, 3u, hizTex, mip0View, aurora::FrameAccessMode::WRITE});
            bDraft.samplers.push_back({1u, 8u, depthSampler});
            if (auto bound = aurora::SetComputeBindings(basePass, std::move(bDraft));
                std::holds_alternative<aurora::FrameError>(bound))
                return std::get<aurora::FrameError>(bound);
            if (auto dispatched = context.Compute(std::move(basePass)); std::holds_alternative<aurora::FrameError>(dispatched))
                return std::get<aurora::FrameError>(dispatched);

            aurora::FrameComputePass mipPass;
            mipPass.shader       = shaders[static_cast<size_t>(Program::HIZ_MIP)];
            mipPass.dispatch     = aurora::CmdDispatch{hizW / 16u, hizH / 16u, 1u};
            mipPass.profileLabel = "water.hiz.mip";
            aurora::ComputeBindingDraft mDraft;
            mDraft.buffers.push_back({1u, 0u, hizUniRange, 0u, aurora::FrameAccessMode::READ});
            mDraft.images.push_back({1u, 2u, hizTex, mip0View, aurora::FrameAccessMode::READ});
            for (uint32_t mip = 1u; mip < kHizMips; ++mip) {
                const aurora::RasterImageView dstView{aurora::ImageViewType::VIEW_2D, mip, 1u, 0u, 1u};
                mDraft.images.push_back({1u, 3u + mip, hizTex, dstView, aurora::FrameAccessMode::WRITE});
            }
            if (auto bound = aurora::SetComputeBindings(mipPass, std::move(mDraft));
                std::holds_alternative<aurora::FrameError>(bound))
                return std::get<aurora::FrameError>(bound);
            if (auto dispatched = context.Compute(std::move(mipPass)); std::holds_alternative<aurora::FrameError>(dispatched))
                return std::get<aurora::FrameError>(dispatched);

            hizReady = true;
            return true;
        };

        // Build draw commands per visible water body / tier first so empty scenes skip all passes cleanly.
        struct PendingDepthDraw {
            aurora::RasterDraw           draw;
            aurora::PassResourceBindings bindings;
        };
        std::vector<PendingDepthDraw> pendingDepthDraws;

        struct TierBucket {
            uint32_t                        nx = 0;
            uint32_t                        nz = 0;
            std::vector<WaterPatchInstance> instances;
        };
        std::vector<TierBucket> buckets;

        for (uint32_t bodyIdx = 0; bodyIdx < activeDraws; ++bodyIdx) {
            const auto    &bodyDraw     = wire.draws[bodyIdx];
            const auto    &inlineCustom = wire.customMeshes[bodyIdx];
            const uint64_t meshKey      = wire.customMeshKeys[bodyIdx];

            std::shared_ptr<const WaterMeshPatch> registeredCustom;
            if (meshKey != 0u && inlineCustom.vertices.empty()) {
                std::lock_guard<std::mutex> lock(customMeshMutex);
                const auto                  it = registeredCustomMeshes.find(meshKey);
                if (it != registeredCustomMeshes.end())
                    registeredCustom = it->second;
            }

            const bool hasInlineCustom     = !inlineCustom.vertices.empty() && !inlineCustom.indices.empty();
            const bool hasRegisteredCustom = static_cast<bool>(registeredCustom) && !registeredCustom->vertices.empty() &&
                                             !registeredCustom->indices.empty();
            const bool hasCustomMesh = hasInlineCustom || hasRegisteredCustom;

            bool                     hasFlowMap = false;
            aurora::GraphImageHandle flowMapHandle;
            const uint32_t           flowIdx = wire.flowResourceIndices[bodyIdx];
            if (flowIdx != std::numeric_limits<uint32_t>::max() && flowIdx < payload.resources.size()) {
                if (const auto resolved = context.ResolveImage(payload.resources[flowIdx])) {
                    flowMapHandle = *resolved;
                    hasFlowMap    = true;
                }
            }
            if (!hasFlowMap) {
                if (!fallback1x1) {
                    auto fb = getPersistent1x1(flowFallback, "water.flow.fallback", {128u, 128u, 0u, 255u},
                                               aurora::ClearValue{0.5f, 0.5f, 0.0f, 1.0f});
                    if (const auto *error = std::get_if<aurora::FrameError>(&fb))
                        return *error;
                    fallback1x1 = std::get<aurora::GraphImageHandle>(fb);
                }
                flowMapHandle = *fallback1x1;
            }

            const float              packedDebugAndFlow = static_cast<float>((compositeDebugMode << 1u) | (hasFlowMap ? 1u : 0u));
            const uint32_t           waveCount          = std::min(bodyDraw.gerstner.waveCount, WaterStateLimits::MAX_GERSTNER_WAVES);
            const float              waveCountNorm      = std::max(1.f, static_cast<float>(waveCount));
            const float              phaseSec           = static_cast<float>(wire.wavePhaseSeconds);
            shared::WaterDepthParams depthParams{};
            depthParams.viewProjection             = viewProj;
            depthParams.inverseViewProjection      = invViewProj;
            depthParams.modelMatrix                = bodyDraw.modelMatrix;
            depthParams.normalMatrix               = ComputeNormalMatrix(bodyDraw.modelMatrix);
            depthParams.camera                     = cameraVec;
            depthParams.display                    = displayVec;
            depthParams.depthPolicy                = depthPolicy;
            depthParams.surfaceLevel               = {bodyDraw.baseElevation, bodyDraw.bedElevation,
                                                      static_cast<float>(bodyDraw.gerstner.waveCount),
                                                      static_cast<float>(bodyDraw.bodyType)};
            depthParams.windAndTime                = {wire.wind.x, wire.wind.y, wire.wind.z, phaseSec};
            depthParams.bodyParams                 = {bodyDraw.shading.foam.enabled ? bodyDraw.shading.foam.crestFoamScale : 0.f,
                                                      bodyDraw.shading.foam.shorelineFoamWidth,
                                                      bodyDraw.shading.foam.enabled ? bodyDraw.shorelineFoamIntensity : 0.f,
                                                      static_cast<float>(bodyDraw.gpuImpulseCount)};
            depthParams.flowParams                 = {bodyDraw.flowVelocity.x, bodyDraw.flowVelocity.y, bodyDraw.flowMapStrength,
                                                      bodyDraw.flowUvScale};
            depthParams.cascadeParams              = {static_cast<float>(bodyDraw.bodyType), bodyDraw.waterfallDropAndSpeed.x,
                                                      bodyDraw.waterfallDropAndSpeed.y, packedDebugAndFlow};
            depthParams.waveletParams              = bodyDraw.waveletParams;
            depthParams.whirlpoolParams            = bodyDraw.whirlpoolParams;
            depthParams.whirlpoolMotionAndBreaking = bodyDraw.whirlpoolMotionAndBreaking;
            depthParams.proceduralMisc             = bodyDraw.proceduralMisc;
            depthParams.lakeRippleOrWaterfall      = bodyDraw.lakeRippleOrWaterfall;
            depthParams.bodyMeta                   = {static_cast<float>(bodyIdx), hasCustomMesh ? 1.f : 0.f, 0.f, 0.f};
            const bool bodyUsesFft                 = fftActive && (bodyDraw.bodyType == WaterBodyType::OCEAN);
            depthParams.fftCascadeInvLengths       = bodyUsesFft
                                                         ? Vector4{1.f / fftParams.cascadeLengths[0], 1.f / fftParams.cascadeLengths[1],
                                                                   1.f / fftParams.cascadeLengths[2], 1.f}
                                                         : Vector4{0.f, 0.f, 0.f, 0.f};
            FillDepthAnomalyParams(depthParams, bodyDraw, wire.wavePhaseSeconds);
            const auto clearAnomalyHoleFlags = [&]() noexcept {
                const uint32_t wpCount = std::min(bodyDraw.whirlpoolCount, WaterStateLimits::MAX_OCEAN_WHIRLPOOLS);
                for (uint32_t wi = 0u; wi < wpCount; ++wi) {
                    const uint32_t wpFlags = static_cast<uint32_t>(depthParams.whirlpoolFoamAndSeed[wi].w + 0.5f);
                    depthParams.whirlpoolFoamAndSeed[wi].w = static_cast<float>(wpFlags & ~2u);
                }
                const uint32_t bwCount = std::min(bodyDraw.breakingWaveCount, WaterStateLimits::MAX_OCEAN_BREAKING_WAVES);
                for (uint32_t bi = 0u; bi < bwCount; ++bi) {
                    const uint32_t bwFlags = static_cast<uint32_t>(depthParams.breakingTiming[bi].w + 0.5f);
                    depthParams.breakingTiming[bi].w = static_cast<float>(bwFlags & ~4u);
                }
            };
            if (hasCustomMesh || bodyDraw.geometry.type != WaterGeometryType::INFINITE_OCEAN_MESH ||
                bodyDraw.bodyType != WaterBodyType::OCEAN) {
                clearAnomalyHoleFlags();
            }

            std::array<Vector4, WaterStateLimits::MAX_OCEAN_WHIRLPOOLS>     whirlpoolHoles{};
            uint32_t                                                        whirlpoolHoleCount = 0u;
            std::array<Vector4, WaterStateLimits::MAX_OCEAN_BREAKING_WAVES> breakingHolesPosDir{};
            std::array<Vector4, WaterStateLimits::MAX_OCEAN_BREAKING_WAVES> breakingHolesExtents{};
            uint32_t                                                        breakingHoleCount = 0u;
            struct DrawnAnomalyInstance {
                uint32_t index = 0u;
                uint32_t tier  = 0u;
            };
            std::vector<DrawnAnomalyInstance> drawnFunnels;
            std::vector<DrawnAnomalyInstance> drawnRibbons;

            // Synchronize funnel/ribbon patch draws with GPU/CPU meshlet holes and fragment discard flags.
            const auto prepareOceanAnomalies = [&](float cullVertPad) {
                whirlpoolHoles.fill({});
                whirlpoolHoleCount = 0u;
                breakingHolesPosDir.fill({});
                breakingHolesExtents.fill({});
                breakingHoleCount = 0u;
                drawnFunnels.clear();
                drawnRibbons.clear();
                if (bodyDraw.bodyType != WaterBodyType::OCEAN)
                    return;

                const uint32_t wpCount = std::min(bodyDraw.whirlpoolCount, WaterStateLimits::MAX_OCEAN_WHIRLPOOLS);
                for (uint32_t wi = 0u; wi < wpCount; ++wi) {
                    const auto &wp = bodyDraw.whirlpools[wi];
                    depthParams.whirlpoolFoamAndSeed[wi].w = wp.enabled ? 1.f : 0.f;
                    if (!wp.enabled || wp.mode != WhirlpoolMode::POLAR_FUNNEL)
                        continue;
                    const float   seamR  = wp.seamRadiusRatio * wp.outerRadius;
                    const float   rBound = seamR + std::max(0.35f, seamR * 0.025f);
                    const Vector3 bMin{wp.centerXZ.x - rBound, bodyDraw.baseElevation - wp.drawdownDepth - cullVertPad,
                                       wp.centerXZ.y - rBound};
                    const Vector3 bMax{wp.centerXZ.x + rBound, bodyDraw.baseElevation + wp.spiralWaveAmp + cullVertPad,
                                       wp.centerXZ.y + rBound};
                    if (!IsAabbVisibleInFrustum(bMin, bMax, frustumPlanes))
                        continue;

                    const float    dist  = std::hypot(cameraPos.x - wp.centerXZ.x, cameraPos.z - wp.centerXZ.y);
                    const float    ratio = dist / std::max(wp.outerRadius, 0.1f);
                    const uint32_t tier  = (ratio < 2.2f) ? 0u : ((ratio < 5.0f) ? 1u : ((ratio < 10.f) ? 2u : 3u));

                    depthParams.whirlpoolFoamAndSeed[wi].w = 3.f; // enabled | POLAR_FUNNEL hole
                    whirlpoolHoles[whirlpoolHoleCount++]   = {wp.centerXZ.x, wp.centerXZ.y, seamR, 1.f};
                    drawnFunnels.push_back({wi, tier});
                }

                const auto breakingAmpPhase = [](float phase) noexcept -> float {
                    const auto sstep = [](float e0, float e1, float x) noexcept -> float {
                        const float u = std::clamp((x - e0) / (e1 - e0), 0.f, 1.f);
                        return u * u * (3.f - 2.f * u);
                    };
                    return sstep(0.f, 0.30f, phase) * (1.f - sstep(0.70f, 1.f, phase));
                };

                const uint32_t bwCount = std::min(bodyDraw.breakingWaveCount, WaterStateLimits::MAX_OCEAN_BREAKING_WAVES);
                for (uint32_t bi = 0u; bi < bwCount; ++bi) {
                    const auto &bw   = bodyDraw.breakingWaves[bi];
                    const float base = bw.enabled ? (bw.mode == BreakingWaveMode::PLUNGING_RIBBON ? 3.f : 1.f) : 0.f;
                    depthParams.breakingTiming[bi].w = base;
                    if (!bw.enabled || bw.mode != BreakingWaveMode::PLUNGING_RIBBON)
                        continue;
                    const float pWave   = ResolveBreakingWavePhase(bw, wire.wavePhaseSeconds);
                    float       peakAmp = 0.f;
                    for (int sIdx = 0; sIdx < 5; ++sIdx) {
                        const float offset = -0.12f + 0.06f * static_cast<float>(sIdx);
                        peakAmp            = std::max(peakAmp, breakingAmpPhase(std::clamp(pWave + offset, 0.f, 1.f)));
                    }
                    peakAmp *= bw.waveHeight;
                    if (peakAmp < 0.03f)
                        continue;
                    const float dLenSq = bw.directionXZ.x * bw.directionXZ.x + bw.directionXZ.y * bw.directionXZ.y;
                    const float invLen = dLenSq > 1e-8f ? (1.f / std::sqrt(dLenSq)) : 0.f;
                    const float dirX   = dLenSq > 1e-8f ? bw.directionXZ.x * invLen : 1.f;
                    const float dirZ   = dLenSq > 1e-8f ? bw.directionXZ.y * invLen : 0.f;
                    const float halfL  = std::max(bw.crestLength * 0.5f, 0.1f);
                    const float halfW  = std::max(bw.wavelength * 0.5f, 0.5f);
                    const float bHalfW = halfW + bw.waveHeight * bw.curlStrength;
                    const float extX   = std::abs(-dirZ) * halfL + std::abs(dirX) * bHalfW;
                    const float extZ   = std::abs(dirX) * halfL + std::abs(dirZ) * bHalfW;
                    const Vector3 bMin{bw.centerXZ.x - extX, bodyDraw.baseElevation - bw.waveHeight * 0.6f - cullVertPad,
                                       bw.centerXZ.y - extZ};
                    const Vector3 bMax{bw.centerXZ.x + extX, bodyDraw.baseElevation + bw.waveHeight * 1.4f + cullVertPad,
                                       bw.centerXZ.y + extZ};
                    if (!IsAabbVisibleInFrustum(bMin, bMax, frustumPlanes))
                        continue;

                    const float    dist  = std::hypot(cameraPos.x - bw.centerXZ.x, cameraPos.z - bw.centerXZ.y);
                    const float    scale = std::max({halfL, halfW, 0.1f});
                    const float    ratio = dist / scale;
                    const uint32_t tier  = (ratio < 2.5f) ? 0u : ((ratio < 5.5f) ? 1u : ((ratio < 11.f) ? 2u : 3u));

                    depthParams.breakingTiming[bi].w         = 7.f; // enabled | PLUNGING_RIBBON | holeActive (bit 4u)
                    breakingHolesPosDir[breakingHoleCount]   = {bw.centerXZ.x, bw.centerXZ.y, dirX, dirZ};
                    breakingHolesExtents[breakingHoleCount]  = {halfL, halfW, 1.f, 0.f};
                    ++breakingHoleCount;
                    drawnRibbons.push_back({bi, tier});
                }
            };

            const auto enqueueOceanAnomalies = [&]() -> std::optional<aurora::FrameError> {
                if (bodyDraw.bodyType != WaterBodyType::OCEAN)
                    return {};

                const auto bindDepthParams = [&](const shared::WaterDepthParams &params,
                                                 aurora::PassResourceBindings   &outBindings) -> std::optional<aurora::FrameError> {
                    if (auto r = outBindings.UniformData(shared::WaterDepthPassBindings::gWaterDepthParams, params);
                        std::holds_alternative<aurora::FrameError>(r))
                        return std::get<aurora::FrameError>(r);
                    if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gSceneDepth, stage.depth);
                        std::holds_alternative<aurora::FrameError>(r))
                        return std::get<aurora::FrameError>(r);
                    if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gFlowMap, flowMapHandle);
                        std::holds_alternative<aurora::FrameError>(r))
                        return std::get<aurora::FrameError>(r);
                    if (auto r = outBindings.Sampler(shared::WaterDepthPassBindings::gFlowSampler, flowSampler);
                        std::holds_alternative<aurora::FrameError>(r))
                        return std::get<aurora::FrameError>(r);
                    if (auto r = outBindings.Sampler(shared::WaterDepthPassBindings::gDepthSampler, depthSampler);
                        std::holds_alternative<aurora::FrameError>(r))
                        return std::get<aurora::FrameError>(r);
                    if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gDetailTex, detailTexHandle);
                        std::holds_alternative<aurora::FrameError>(r))
                        return std::get<aurora::FrameError>(r);
                    if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gFftDisp0, fftDispHandles[0]);
                        std::holds_alternative<aurora::FrameError>(r))
                        return std::get<aurora::FrameError>(r);
                    if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gFftDisp1, fftDispHandles[1]);
                        std::holds_alternative<aurora::FrameError>(r))
                        return std::get<aurora::FrameError>(r);
                    if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gFftDisp2, fftDispHandles[2]);
                        std::holds_alternative<aurora::FrameError>(r))
                        return std::get<aurora::FrameError>(r);
                    if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gFftDeriv0, fftDerivHandles[0]);
                        std::holds_alternative<aurora::FrameError>(r))
                        return std::get<aurora::FrameError>(r);
                    if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gFftDeriv1, fftDerivHandles[1]);
                        std::holds_alternative<aurora::FrameError>(r))
                        return std::get<aurora::FrameError>(r);
                    if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gFftDeriv2, fftDerivHandles[2]);
                        std::holds_alternative<aurora::FrameError>(r))
                        return std::get<aurora::FrameError>(r);
                    return {};
                };

                const auto resolveTemplate = [&](PersistentMeshGpu &gpuSlot,
                                                 const TemplateMeshCpu &cpuMesh) -> std::variant<aurora::FrameError, ResolvedMeshBinding> {
                    if (persistentBuffersSupported && gpuSlot.vb.IsValid() && gpuSlot.ib.IsValid())
                        return resolvePersistentMesh(gpuSlot);
                    auto vbUp = context.Upload(std::as_bytes(std::span<const WaterMeshVertex>(cpuMesh.vertices)),
                                               aurora::BufferUsageFlagBit::VERTEX);
                    if (const auto *error = std::get_if<aurora::FrameError>(&vbUp))
                        return *error;
                    auto ibUp = context.Upload(std::as_bytes(std::span<const uint16_t>(cpuMesh.indices)),
                                               aurora::BufferUsageFlagBit::INDEX);
                    if (const auto *error = std::get_if<aurora::FrameError>(&ibUp))
                        return *error;
                    return ResolvedMeshBinding{
                        std::get<aurora::RasterBufferRange>(vbUp),
                        std::get<aurora::RasterBufferRange>(ibUp),
                        aurora::IndexType::U16,
                        static_cast<uint32_t>(cpuMesh.indices.size()),
                    };
                };

                const WaterPatchInstance identityInst{{0.f, 0.f, 0.f, 1.f}, {1.f, 0.f, 1.f, 0.f}};
                for (const auto &drawn : drawnFunnels) {
                    const uint32_t wi    = drawn.index;
                    const uint32_t tier  = drawn.tier;
                    auto           meshR = resolveTemplate(polarFunnelGpu[tier], GetPolarFunnelTemplateCpu(tier));
                    if (const auto *error = std::get_if<aurora::FrameError>(&meshR))
                        return *error;
                    auto instR = resolvePersistentInstance(identityInstanceGpu, identityInst, "water.instance.identity");
                    if (const auto *error = std::get_if<aurora::FrameError>(&instR))
                        return *error;
                    const auto &mesh = std::get<ResolvedMeshBinding>(meshR);

                    shared::WaterDepthParams wpDepth = depthParams;
                    wpDepth.anomalyMeta.x            = 1.f;
                    wpDepth.anomalyMeta.y            = static_cast<float>(wi);
                    aurora::PassResourceBindings bindings(shared::GetWaterDepthPassReflection());
                    if (const auto err = bindDepthParams(wpDepth, bindings))
                        return err;

                    aurora::RasterDraw draw;
                    draw.shader        = activeDepthShader;
                    draw.scissor       = {{0, 0}, stage.extent};
                    draw.depth.test    = true;
                    draw.depth.write   = true;
                    draw.depth.compare = reverseDepth ? aurora::CompareOp::GREATER_OR_EQUAL : aurora::CompareOp::LESS_OR_EQUAL;
                    draw.vertices.push_back({mesh.vbRange, sizeof(WaterMeshVertex), aurora::VertexInputRate::PER_VERTEX});
                    draw.vertices.push_back(
                        {std::get<aurora::RasterBufferRange>(instR), sizeof(WaterPatchInstance), aurora::VertexInputRate::PER_INSTANCE});
                    draw.attributes.assign(activeDepthAttrs.begin(), activeDepthAttrs.end());
                    draw.indexed = aurora::RasterIndexedDraw{mesh.ibRange, mesh.indexType,
                                                             aurora::CmdDrawIndexed{mesh.indexCount, 1u, 0u, 0, 0u}};
                    pendingDepthDraws.push_back({std::move(draw), std::move(bindings)});
                }

                for (const auto &drawn : drawnRibbons) {
                    const uint32_t bi   = drawn.index;
                    const uint32_t tier = drawn.tier;
                    auto meshR = resolveTemplate(plungingRibbonGpu[tier], GetPlungingRibbonTemplateCpu(tier));
                    if (const auto *error = std::get_if<aurora::FrameError>(&meshR))
                        return *error;
                    auto instR = resolvePersistentInstance(identityInstanceGpu, identityInst, "water.instance.identity");
                    if (const auto *error = std::get_if<aurora::FrameError>(&instR))
                        return *error;
                    const auto &mesh = std::get<ResolvedMeshBinding>(meshR);

                    shared::WaterDepthParams bwDepth = depthParams;
                    bwDepth.anomalyMeta.x            = 2.f;
                    bwDepth.anomalyMeta.y            = static_cast<float>(bi);
                    aurora::PassResourceBindings bindings(shared::GetWaterDepthPassReflection());
                    if (const auto err = bindDepthParams(bwDepth, bindings))
                        return err;

                    aurora::RasterDraw draw;
                    draw.shader        = activeDepthShader;
                    draw.scissor       = {{0, 0}, stage.extent};
                    draw.depth.test    = true;
                    draw.depth.write   = true;
                    draw.depth.compare = reverseDepth ? aurora::CompareOp::GREATER_OR_EQUAL : aurora::CompareOp::LESS_OR_EQUAL;
                    draw.vertices.push_back({mesh.vbRange, sizeof(WaterMeshVertex), aurora::VertexInputRate::PER_VERTEX});
                    draw.vertices.push_back(
                        {std::get<aurora::RasterBufferRange>(instR), sizeof(WaterPatchInstance), aurora::VertexInputRate::PER_INSTANCE});
                    draw.attributes.assign(activeDepthAttrs.begin(), activeDepthAttrs.end());
                    draw.indexed = aurora::RasterIndexedDraw{mesh.ibRange, mesh.indexType,
                                                             aurora::CmdDrawIndexed{mesh.indexCount, 1u, 0u, 0, 0u}};
                    pendingDepthDraws.push_back({std::move(draw), std::move(bindings)});
                }
                return {};
            };

            const auto setWaveSteepness = [&](uint32_t idx, float val) noexcept {
                switch (idx) {
                case 0u:
                    depthParams.waveSteepness.x = val;
                    break;
                case 1u:
                    depthParams.waveSteepness.y = val;
                    break;
                case 2u:
                    depthParams.waveSteepness.z = val;
                    break;
                case 3u:
                    depthParams.waveSteepness.w = val;
                    break;
                default:
                    break;
                }
            };
            for (uint32_t i = 0; i < WaterStateLimits::MAX_GERSTNER_WAVES; ++i) {
                const auto &w     = bodyDraw.gerstner.waves[i];
                const float dirX  = std::cos(w.directionRadians);
                const float dirZ  = std::sin(w.directionRadians);
                const float wl    = std::max(w.wavelength, 0.08f);
                const float k     = (2.f * kPi) / wl;
                const float omega = std::sqrt(kGravity * k) * w.speedScale;
                const float wa    = k * w.amplitude;
                const float  q         = (w.amplitude > 1e-5f) ? (w.steepness / std::max(wa * waveCountNorm, 1e-4f)) : 0.f;
                const double timePhase = std::fmod(static_cast<double>(omega) * wire.wavePhaseSeconds, 2.0 * static_cast<double>(kPi));
                depthParams.waveDirections[i] = {dirX, dirZ, k, w.phaseOffset - static_cast<float>(timePhase)};
                depthParams.waveParams[i]     = {q * w.amplitude, w.amplitude, q * wa, wa};
                setWaveSteepness(i, w.steepness);
            }
            for (uint32_t i = 0; i < WaterStateLimits::MAX_GPU_WAVE_IMPULSES; ++i) {
                depthParams.impulseOrigins[i] = bodyDraw.impulseOriginsRadii[i];
                depthParams.impulseParams[i]  = bodyDraw.impulseAmpsDirs[i];
            }

            if (hasCustomMesh) {
                ResolvedMeshBinding meshBinding{};
                PersistentMeshGpu  *cachedGpu = nullptr;
                if (meshKey != 0u && persistentBuffersSupported) {
                    const auto it = customMeshGpuCache.find(meshKey);
                    if (it != customMeshGpuCache.end() && it->second.vb.IsValid() && it->second.ib.IsValid())
                        cachedGpu = &it->second;
                }
                if (cachedGpu) {
                    auto resolved = resolvePersistentMesh(*cachedGpu);
                    if (const auto *error = std::get_if<aurora::FrameError>(&resolved))
                        return *error;
                    meshBinding = std::get<ResolvedMeshBinding>(resolved);
                } else {
                    const WaterMeshPatch &patch = hasInlineCustom ? inlineCustom : *registeredCustom;
                    auto                  vbUploaded =
                        context.Upload(std::as_bytes(std::span<const WaterMeshVertex>(patch.vertices)), aurora::BufferUsageFlagBit::VERTEX);
                    if (const auto *error = std::get_if<aurora::FrameError>(&vbUploaded))
                        return *error;
                    auto ibUploaded =
                        context.Upload(std::as_bytes(std::span<const uint32_t>(patch.indices)), aurora::BufferUsageFlagBit::INDEX);
                    if (const auto *error = std::get_if<aurora::FrameError>(&ibUploaded))
                        return *error;
                    meshBinding.vbRange    = std::get<aurora::RasterBufferRange>(vbUploaded);
                    meshBinding.ibRange    = std::get<aurora::RasterBufferRange>(ibUploaded);
                    meshBinding.indexType  = aurora::IndexType::U32;
                    meshBinding.indexCount = static_cast<uint32_t>(patch.indices.size());
                }
                if (meshBinding.indexCount == 0u)
                    continue;

                // CustomMesh leaves VS morph off (patchMeta.w == 0), so bodyMeta.zw safely carry debug metadata.
                depthParams.bodyMeta.z =
                    static_cast<float>(std::clamp<long>(std::lround(std::sqrt(static_cast<double>(meshBinding.indexCount) / 6.0)), 4l, 64l));
                depthParams.bodyMeta.w =
                    std::max({bodyDraw.geometry.extentX, bodyDraw.geometry.extentZ, bodyDraw.waterfallDropAndSpeed.x, 1.f});

                const WaterPatchInstance singleInstance{{0.f, 0.f, 0.f, 1.f}, {1.f, 0.f, 1.f, 0.f}};
                auto instUploaded = resolvePersistentInstance(identityInstanceGpu, singleInstance, "water.instance.identity");
                if (const auto *error = std::get_if<aurora::FrameError>(&instUploaded))
                    return *error;

                aurora::RasterDraw draw;
                draw.shader        = activeDepthShader;
                draw.scissor       = {{0, 0}, stage.extent};
                draw.depth.test    = true;
                draw.depth.write   = true;
                draw.depth.compare = reverseDepth ? aurora::CompareOp::GREATER_OR_EQUAL : aurora::CompareOp::LESS_OR_EQUAL;
                draw.vertices.push_back({meshBinding.vbRange, sizeof(WaterMeshVertex), aurora::VertexInputRate::PER_VERTEX});
                draw.vertices.push_back(
                    {std::get<aurora::RasterBufferRange>(instUploaded), sizeof(WaterPatchInstance), aurora::VertexInputRate::PER_INSTANCE});
                draw.attributes.assign(activeDepthAttrs.begin(), activeDepthAttrs.end());
                draw.indexed = aurora::RasterIndexedDraw{
                    meshBinding.ibRange,
                    meshBinding.indexType,
                    aurora::CmdDrawIndexed{meshBinding.indexCount, 1u, 0u, 0, 0u},
                };

                aurora::PassResourceBindings depthBindings(shared::GetWaterDepthPassReflection());
                if (auto result = depthBindings.UniformData(shared::WaterDepthPassBindings::gWaterDepthParams, depthParams);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gSceneDepth, stage.depth);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFlowMap, flowMapHandle);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Sampler(shared::WaterDepthPassBindings::gFlowSampler, flowSampler);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Sampler(shared::WaterDepthPassBindings::gDepthSampler, depthSampler);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gDetailTex, detailTexHandle);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDisp0, fftDispHandles[0]);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDisp1, fftDispHandles[1]);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDisp2, fftDispHandles[2]);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDeriv0, fftDerivHandles[0]);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDeriv1, fftDerivHandles[1]);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDeriv2, fftDerivHandles[2]);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                pendingDepthDraws.push_back({std::move(draw), std::move(depthBindings)});
                continue;
            }

            buckets.clear();
            const auto &geom = bodyDraw.geometry;
            const auto  addToBucket = [&](uint32_t bNx, uint32_t bNz, const WaterPatchInstance &inst) {
                for (auto &b : buckets) {
                    if (b.nx == bNx && b.nz == bNz) {
                        b.instances.push_back(inst);
                        return;
                    }
                }
                TierBucket next;
                next.nx = bNx;
                next.nz = bNz;
                next.instances.push_back(inst);
                buckets.push_back(std::move(next));
            };

            if (geom.type == WaterGeometryType::INFINITE_OCEAN_MESH) {
                const uint32_t meshletSubdiv   = SelectOceanMeshletSubdiv(geom.subdivX);
                const uint32_t effectiveSubdiv = meshletSubdiv * 2u;
                const uint32_t baseLod         = std::clamp(geom.lodLevels, 1u, 10u);

                InfiniteOceanMeshSettings s;
                s.worldExtent       = std::clamp(std::max(geom.extentX, geom.extentZ), 16.f, 1000000.f);
                s.lodLevels         = isPerspective ? 10u : baseLod;
                s.patchSubdivisions = effectiveSubdiv;
                s.lodSplitRatio     = std::clamp(geom.lodSplitRatio, 0.5f, 16.f);
                s.followCameraXZ    = geom.followCamera;

                OceanScreenSpaceLod ssLod;
                ssLod.projScaleY       = projScaleY;
                ssLod.targetEdgePixels = 8.0f;
                ssLod.effectiveSubdiv  = effectiveSubdiv;
                ssLod.minNodeSize      = 2.0f;
                ssLod.maxSplitRatio    = 2.8f;
                ssLod.splitExponent    = 0.74f;
                ssLod.maxActiveLeaves  = 512u;

                depthParams.bodyMeta.z = isPerspective ? ResolveOceanSplitScale(ssLod, s.lodSplitRatio) : 0.f;
                depthParams.bodyMeta.w = isPerspective ? ssLod.splitExponent : 1.f;

                float    bodyAmpSqSum = 0.f;
                uint32_t bodyActiveW  = 0u;
                for (uint32_t i = 0u; i < waveCount; ++i) {
                    const float amp = bodyDraw.gerstner.waves[i].amplitude;
                    if (amp > 1e-5f) {
                        bodyAmpSqSum += amp * amp;
                        ++bodyActiveW;
                    }
                }
                const float windSpeedRaw = std::hypot(wire.wind.x, wire.wind.z);
                float       bodyRms      = std::sqrt(0.5f * bodyAmpSqSum);
                if (bodyActiveW == 0u && windSpeedRaw > 0.25f)
                    bodyRms = std::clamp(0.035f * windSpeedRaw, 0.05f, 1.5f);
                const float cullVertPad = std::clamp(std::max(4.f, bodyRms * 5.f + bodyDraw.whirlpoolDrawdown + 2.f), 4.f,
                                                     std::max(4.f, geom.verticalBoundsPadding));
                const float xzPad = std::min(cullVertPad, 6.f);
                prepareOceanAnomalies(cullVertPad);

                const Vector3 boundsMin{geom.centerOffset.x - geom.extentX * 0.5f, geom.elevation,
                                        geom.centerOffset.z - geom.extentZ * 0.5f};
                const Vector3 boundsMax{geom.centerOffset.x + geom.extentX * 0.5f, geom.elevation,
                                        geom.centerOffset.z + geom.extentZ * 0.5f};

                // Cache CPU 3D octree traversal across frames when camera/viewProj/params are unchanged.
                const uint64_t viewBodyKey = MakeViewBodyKey(viewKey, bodyIdx);
                if (oceanOctreeCache.size() >= 32u && !oceanOctreeCache.contains(viewBodyKey))
                    oceanOctreeCache.clear();
                auto &octEntry = oceanOctreeCache[viewBodyKey];

                OceanOctreeCacheKey nextOctKey;
                nextOctKey.valid         = true;
                nextOctKey.viewKey       = viewKey;
                nextOctKey.bodyIdx       = bodyIdx;
                nextOctKey.centerOffsetX = geom.centerOffset.x;
                nextOctKey.centerOffsetZ = geom.centerOffset.z;
                nextOctKey.elevation     = geom.elevation;
                nextOctKey.extentX       = geom.extentX;
                nextOctKey.extentZ       = geom.extentZ;
                nextOctKey.lodLevels     = s.lodLevels;
                nextOctKey.meshletSubdiv = meshletSubdiv;
                nextOctKey.lodSplitRatio = s.lodSplitRatio;
                nextOctKey.followCamera  = s.followCameraXZ;
                nextOctKey.cullVertPad   = cullVertPad;
                nextOctKey.projScaleY    = projScaleY;
                nextOctKey.cameraPos     = cameraPos;
                std::memcpy(nextOctKey.viewProj.data(), viewProj.v, sizeof(float) * 16u);

                if (!octEntry.key.Matches(nextOctKey)) {
                    const auto octNodes =
                        InfiniteOceanGeometry(s).BuildOctreeNodes(cameraPos, boundsMin, boundsMax, &viewProj, cullVertPad, &ssLod);
                    octEntry.seeds.clear();
                    octEntry.seeds.reserve(octNodes.size());
                    for (const auto &node : octNodes) {
                        const uint32_t packedMask = (static_cast<uint32_t>(node.edgeStitchMask) & 0xFu) |
                                                    ((static_cast<uint32_t>(node.finerNeighborMask) & 0xFu) << 4u);
                        const float minX = node.center.x - node.size * 0.5f;
                        const float minZ = node.center.z - node.size * 0.5f;
                        octEntry.seeds.push_back(WaterPatchInstance{
                            {minX, geom.elevation, minZ, node.size},
                            {static_cast<float>(packedMask), 0.f, 0.f, 0.f},
                        });
                    }
                    octEntry.seedHash = octEntry.seeds.empty()
                                            ? 0u
                                            : HashBytesFnv1a64(octEntry.seeds.data(),
                                                               octEntry.seeds.size() * sizeof(WaterPatchInstance));
                    octEntry.key      = nextOctKey;
                }

                // Try single-grid GPU Compute Soft-Meshlet culling + Hi-Z occlusion + DrawIndexedIndirect.
                const uint32_t seedCount = static_cast<uint32_t>(octEntry.seeds.size());
                if (seedCount > 0u) {
                    const uint32_t maxOutMeshlets  = seedCount * 4u;
                    const uint64_t outMeshletBytes = static_cast<uint64_t>(maxOutMeshlets) * sizeof(WaterPatchInstance);
                    constexpr uint64_t kIndBytes   = sizeof(aurora::CmdDrawIndexed);

                    aurora::Buffer::Descriptor meshletBufDesc;
                    meshletBufDesc.size   = outMeshletBytes;
                    meshletBufDesc.usage  = aurora::BufferUsageFlagBit::STORAGE | aurora::BufferUsageFlagBit::VERTEX;
                    meshletBufDesc.memory = aurora::MemoryType::GPU_ONLY;
                    auto outMeshletRes    = context.CreateBuffer(meshletBufDesc);
                    if (const auto *error = std::get_if<aurora::FrameError>(&outMeshletRes);
                        error && error->code != aurora::FrameErrorCode::UNSUPPORTED) {
                        return *error;
                    }

                    if (const auto *outMeshletBuf = std::get_if<aurora::GraphBufferHandle>(&outMeshletRes)) {
                        aurora::Buffer::Descriptor indDesc;
                        indDesc.size   = kIndBytes;
                        indDesc.usage  = aurora::BufferUsageFlagBit::STORAGE | aurora::BufferUsageFlagBit::INDIRECT;
                        indDesc.memory = aurora::MemoryType::GPU_ONLY;
                        auto indRes    = context.CreateBuffer(indDesc);
                        if (const auto *error = std::get_if<aurora::FrameError>(&indRes))
                            return *error;
                        const auto indirectBuf = std::get<aurora::GraphBufferHandle>(indRes);

                        ResolvedMeshBinding gridBinding{};
                        {
                            const uint32_t     gridKey   = (meshletSubdiv << 16u) | meshletSubdiv;
                            PersistentMeshGpu *cachedGpu = nullptr;
                            if (persistentBuffersSupported) {
                                const auto it = unitGridCache.find(gridKey);
                                if (it != unitGridCache.end() && it->second.vb.IsValid() && it->second.ib.IsValid())
                                    cachedGpu = &it->second;
                            }
                            if (cachedGpu) {
                                auto resolved = resolvePersistentMesh(*cachedGpu);
                                if (const auto *error = std::get_if<aurora::FrameError>(&resolved))
                                    return *error;
                                gridBinding = std::get<ResolvedMeshBinding>(resolved);
                            } else {
                                const auto grid = BuildWaterUnitGrid(meshletSubdiv, meshletSubdiv);
                                auto vbUploaded = context.Upload(std::as_bytes(std::span<const WaterMeshVertex>(grid.vertices)),
                                                                 aurora::BufferUsageFlagBit::VERTEX);
                                if (const auto *error = std::get_if<aurora::FrameError>(&vbUploaded))
                                    return *error;
                                auto ibUploaded = context.Upload(std::as_bytes(std::span<const uint16_t>(grid.indices)),
                                                                 aurora::BufferUsageFlagBit::INDEX);
                                if (const auto *error = std::get_if<aurora::FrameError>(&ibUploaded))
                                    return *error;
                                gridBinding.vbRange    = std::get<aurora::RasterBufferRange>(vbUploaded);
                                gridBinding.ibRange    = std::get<aurora::RasterBufferRange>(ibUploaded);
                                gridBinding.indexType  = aurora::IndexType::U16;
                                gridBinding.indexCount = static_cast<uint32_t>(grid.indices.size());
                            }
                        }

                        auto hizOk = ensureHiz();
                        if (const auto *error = std::get_if<aurora::FrameError>(&hizOk))
                            return *error;
                        const bool useHiz = std::get<bool>(hizOk);

                        const uint64_t            seedBytes = static_cast<uint64_t>(seedCount) * sizeof(WaterPatchInstance);
                        aurora::RasterBufferRange seedRange{};
                        bool                      usedPersistentSeed = false;
                        auto                      seedSlotIt         = oceanSeedGpuCache.find(viewBodyKey);
                        if (seedSlotIt == oceanSeedGpuCache.end()) {
                            const uint64_t fallbackViewBodyKey = MakeViewBodyKey(MakeViewKey({}, stage.view.view.output), bodyIdx);
                            seedSlotIt = oceanSeedGpuCache.find(fallbackViewBodyKey);
                        }
                        if (persistentBuffersSupported && seedSlotIt != oceanSeedGpuCache.end()) {
                            auto &seedSlot = seedSlotIt->second;
                            if (seedSlot.gpu.IsValid() && seedSlot.capacityBytes >= seedBytes) {
                                const auto initState = seedSlot.uploaded ? aurora::CopyBufferState::SHADER_READ
                                                                         : aurora::CopyBufferState::COMMON;
                                auto imp = context.ImportBuffer(seedSlot.gpu, initState, aurora::CopyBufferState::SHADER_READ,
                                                                seedSlot.uploaded);
                                if (const auto *error = std::get_if<aurora::FrameError>(&imp)) {
                                    if (error->code == aurora::FrameErrorCode::UNSUPPORTED)
                                        persistentBuffersSupported = false;
                                    else
                                        return *error;
                                } else {
                                    const auto seedHandle = std::get<aurora::GraphBufferHandle>(imp);
                                    const bool needUpload = !seedSlot.uploaded || seedSlot.contentHash != octEntry.seedHash ||
                                                            seedSlot.validBytes != seedBytes;
                                    if (needUpload) {
                                        auto seedUploaded = context.Upload(
                                            std::as_bytes(std::span<const WaterPatchInstance>(octEntry.seeds)),
                                            aurora::BufferUsageFlagBit::STORAGE);
                                        if (const auto *error = std::get_if<aurora::FrameError>(&seedUploaded))
                                            return *error;
                                        const auto stageRange = std::get<aurora::RasterBufferRange>(seedUploaded);
                                        if (auto res = context.Copy({stageRange.buffer, seedHandle, stageRange.offset, 0, seedBytes, false,
                                                                     "water.ocean.seed.upload"});
                                            std::holds_alternative<aurora::FrameError>(res))
                                            return std::get<aurora::FrameError>(res);
                                        if (auto res = context.Export(aurora::GraphBufferExport{seedHandle, 0, seedBytes});
                                            std::holds_alternative<aurora::FrameError>(res))
                                            return std::get<aurora::FrameError>(res);
                                        pendingOceanSeedCommits.push_back({&seedSlot, octEntry.seedHash, seedBytes});
                                    }
                                    seedRange          = {seedHandle, 0, seedBytes};
                                    usedPersistentSeed = true;
                                }
                            }
                        }
                        if (!usedPersistentSeed) {
                            auto seedUploaded = context.Upload(std::as_bytes(std::span<const WaterPatchInstance>(octEntry.seeds)),
                                                               aurora::BufferUsageFlagBit::STORAGE);
                            if (const auto *error = std::get_if<aurora::FrameError>(&seedUploaded))
                                return *error;
                            seedRange = std::get<aurora::RasterBufferRange>(seedUploaded);
                        }

                        shared::WaterMeshletCullParams cParams{};
                        cParams.viewProjection = viewProj;
                        for (uint32_t i = 0u; i < 6u; ++i)
                            cParams.frustumPlanes[i] = frustumPlanes[i];
                        cParams.cameraAndCounts   = {cameraPos.x, cameraPos.y, cameraPos.z, static_cast<float>(seedCount)};
                        cParams.boundsAndSettings = {cullVertPad, xzPad, static_cast<float>(meshletSubdiv),
                                                     static_cast<float>(maxOutMeshlets)};
                        cParams.hizInfo           = {static_cast<float>(hizW), static_cast<float>(hizH),
                                                     static_cast<float>(kHizMips - 1u), reverseDepth ? 1.f : 0.f};
                        cParams.displayAndFft     = {displayVec.z,
                                                     fftActive ? (1.f / fftParams.cascadeLengths[0]) : 0.f,
                                                     fftActive ? (1.f / fftParams.cascadeLengths[1]) : 0.f,
                                                     fftActive ? (1.f / fftParams.cascadeLengths[2]) : 0.f};
                        cParams.indirectAndFlags  = {static_cast<float>(gridBinding.indexCount), bodyUsesFft ? 1.f : 0.f,
                                                     useHiz ? 1.f : 0.f, static_cast<float>(whirlpoolHoleCount)};
                        for (uint32_t hi = 0u; hi < WaterStateLimits::MAX_OCEAN_WHIRLPOOLS; ++hi)
                            cParams.whirlpoolHoles[hi] = whirlpoolHoles[hi];
                        for (uint32_t bh = 0u; bh < WaterStateLimits::MAX_OCEAN_BREAKING_WAVES; ++bh) {
                            cParams.breakingHolesPosDir[bh]  = breakingHolesPosDir[bh];
                            cParams.breakingHolesExtents[bh] = breakingHolesExtents[bh];
                        }
                        cParams.anomalyHoleCounts = {static_cast<float>(whirlpoolHoleCount), static_cast<float>(breakingHoleCount), 0.f, 0.f};

                        auto cullUni = context.WriteUniform(1u, 0u, std::as_bytes(std::span{&cParams, 1}),
                                                            aurora::ShaderResourceType::UNIFORM_BUFFER);
                        if (const auto *error = std::get_if<aurora::FrameError>(&cullUni))
                            return *error;
                        const auto cullUniRange = std::get<aurora::RasterUniformBinding>(cullUni).range;

                        aurora::FrameComputePass initPass;
                        initPass.shader       = shaders[static_cast<size_t>(Program::MESHLET_INIT)];
                        initPass.dispatch     = aurora::CmdDispatch{1u, 1u, 1u};
                        initPass.profileLabel = "water.meshlet.init";
                        aurora::ComputeBindingDraft iDraft;
                        iDraft.buffers.push_back({1u, 0u, cullUniRange, 0u, aurora::FrameAccessMode::READ});
                        iDraft.buffers.push_back({1u, 8u, {indirectBuf, 0u, kIndBytes}, 0u, aurora::FrameAccessMode::WRITE});
                        if (auto bound = aurora::SetComputeBindings(initPass, std::move(iDraft));
                            std::holds_alternative<aurora::FrameError>(bound))
                            return bound;
                        if (auto dispatched = context.Compute(std::move(initPass)); std::holds_alternative<aurora::FrameError>(dispatched))
                            return dispatched;

                        const aurora::RasterImageView hizAllMips{aurora::ImageViewType::VIEW_2D, 0u, useHiz ? kHizMips : 1u, 0u, 1u};
                        const aurora::RasterImageView fftView{aurora::ImageViewType::VIEW_2D, 0u, 1u, 0u, 1u};
                        aurora::FrameComputePass      cullPass;
                        cullPass.shader       = shaders[static_cast<size_t>(Program::MESHLET_CULL)];
                        cullPass.dispatch     = aurora::CmdDispatch{(maxOutMeshlets + 63u) / 64u, 1u, 1u};
                        cullPass.profileLabel = "water.meshlet.cull";
                        aurora::ComputeBindingDraft cDraft;
                        cDraft.buffers.push_back({1u, 0u, cullUniRange, 0u, aurora::FrameAccessMode::READ});
                        cDraft.buffers.push_back({1u, 1u, seedRange, 0u, aurora::FrameAccessMode::READ});
                        cDraft.images.push_back({1u, 2u, hizTex, hizAllMips, aurora::FrameAccessMode::READ});
                        cDraft.images.push_back({1u, 3u, fftDispHandles[0], fftView, aurora::FrameAccessMode::READ});
                        cDraft.samplers.push_back({1u, 6u, flowSampler});
                        cDraft.buffers.push_back({1u, 7u, {*outMeshletBuf, 0u, outMeshletBytes}, 0u, aurora::FrameAccessMode::WRITE});
                        cDraft.buffers.push_back({1u, 8u, {indirectBuf, 0u, kIndBytes}, 0u, aurora::FrameAccessMode::READ_WRITE});
                        if (auto bound = aurora::SetComputeBindings(cullPass, std::move(cDraft));
                            std::holds_alternative<aurora::FrameError>(bound))
                            return bound;
                        if (auto dispatched = context.Compute(std::move(cullPass)); std::holds_alternative<aurora::FrameError>(dispatched))
                            return dispatched;

                        aurora::PassResourceBindings depthBindings(shared::GetWaterDepthPassReflection());
                        if (auto result = depthBindings.UniformData(shared::WaterDepthPassBindings::gWaterDepthParams, depthParams);
                            std::holds_alternative<aurora::FrameError>(result))
                            return result;
                        if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gSceneDepth, stage.depth);
                            std::holds_alternative<aurora::FrameError>(result))
                            return result;
                        if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFlowMap, flowMapHandle);
                            std::holds_alternative<aurora::FrameError>(result))
                            return result;
                        if (auto result = depthBindings.Sampler(shared::WaterDepthPassBindings::gFlowSampler, flowSampler);
                            std::holds_alternative<aurora::FrameError>(result))
                            return result;
                        if (auto result = depthBindings.Sampler(shared::WaterDepthPassBindings::gDepthSampler, depthSampler);
                            std::holds_alternative<aurora::FrameError>(result))
                            return result;
                        if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gDetailTex, detailTexHandle);
                            std::holds_alternative<aurora::FrameError>(result))
                            return result;
                        if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDisp0, fftDispHandles[0]);
                            std::holds_alternative<aurora::FrameError>(result))
                            return result;
                        if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDisp1, fftDispHandles[1]);
                            std::holds_alternative<aurora::FrameError>(result))
                            return result;
                        if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDisp2, fftDispHandles[2]);
                            std::holds_alternative<aurora::FrameError>(result))
                            return result;
                        if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDeriv0, fftDerivHandles[0]);
                            std::holds_alternative<aurora::FrameError>(result))
                            return result;
                        if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDeriv1, fftDerivHandles[1]);
                            std::holds_alternative<aurora::FrameError>(result))
                            return result;
                        if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDeriv2, fftDerivHandles[2]);
                            std::holds_alternative<aurora::FrameError>(result))
                            return result;

                        aurora::RasterDraw draw;
                        draw.shader        = activeDepthShader;
                        draw.scissor       = {{0, 0}, stage.extent};
                        draw.depth.test    = true;
                        draw.depth.write   = true;
                        draw.depth.compare = reverseDepth ? aurora::CompareOp::GREATER_OR_EQUAL : aurora::CompareOp::LESS_OR_EQUAL;
                        draw.vertices.push_back({gridBinding.vbRange, sizeof(WaterMeshVertex), aurora::VertexInputRate::PER_VERTEX});
                        draw.vertices.push_back({{*outMeshletBuf, 0u, outMeshletBytes},
                                                 sizeof(WaterPatchInstance), aurora::VertexInputRate::PER_INSTANCE});
                        draw.attributes.assign(activeDepthAttrs.begin(), activeDepthAttrs.end());
                        draw.indexed  = aurora::RasterIndexedDraw{gridBinding.ibRange, gridBinding.indexType,
                                                                  aurora::CmdDrawIndexed{}};
                        draw.indirect = aurora::RasterIndirectDraw{{indirectBuf, 0u, sizeof(aurora::CmdDrawIndexed)}, 1u, 0u};
                        pendingDepthDraws.push_back({std::move(draw), depthBindings});
                        if (const auto err = enqueueOceanAnomalies())
                            return *err;
                        continue;
                    }
                }

                // CPU soft-meshlet fallback (mock contexts without transient GPU storage buffers).
                const std::span<const Vector4> activeHoles(whirlpoolHoles.data(), whirlpoolHoleCount);
                const std::span<const Vector4> activeBwPosDir(breakingHolesPosDir.data(), breakingHoleCount);
                const std::span<const Vector4> activeBwExtents(breakingHolesExtents.data(), breakingHoleCount);
                for (const auto &seed : octEntry.seeds) {
                    const uint32_t parentMask = static_cast<uint32_t>(seed.scaleZStitchSubdivFlag.x + 0.5f);
                    const float    mSize      = seed.originAndScaleX.w * 0.5f;
                    const float    baseX      = seed.originAndScaleX.x;
                    const float    baseZ      = seed.originAndScaleX.z;
                    for (uint32_t cz = 0u; cz < 2u; ++cz) {
                        for (uint32_t cx = 0u; cx < 2u; ++cx) {
                            const float mMinX = baseX + static_cast<float>(cx) * mSize;
                            const float mMinZ = baseZ + static_cast<float>(cz) * mSize;
                            if (IsMeshletInsideAnyWhirlpoolHole(mMinX, mMinZ, mMinX + mSize, mMinZ + mSize, xzPad, activeHoles) ||
                                IsMeshletInsideAnyBreakingHole(mMinX, mMinZ, mMinX + mSize, mMinZ + mSize, xzPad, activeBwPosDir,
                                                               activeBwExtents))
                                continue;
                            uint32_t childMask = 0u;
                            childMask |= (cx == 0u) ? (parentMask & 0x11u) : (parentMask & 0x22u);
                            childMask |= (cz == 0u) ? (parentMask & 0x44u) : (parentMask & 0x88u);
                            addToBucket(meshletSubdiv, meshletSubdiv,
                                        WaterPatchInstance{
                                            {mMinX, geom.elevation, mMinZ, mSize},
                                            {mSize, static_cast<float>(childMask), static_cast<float>(meshletSubdiv), 1.f},
                                        });
                        }
                    }
                }
            } else {
                const uint32_t nx      = std::clamp(geom.subdivX, 1u, 64u);
                const uint32_t nz      = std::clamp(geom.subdivZ, 1u, 64u);
                const float    centerX = geom.followCamera ? cameraPos.x : geom.centerOffset.x;
                const float    centerZ = geom.followCamera ? cameraPos.z : geom.centerOffset.z;
                addToBucket(nx, nz,
                            WaterPatchInstance{
                                {centerX - geom.extentX * 0.5f, geom.elevation, centerZ - geom.extentZ * 0.5f, geom.extentX},
                                {geom.extentZ, 0.f, static_cast<float>(nx | (nz << 8u)), 1.f},
                            });
            }

            for (const auto &bucket : buckets) {
                if (bucket.instances.empty())
                    continue;
                ResolvedMeshBinding meshBinding{};
                const uint32_t      gridKey   = (bucket.nx << 16u) | bucket.nz;
                PersistentMeshGpu  *cachedGpu = nullptr;
                if (persistentBuffersSupported) {
                    const auto it = unitGridCache.find(gridKey);
                    if (it != unitGridCache.end() && it->second.vb.IsValid() && it->second.ib.IsValid())
                        cachedGpu = &it->second;
                }
                if (cachedGpu) {
                    auto resolved = resolvePersistentMesh(*cachedGpu);
                    if (const auto *error = std::get_if<aurora::FrameError>(&resolved))
                        return *error;
                    meshBinding = std::get<ResolvedMeshBinding>(resolved);
                } else {
                    const auto grid = BuildWaterUnitGrid(bucket.nx, bucket.nz);
                    auto vbUploaded =
                        context.Upload(std::as_bytes(std::span<const WaterMeshVertex>(grid.vertices)), aurora::BufferUsageFlagBit::VERTEX);
                    if (const auto *error = std::get_if<aurora::FrameError>(&vbUploaded))
                        return *error;
                    auto ibUploaded =
                        context.Upload(std::as_bytes(std::span<const uint16_t>(grid.indices)), aurora::BufferUsageFlagBit::INDEX);
                    if (const auto *error = std::get_if<aurora::FrameError>(&ibUploaded))
                        return *error;
                    meshBinding.vbRange    = std::get<aurora::RasterBufferRange>(vbUploaded);
                    meshBinding.ibRange    = std::get<aurora::RasterBufferRange>(ibUploaded);
                    meshBinding.indexType  = aurora::IndexType::U16;
                    meshBinding.indexCount = static_cast<uint32_t>(grid.indices.size());
                }
                if (meshBinding.indexCount == 0u)
                    continue;

                std::variant<aurora::FrameError, aurora::RasterBufferRange> instUploaded;
                if (geom.type != WaterGeometryType::INFINITE_OCEAN_MESH && !geom.followCamera && bucket.instances.size() == 1u &&
                    persistentBuffersSupported) {
                    const uint64_t instKey = HashBytesFnv1a64(&bucket.instances[0], sizeof(WaterPatchInstance));
                    if (const auto it = staticInstanceCache.find(instKey); it != staticInstanceCache.end()) {
                        instUploaded = resolvePersistentInstance(it->second, bucket.instances[0], "water.instance.static");
                    } else {
                        instUploaded = context.Upload(std::as_bytes(std::span<const WaterPatchInstance>(bucket.instances)),
                                                      aurora::BufferUsageFlagBit::VERTEX);
                    }
                } else {
                    instUploaded = context.Upload(std::as_bytes(std::span<const WaterPatchInstance>(bucket.instances)),
                                                  aurora::BufferUsageFlagBit::VERTEX);
                }
                if (const auto *error = std::get_if<aurora::FrameError>(&instUploaded))
                    return *error;

                aurora::RasterDraw draw;
                draw.shader        = activeDepthShader;
                draw.scissor       = {{0, 0}, stage.extent};
                draw.depth.test    = true;
                draw.depth.write   = true;
                draw.depth.compare = reverseDepth ? aurora::CompareOp::GREATER_OR_EQUAL : aurora::CompareOp::LESS_OR_EQUAL;
                draw.vertices.push_back({meshBinding.vbRange, sizeof(WaterMeshVertex), aurora::VertexInputRate::PER_VERTEX});
                draw.vertices.push_back(
                    {std::get<aurora::RasterBufferRange>(instUploaded), sizeof(WaterPatchInstance), aurora::VertexInputRate::PER_INSTANCE});
                draw.attributes.assign(activeDepthAttrs.begin(), activeDepthAttrs.end());
                draw.indexed = aurora::RasterIndexedDraw{
                    meshBinding.ibRange,
                    meshBinding.indexType,
                    aurora::CmdDrawIndexed{meshBinding.indexCount, static_cast<uint32_t>(bucket.instances.size()), 0u, 0, 0u},
                };

                aurora::PassResourceBindings depthBindings(shared::GetWaterDepthPassReflection());
                if (auto result = depthBindings.UniformData(shared::WaterDepthPassBindings::gWaterDepthParams, depthParams);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gSceneDepth, stage.depth);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFlowMap, flowMapHandle);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Sampler(shared::WaterDepthPassBindings::gFlowSampler, flowSampler);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Sampler(shared::WaterDepthPassBindings::gDepthSampler, depthSampler);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gDetailTex, detailTexHandle);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDisp0, fftDispHandles[0]);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDisp1, fftDispHandles[1]);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDisp2, fftDispHandles[2]);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDeriv0, fftDerivHandles[0]);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDeriv1, fftDerivHandles[1]);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                if (auto result = depthBindings.Image(shared::WaterDepthPassBindings::gFftDeriv2, fftDerivHandles[2]);
                    std::holds_alternative<aurora::FrameError>(result))
                    return result;
                pendingDepthDraws.push_back({std::move(draw), std::move(depthBindings)});
            }
            if (geom.type == WaterGeometryType::INFINITE_OCEAN_MESH) {
                if (const auto err = enqueueOceanAnomalies())
                    return *err;
            }
        }

        if (pendingDepthDraws.empty())
            return aurora::FrameOperationComplete{};

        // Capped half-resolution RGBA16_SFLOAT scene copy (max 1280x720) for refraction & SSR.
        aurora::GraphImageHandle sceneColorCopy;
        if (hasSceneColor && compositeDebugMode == 0u) {
            const float            copyScale = std::min(0.5f, std::min(1280.f / static_cast<float>(stage.extent.width),
                                                                       720.f / static_cast<float>(stage.extent.height)));
            const aurora::Extent2D halfExtent{
                std::max(1u, static_cast<uint32_t>(std::lround(static_cast<float>(stage.extent.width) * copyScale))),
                std::max(1u, static_cast<uint32_t>(std::lround(static_cast<float>(stage.extent.height) * copyScale)))};
            aurora::Image::Descriptor copyDesc;
            copyDesc.format = aurora::PixelFormat::RGBA16_SFLOAT;
            copyDesc.extent = {halfExtent.width, halfExtent.height, 1u};
            copyDesc.usage  = aurora::ImageUsageFlagBit::RENDER_TARGET | aurora::ImageUsageFlagBit::SAMPLED;
            const auto createdCopy = context.CreateImage(copyDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&createdCopy))
                return *error;
            sceneColorCopy = std::get<aurora::GraphImageHandle>(createdCopy);

            aurora::FrameRasterPass copyPass;
            copyPass.color        = sceneColorCopy;
            copyPass.load         = aurora::LoadOp::CLEAR;
            copyPass.store        = aurora::StoreOp::STORE;
            copyPass.profileLabel = "water.scene.copy";

            aurora::RasterDraw copyDraw;
            copyDraw.shader  = shaders[static_cast<uint32_t>(Program::SCENE_COPY)];
            copyDraw.command = {3, 1, 0, 0};
            copyDraw.scissor = {{0, 0}, halfExtent};

            aurora::PassResourceBindings copyBindings(shared::GetWaterSceneCopyPassReflection());
            if (auto result = copyBindings.Image(shared::WaterSceneCopyPassBindings::gSourceColor, stage.color);
                std::holds_alternative<aurora::FrameError>(result))
                return result;
            if (auto result = copyBindings.Sampler(shared::WaterSceneCopyPassBindings::gSourceSampler, sceneColorSampler);
                std::holds_alternative<aurora::FrameError>(result))
                return result;
            shared::WaterSceneCopyParams copyParams{};
            copyParams.depthPolicy  = depthPolicy;
            copyParams.dstInvExtent = {1.f / static_cast<float>(halfExtent.width), 1.f / static_cast<float>(halfExtent.height), 0.f, 0.f};
            if (auto result = copyBindings.UniformData(shared::WaterSceneCopyPassBindings::gCopyParams, copyParams);
                std::holds_alternative<aurora::FrameError>(result))
                return result;
            if (auto result = copyBindings.Image(shared::WaterSceneCopyPassBindings::gSceneDepth, stage.depth);
                std::holds_alternative<aurora::FrameError>(result))
                return result;
            if (auto result = copyBindings.Sampler(shared::WaterSceneCopyPassBindings::gDepthSampler, depthSampler);
                std::holds_alternative<aurora::FrameError>(result))
                return result;
            const aurora::PassResourceBindings *copyGroups[] = {&copyBindings};
            if (auto result = aurora::PassResourceBindings::Apply(context, copyDraw, copyGroups);
                std::holds_alternative<aurora::FrameError>(result))
                return result;
            copyPass.draws.push_back(std::move(copyDraw));
            if (auto result = context.Fullscreen(std::move(copyPass)); std::holds_alternative<aurora::FrameError>(result))
                return result;
        } else {
            auto fb = getPersistent1x1(sceneFallback, "water.scene.fallback", {0u, 0u, 0u, 255u}, aurora::ClearValue{0.f, 0.f, 0.f, 1.f});
            if (const auto *error = std::get_if<aurora::FrameError>(&fb))
                return *error;
            sceneColorCopy = std::get<aurora::GraphImageHandle>(fb);
        }

        // Transient G-buffer attachments: StoreOp::DONT_CARE under TBDR lowers them to on-chip memoryless storage.
        aurora::Image::Descriptor depthDesc;
        depthDesc.format = aurora::PixelFormat::D32;
        depthDesc.extent = {stage.extent.width, stage.extent.height, 1u};
        depthDesc.usage  = aurora::ImageUsageFlagBit::DEPTH_STENCIL;
        const auto createdDepth = context.CreateImage(depthDesc);
        if (const auto *error = std::get_if<aurora::FrameError>(&createdDepth))
            return *error;
        const auto waterDepthImage = std::get<aurora::GraphImageHandle>(createdDepth);

        aurora::Image::Descriptor dataDesc;
        dataDesc.format = aurora::PixelFormat::RGBA16_SFLOAT;
        dataDesc.extent = {stage.extent.width, stage.extent.height, 1u};
        dataDesc.usage  = aurora::ImageUsageFlagBit::RENDER_TARGET | aurora::ImageUsageFlagBit::INPUT_ATTACHMENT |
                          aurora::ImageUsageFlagBit::SAMPLED;
        const auto createdData = context.CreateImage(dataDesc);
        if (const auto *error = std::get_if<aurora::FrameError>(&createdData))
            return *error;
        const auto waterSurfaceDataImage = std::get<aurora::GraphImageHandle>(createdData);

        aurora::Image::Descriptor auxDesc;
        auxDesc.format = aurora::PixelFormat::RGBA8_UNORM;
        auxDesc.extent = {stage.extent.width, stage.extent.height, 1u};
        auxDesc.usage  = aurora::ImageUsageFlagBit::RENDER_TARGET | aurora::ImageUsageFlagBit::INPUT_ATTACHMENT |
                         aurora::ImageUsageFlagBit::SAMPLED;
        const auto createdAux = context.CreateImage(auxDesc);
        if (const auto *error = std::get_if<aurora::FrameError>(&createdAux))
            return *error;
        const auto waterBodyAuxImage = std::get<aurora::GraphImageHandle>(createdAux);

        aurora::Image::Descriptor clipDepthDesc;
        clipDepthDesc.format = aurora::PixelFormat::R32_SFLOAT;
        clipDepthDesc.extent = {stage.extent.width, stage.extent.height, 1u};
        clipDepthDesc.usage  = aurora::ImageUsageFlagBit::RENDER_TARGET | aurora::ImageUsageFlagBit::INPUT_ATTACHMENT |
                               aurora::ImageUsageFlagBit::SAMPLED;
        const auto createdClipDepth = context.CreateImage(clipDepthDesc);
        if (const auto *error = std::get_if<aurora::FrameError>(&createdClipDepth))
            return *error;
        const auto waterClipDepthImage = std::get<aurora::GraphImageHandle>(createdClipDepth);

        // Logical StoreOp::STORE satisfies FrameGraphAnalysis across subpasses; RenderPassPlanner elides dead stores
        // to DONT_CARE and lowers confined transient attachments to MTLStorageModeMemoryless on Apple TBDR.
        const float               clearDepth = reverseDepth ? 0.f : 1.f;
        aurora::FrameSubpassChain chain(context);

        // Subpass 0: water.depth renders water geometry into 3 tile G-buffer slots + transient D32 depth.
        chain.Label("water.depth")
            .Append(waterSurfaceDataImage, aurora::LoadOp::CLEAR, aurora::StoreOp::STORE, aurora::ClearValue{0.f, 0.f, 0.f, 0.f}, {},
                    std::nullopt, 0u)
            .Append(waterBodyAuxImage, aurora::LoadOp::CLEAR, aurora::StoreOp::STORE, aurora::ClearValue{0.f, 0.f, 0.f, 0.f}, {}, std::nullopt,
                    1u)
            .Append(waterClipDepthImage, aurora::LoadOp::CLEAR, aurora::StoreOp::STORE, aurora::ClearValue{clearDepth, 0.f, 0.f, 0.f}, {},
                    std::nullopt, 2u)
            .Depth(waterDepthImage, aurora::LoadOp::CLEAR, aurora::StoreOp::DONT_CARE, clearDepth, false);

        for (auto &pending : pendingDepthDraws) {
            const aurora::PassResourceBindings *groups[] = {&pending.bindings};
            chain.Draw(std::move(pending.draw), groups);
        }

        // Subpass 1: water.surface reads tile G-buffer directly and hardware-blends onto stage.color.
        const auto                &shading = wire.compositeShading;
        shared::WaterSurfaceParams surfaceParams{};
        surfaceParams.viewProjection        = viewProj;
        surfaceParams.inverseViewProjection = invViewProj;
        surfaceParams.camera                = cameraVec;
        surfaceParams.display               = displayVec;
        surfaceParams.depthPolicy           = depthPolicy;
        surfaceParams.scattering            = {shading.scattering.deepColor.x, shading.scattering.deepColor.y,
                                               shading.scattering.deepColor.z, shading.scattering.subsurfaceIntensity};
        surfaceParams.absorption            = {shading.scattering.absorptionScale, shading.scattering.shallowColor.x,
                                               shading.scattering.shallowColor.y, shading.refraction.clarityDistance};
        surfaceParams.reflectionRefraction  = {shading.reflection.fresnelPower,
                                               shading.reflection.enabled ? shading.reflection.minReflectivity : 0.f,
                                               shading.reflection.enabled ? shading.reflection.ssrIntensity : 0.f,
                                               shading.refraction.enabled ? shading.refraction.distortionScale : 0.f};
        surfaceParams.foamParams            = {shading.foam.enabled ? shading.foam.crestFoamScale : 0.f,
                                               shading.foam.enabled ? shading.foam.wakeFoamScale : 0.f,
                                               shading.scattering.shallowColor.z, shading.foam.shorelineFoamWidth};
        surfaceParams.debugAndMisc          = {static_cast<float>(shading.debugView), wire.wind.x, wire.wind.z,
                                               static_cast<float>(wire.wavePhaseSeconds)};

        ResolveLighting(stage, cameraPos, surfaceParams.sunDirectionAndIntensity, surfaceParams.sunColorAndHasSceneColor,
                        surfaceParams.skyZenithAndAmbient, surfaceParams.skyHorizonAndTime, hasSceneColor, wire.wavePhaseSeconds);

        for (uint32_t i = 0; i < WaterStateLimits::MAX_RENDER_WATER_BODIES; ++i) {
            const auto &bs = (i < activeDraws) ? wire.draws[i].shading : shading;
            surfaceParams.bodyScattering[i]          = {bs.scattering.deepColor.x, bs.scattering.deepColor.y,
                                                        bs.scattering.deepColor.z, bs.scattering.subsurfaceIntensity};
            surfaceParams.bodyShallowAndAbsorb[i]    = {bs.scattering.shallowColor.x, bs.scattering.shallowColor.y,
                                                        bs.scattering.shallowColor.z, bs.scattering.absorptionScale};
            surfaceParams.bodySubsurfaceAndClarity[i] = {bs.scattering.subsurfaceColor.x, bs.scattering.subsurfaceColor.y,
                                                         bs.scattering.subsurfaceColor.z, bs.refraction.clarityDistance};
            surfaceParams.bodyReflectionRefraction[i] = {bs.reflection.fresnelPower,
                                                         bs.reflection.enabled ? bs.reflection.minReflectivity : 0.f,
                                                         bs.reflection.enabled ? bs.reflection.ssrIntensity : 0.f,
                                                         bs.refraction.enabled ? bs.refraction.distortionScale : 0.f};
            surfaceParams.bodyFoamAndRoughness[i]     = {bs.foam.tint.x, bs.foam.tint.y, bs.foam.tint.z, bs.reflection.roughness};
        }

        const auto         &surfaceShader = surfaceShaders[surfaceVarIdx];
        aurora::RasterDraw  surfaceDraw;
        surfaceDraw.shader  = surfaceShader;
        surfaceDraw.command = {3, 1, 0, 0};
        surfaceDraw.scissor = {{0, 0}, stage.extent};
        if (compositeDebugMode != 0u) {
            surfaceDraw.blend.blendEn = false;
        } else if (hasSceneColor) {
            surfaceDraw.blend.blendEn      = true;
            surfaceDraw.blend.srcColor     = aurora::BlendFactor::SRC_ALPHA;
            surfaceDraw.blend.dstColor     = aurora::BlendFactor::ONE_MINUS_SRC_ALPHA;
            surfaceDraw.blend.colorBlendOp = aurora::BlendOp::ADD;
            surfaceDraw.blend.srcAlpha     = aurora::BlendFactor::ZERO;
            surfaceDraw.blend.dstAlpha     = aurora::BlendFactor::ONE;
            surfaceDraw.blend.alphaBlendOp = aurora::BlendOp::ADD;
        } else {
            surfaceDraw.blend.blendEn      = true;
            surfaceDraw.blend.srcColor     = aurora::BlendFactor::ONE;
            surfaceDraw.blend.dstColor     = aurora::BlendFactor::ONE_MINUS_SRC_ALPHA;
            surfaceDraw.blend.colorBlendOp = aurora::BlendOp::ADD;
            surfaceDraw.blend.srcAlpha     = aurora::BlendFactor::ONE;
            surfaceDraw.blend.dstAlpha     = aurora::BlendFactor::ONE_MINUS_SRC_ALPHA;
            surfaceDraw.blend.alphaBlendOp = aurora::BlendOp::ADD;
        }

        const auto surfaceRefl = context.GetShaderReflection(surfaceShader);
        if (!surfaceRefl)
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "WaterSurface shader reflection is unavailable"};
        aurora::PassResourceBindings surfaceBindings(*surfaceRefl);
        if (auto result = surfaceBindings.UniformData(shared::WaterSurfacePassBindings::gWaterSurface, surfaceParams);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Image(shared::WaterSurfacePassBindings::gSceneDepth, stage.depth);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Fetch(Name("gWaterClipDepth"), waterClipDepthImage);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Fetch(Name("gWaterSurfaceData"), waterSurfaceDataImage);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Fetch(Name("gWaterBodyAux"), waterBodyAuxImage);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Image(shared::WaterSurfacePassBindings::gSceneColor, sceneColorCopy);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Sampler(shared::WaterSurfacePassBindings::gSceneColorSampler, sceneColorSampler);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Sampler(shared::WaterSurfacePassBindings::gDepthSampler, depthSampler);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Image(shared::WaterSurfacePassBindings::gDetailTex, detailTexHandle);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Sampler(shared::WaterSurfacePassBindings::gDetailSampler, flowSampler);
            std::holds_alternative<aurora::FrameError>(result))
            return result;

        const aurora::PassResourceBindings *surfaceGroups[] = {&surfaceBindings};
        chain.NextSubpass()
            .Label("water.surface")
            .Fetch(waterSurfaceDataImage)
            .Fetch(waterBodyAuxImage)
            .Fetch(waterClipDepthImage)
            .Append(stage.color, aurora::LoadOp::LOAD, aurora::StoreOp::STORE, aurora::ClearValue{0.f, 0.f, 0.f, 1.f}, {}, std::nullopt,
                    3u)
            .Fullscreen(std::move(surfaceDraw), surfaceGroups);

        // Subpass 2: water.tsaa.reactive reuses tile gWaterSurfaceData when TSAA is active.
        if (stage.temporalResponse.graph) {
            const auto        &reactiveShader = reactiveShaders[reactiveVarIdx];
            aurora::RasterDraw reactiveDraw;
            reactiveDraw.shader  = reactiveShader;
            reactiveDraw.command = {3, 1, 0, 0};
            reactiveDraw.scissor = {{0, 0}, stage.extent};
            reactiveDraw.blend.blendEn  = true;
            reactiveDraw.blend.srcColor = reactiveDraw.blend.dstColor = reactiveDraw.blend.srcAlpha = reactiveDraw.blend.dstAlpha =
                aurora::BlendFactor::ONE;
            reactiveDraw.blend.colorBlendOp = reactiveDraw.blend.alphaBlendOp = aurora::BlendOp::ADD;

            const auto reactiveRefl = context.GetShaderReflection(reactiveShader);
            if (!reactiveRefl)
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "WaterReactive shader reflection is unavailable"};
            aurora::PassResourceBindings reactiveBindings(*reactiveRefl);
            if (auto result = reactiveBindings.Fetch(Name("gWaterSurfaceData"), waterSurfaceDataImage);
                std::holds_alternative<aurora::FrameError>(result))
                return result;
            const aurora::PassResourceBindings *reactiveGroups[] = {&reactiveBindings};
            chain.NextSubpass()
                .Label("water.tsaa.reactive")
                .Fetch(waterSurfaceDataImage)
                .Append(stage.temporalResponse, aurora::LoadOp::LOAD, aurora::StoreOp::STORE, aurora::ClearValue{0.f, 0.f, 0.f, 1.f}, {},
                        std::nullopt, 4u)
                .Fullscreen(std::move(reactiveDraw), reactiveGroups);
        }

        if (auto result = chain.End(); std::holds_alternative<aurora::FrameError>(result))
            return result;

        for (PersistentMeshGpu *entry : newlyUploadedPersistent) {
            entry->uploaded = true;
            if (entry->vbStaging.IsValid()) {
                retiredBuffers.push_back(entry->vbStaging);
                entry->vbStaging = {};
            }
            if (entry->ibStaging.IsValid()) {
                retiredBuffers.push_back(entry->ibStaging);
                entry->ibStaging = {};
            }
        }
        for (PersistentBufferSlot *slot : newlyUploadedSlots) {
            slot->uploaded = true;
            if (slot->staging.IsValid()) {
                retiredBuffers.push_back(slot->staging);
                slot->staging = {};
            }
        }
        for (const auto &commit : pendingOceanSeedCommits) {
            if (commit.slot) {
                commit.slot->uploaded    = true;
                commit.slot->contentHash = commit.hash;
                commit.slot->validBytes  = commit.bytes;
            }
        }
        return aurora::FrameOperationComplete{};
    }

    void WaterRenderFeature::OnRetired()
    {
        shaders                    = {};
        depthShaders               = {};
        depthAttributesByVariant   = {};
        surfaceShaders             = {};
        reactiveShaders            = {};
        flowSampler                = {};
        sceneColorSampler          = {};
        depthSampler               = {};
        retiredBuffers.clear();
        detailImage                = {};
        detailImageSupported       = true;
        detailImageUploadedGraph   = 0;
        fftH0Image                 = {};
        fftH0Supported             = true;
        fftH0Key                   = {};
        flowFallback.Reset();
        fftFallback.Reset();
        sceneFallback.Reset();
        identityInstanceGpu.Reset();
        oceanSeedGpuCache.clear();
        staticInstanceCache.clear();
        oceanOctreeCache.clear();
        seedDataScratch.clear();
        unitGridCache.clear();
        customMeshGpuCache.clear();
        polarFunnelGpu             = {};
        plungingRibbonGpu          = {};
        persistentBuffersSupported = true;
        backend                    = aurora::API::DEFAULT;
        preparedBackend            = false;
    }
} // namespace sky::water
