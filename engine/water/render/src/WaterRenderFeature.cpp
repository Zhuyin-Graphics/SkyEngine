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
#include <aurora/renderer/FrameSubpassChain.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/renderer/SceneMedium.h>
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

        float EstimateJonswapRms(float windSpeed, float fetch) noexcept
        {
            const float        omegaP = 22.f * std::pow((kGravity * kGravity) / std::max(windSpeed * fetch, 1.f), 1.f / 3.f);
            const float        alpha  = 0.076f * std::pow((windSpeed * windSpeed) / std::max(fetch * kGravity, 1.f), 0.22f);
            constexpr uint32_t kBins  = 64u;
            constexpr float    kMinOm = 0.1f;
            constexpr float    kMaxOm = 16.0f;
            const float        dOm    = (kMaxOm - kMinOm) / static_cast<float>(kBins);
            float              m0     = 0.f;
            for (uint32_t i = 0u; i < kBins; ++i) {
                const float om    = kMinOm + (static_cast<float>(i) + 0.5f) * dOm;
                const float sigma = (om <= omegaP) ? 0.07f : 0.09f;
                const float delta = (om - omegaP) / std::max(sigma * omegaP, 1e-4f);
                const float r     = std::exp(-0.5f * delta * delta);
                const float om5   = std::max(om * om * om * om * om, 1e-6f);
                const float ratio = omegaP / std::max(om, 1e-4f);
                const float r2    = ratio * ratio;
                const float s     = (alpha * kGravity * kGravity / om5) * std::exp(-1.25f * r2 * r2) * std::pow(3.3f, r);
                m0 += s * dOm;
            }
            return std::sqrt(std::max(m0, 1e-6f));
        }

        std::optional<aurora::FrameError> BuildDepthAttributes(const aurora::Shader                               &depthShader,
                                                               std::array<aurora::RasterVertexAttribute, 4>       &outAttrs)
        {
            const auto &inputs = depthShader.GetReflection().vertexInputs;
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

            if (stage.medium) {
                if (!foundSun) {
                    sunDir       = NormalizeSafe(stage.medium->volume.sunDirection, sunDir);
                    const auto &r = stage.medium->volume.sunRadiance;
                    const float peak = std::max({r.x, r.y, r.z});
                    if (peak > 1e-4f) {
                        sunColor     = {r.x / peak, r.y / peak, r.z / peak};
                        sunIntensity = peak;
                    }
                }
                const Vector3 skyEst = aurora::EvaluateSceneSkyRadiance(*stage.medium, cameraPos);
                if (std::isfinite(skyEst.x) && std::isfinite(skyEst.y) && std::isfinite(skyEst.z) &&
                    (skyEst.x + skyEst.y + skyEst.z) > 1e-4f) {
                    skyZenith  = skyEst;
                    skyHorizon = skyEst * 1.45f + Vector3{0.15f, 0.22f, 0.28f};
                }
                ambient = std::clamp(stage.medium->volume.ambient, 0.05f, 1.f);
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
        if (registeredCustomMeshes.size() >= 256u)
            registeredCustomMeshes.clear();
        registeredCustomMeshes[key] = std::move(patch);
    }

    bool WaterRenderFeature::HasCustomMesh(uint64_t key) const
    {
        if (key == 0u)
            return false;
        std::lock_guard<std::mutex> lock(customMeshMutex);
        return registeredCustomMeshes.contains(key);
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
        if (entry.vb && entry.ib)
            return {};

        const auto createStaged = [&](const void *srcData, uint64_t bytes, aurora::BufferUsageFlags gpuUsage, aurora::BufferPtr &stagingOut,
                                      aurora::BufferPtr &gpuOut) -> std::optional<aurora::FrameError> {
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
            auto staging = std::get<aurora::BufferPtr>(std::move(stageRes));
            if (void *mapped = staging->Map()) {
                std::memcpy(mapped, srcData, static_cast<size_t>(bytes));
                staging->UnMap();
            } else {
                return aurora::FrameError{aurora::FrameErrorCode::OUT_OF_MEMORY, "Water staging buffer map failed"};
            }

            aurora::Buffer::Descriptor gpuDesc;
            gpuDesc.size   = bytes;
            gpuDesc.usage  = gpuUsage | aurora::BufferUsageFlagBit::TRANSFER_DST;
            gpuDesc.memory = aurora::MemoryType::GPU_ONLY;
            auto gpuRes    = context.CreatePersistentBuffer(gpuDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&gpuRes)) {
                if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                    persistentBuffersSupported = false;
                    return {};
                }
                return *error;
            }
            stagingOut = std::move(staging);
            gpuOut     = std::get<aurora::BufferPtr>(std::move(gpuRes));
            return {};
        };

        PersistentMeshGpu next;
        next.vertexCount = vertexCount;
        next.indexCount  = indexCount;
        next.vertexBytes = vertexBytes;
        next.indexBytes  = indexBytes;
        next.indexType   = indexType;
        next.uploaded    = false;

        if (const auto err = createStaged(vertexData, vertexBytes, aurora::BufferUsageFlagBit::VERTEX, next.vbStaging, next.vb))
            return err;
        if (!persistentBuffersSupported)
            return {};
        if (const auto err = createStaged(indexData, indexBytes, aurora::BufferUsageFlagBit::INDEX, next.ibStaging, next.ib))
            return err;
        if (!persistentBuffersSupported)
            return {};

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
        const bool sameDevice = backend == info.backend && epoch == info.deviceEpoch;
        if (!sameDevice) {
            flowSampler                = {};
            sceneColorSampler          = {};
            depthSampler               = {};
            surfaceTileLocalRead       = false;
            depthDebugVariant          = false;
            surfaceDebugVariant        = false;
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
            oceanSeedGpu.Reset();
            staticInstanceCache.clear();
            oceanOctreeKey = {};
            cachedOceanSeeds.clear();
            cachedOceanSeedHash = 0;
            unitGridCache.clear();
            customMeshGpuCache.clear();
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
        constexpr std::array<StaticProgramSpec, 10> kStaticPrograms = {{
            {Program::FFT_INIT, "water/WaterFftHorizontal.slang", nullptr, nullptr, "CSInitSpectrum"},
            {Program::FFT_HORIZ, "water/WaterFftHorizontal.slang", nullptr, nullptr, "CSMain"},
            {Program::FFT_VERT, "water/WaterFftVertical.slang", nullptr, nullptr, "CSMain"},
            {Program::FFT_MIP, "water/WaterFftMip.slang", nullptr, nullptr, "CSMain"},
            {Program::HIZ_BASE, "water/WaterHiZ.slang", nullptr, nullptr, "CSBuildBase"},
            {Program::HIZ_MIP, "water/WaterHiZ.slang", nullptr, nullptr, "CSMipChain"},
            {Program::MESHLET_INIT, "water/WaterMeshletCull.slang", nullptr, nullptr, "CSInit"},
            {Program::MESHLET_CULL, "water/WaterMeshletCull.slang", nullptr, nullptr, "CSMain"},
            {Program::SCENE_COPY, "water/WaterSceneCopy.slang", "VSMain", "FSMain", nullptr},
            {Program::DEPTH, "water/WaterDepth.slang", "VSMain", "FSMain", nullptr},
        }};

        auto prepared          = sameDevice ? shaders : decltype(shaders){};
        auto preparedAttr      = depthAttributes;
        bool needStaticShaders = !sameDevice;
        for (const auto &spec : kStaticPrograms) {
            if (!prepared[static_cast<size_t>(spec.slot)])
                needStaticShaders = true;
        }
        if (needStaticShaders) {
            for (const auto &spec : kStaticPrograms) {
                const auto slotIdx = static_cast<size_t>(spec.slot);
                if (prepared[slotIdx])
                    continue;
                aurora::ShaderTechnique technique;
                if (spec.computeEntry) {
                    technique.compute = {.relativePath = spec.path, .entry = spec.computeEntry};
                } else {
                    technique.vertex   = {.relativePath = spec.path, .entry = spec.vertexEntry};
                    technique.fragment = {.relativePath = spec.path, .entry = spec.fragmentEntry};
                }
                auto compiled = aurora::CompileShaderTechnique(files, info.backend, technique);
                if (const auto *error = std::get_if<aurora::RendererError>(&compiled))
                    return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, error->message};
                auto created = context.CreateShader(std::get<aurora::RenderTechniqueData>(compiled));
                if (const auto *error = std::get_if<aurora::FrameError>(&created))
                    return *error;
                prepared[slotIdx] = std::get<aurora::ShaderPtr>(created);

                if (spec.slot == Program::DEPTH) {
                    if (const auto attrErr = BuildDepthAttributes(*prepared[slotIdx], preparedAttr))
                        return *attrErr;
                }
            }
            shaders           = std::move(prepared);
            depthAttributes   = std::move(preparedAttr);
            backend           = info.backend;
            epoch             = info.deviceEpoch;
            depthDebugVariant = false;
        }

        if (persistentBuffersSupported) {
            const auto ensureUnitGrid = [&](uint32_t nx, uint32_t nz) -> std::optional<aurora::FrameError> {
                const uint32_t gridKey = (nx << 16u) | nz;
                if (unitGridCache.size() >= 32u && !unitGridCache.contains(gridKey))
                    unitGridCache.clear();
                auto &gridEntry = unitGridCache[gridKey];
                if (gridEntry.vb)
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
                if (slot.gpu)
                    return {};
                constexpr uint64_t kBytes = sizeof(WaterPatchInstance);
                aurora::BufferPtr  staging;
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
                    staging = std::get<aurora::BufferPtr>(std::move(stageRes));
                    if (void *mapped = staging->Map()) {
                        std::memcpy(mapped, &inst, static_cast<size_t>(kBytes));
                        staging->UnMap();
                    } else {
                        return aurora::FrameError{aurora::FrameErrorCode::OUT_OF_MEMORY, "Water instance staging map failed"};
                    }
                }
                aurora::Buffer::Descriptor gpuDesc;
                gpuDesc.size   = kBytes;
                gpuDesc.usage  = aurora::BufferUsageFlagBit::VERTEX | aurora::BufferUsageFlagBit::TRANSFER_DST;
                gpuDesc.memory = aurora::MemoryType::GPU_ONLY;
                auto gpuRes    = context.CreatePersistentBuffer(gpuDesc);
                if (const auto *error = std::get_if<aurora::FrameError>(&gpuRes)) {
                    if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                        persistentBuffersSupported = false;
                        return {};
                    }
                    return *error;
                }
                slot.staging       = std::move(staging);
                slot.gpu           = std::get<aurora::BufferPtr>(std::move(gpuRes));
                slot.capacityBytes = kBytes;
                slot.validBytes    = kBytes;
                slot.contentHash   = HashBytesFnv1a64(&inst, static_cast<size_t>(kBytes));
                slot.uploaded      = false;
                return {};
            };

            const WaterPatchInstance identityInst{{0.f, 0.f, 0.f, 1.f}, {1.f, 0.f, 1.f, 0.f}};
            if (const auto err = preparePersistentInstanceSlot(identityInstanceGpu, identityInst, true))
                return *err;

            if (persistentBuffersSupported && !oceanSeedGpu.gpu) {
                constexpr uint64_t         kSeedCapBytes = 1024ull * sizeof(WaterPatchInstance);
                aurora::Buffer::Descriptor seedDesc;
                seedDesc.size   = kSeedCapBytes;
                seedDesc.usage  = aurora::BufferUsageFlagBit::STORAGE | aurora::BufferUsageFlagBit::TRANSFER_DST;
                seedDesc.memory = aurora::MemoryType::GPU_ONLY;
                auto created    = context.CreatePersistentBuffer(seedDesc);
                if (const auto *error = std::get_if<aurora::FrameError>(&created)) {
                    if (error->code == aurora::FrameErrorCode::UNSUPPORTED)
                        persistentBuffersSupported = false;
                    else
                        return *error;
                } else {
                    oceanSeedGpu.Reset();
                    oceanSeedGpu.gpu           = std::get<aurora::BufferPtr>(std::move(created));
                    oceanSeedGpu.capacityBytes = kSeedCapBytes;
                }
            }

            if (persistentBuffersSupported) for (const auto &extPayload : context.GetInputs().prepared->extensions) {
                if (extPayload.feature != GetName())
                    continue;
                const auto inspected = InspectWaterPayloadGeometry(extPayload);
                if (const auto *summary = std::get_if<WaterPayloadGeometrySummary>(&inspected)) {
                    const uint32_t activeDraws = summary->enabled ? summary->drawCount : 0u;
                    for (uint32_t bodyIdx = 0; bodyIdx < activeDraws; ++bodyIdx) {
                        const auto &geomEntry = summary->entries[bodyIdx];
                        const uint64_t meshKey = geomEntry.customMeshKey;
                        if (meshKey != 0u) {
                            if (customMeshGpuCache.size() >= 128u && !customMeshGpuCache.contains(meshKey))
                                customMeshGpuCache.clear();
                            auto &gpuEntry = customMeshGpuCache[meshKey];
                            if (!gpuEntry.vb) {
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
                                if (staticInstanceCache.size() >= 64u && !staticInstanceCache.contains(instKey))
                                    staticInstanceCache.clear();
                                if (const auto err = preparePersistentInstanceSlot(staticInstanceCache[instKey], staticInst, true))
                                    return *err;
                            }
                        }
                        if (!persistentBuffersSupported)
                            break;
                    }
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
        if (!shaders[static_cast<size_t>(Program::FFT_INIT)] || !shaders[static_cast<size_t>(Program::FFT_HORIZ)] ||
            !shaders[static_cast<size_t>(Program::FFT_VERT)] || !shaders[static_cast<size_t>(Program::FFT_MIP)] ||
            !shaders[static_cast<size_t>(Program::HIZ_BASE)] || !shaders[static_cast<size_t>(Program::HIZ_MIP)] ||
            !shaders[static_cast<size_t>(Program::MESHLET_INIT)] || !shaders[static_cast<size_t>(Program::MESHLET_CULL)] ||
            !shaders[static_cast<size_t>(Program::SCENE_COPY)] || !shaders[static_cast<size_t>(Program::DEPTH)] || !target ||
            !stage.depth.graph || !stage.extent.width || !stage.extent.height) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Water shader or scene attachments are unavailable"};
        }

        const auto &wire = std::get<WaterPayload>(decoded);
        if (!wire.enabled || wire.drawCount == 0u)
            return aurora::FrameOperationComplete{};

        const auto caps      = context.GetDeviceCapability();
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

        const auto compileSpecializedShader = [&](Program program,
                                                  const char *path,
                                                  const char *vertEntry,
                                                  const char *fragEntry,
                                                  bool tileLocalRead,
                                                  bool includeTileKey,
                                                  bool debugVariant) -> aurora::FrameOperationResult {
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
            shaders[static_cast<size_t>(program)] = std::get<aurora::ShaderPtr>(created);
            return aurora::FrameOperationComplete{};
        };

        if (depthDebugVariant != wantDebug) {
            if (auto res = compileSpecializedShader(Program::DEPTH, "water/WaterDepth.slang", "VSMain", "FSMain", false, false, wantDebug);
                std::holds_alternative<aurora::FrameError>(res))
                return res;
            if (const auto attrErr = BuildDepthAttributes(*shaders[static_cast<size_t>(Program::DEPTH)], depthAttributes))
                return *attrErr;
            depthDebugVariant = wantDebug;
        }

        if (surfaceTileLocalRead != useTileLocalRead) {
            shaders[static_cast<size_t>(Program::SURFACE)]  = {};
            shaders[static_cast<size_t>(Program::REACTIVE)] = {};
            surfaceTileLocalRead = useTileLocalRead;
        }
        if (surfaceDebugVariant != wantDebug) {
            shaders[static_cast<size_t>(Program::SURFACE)] = {};
            surfaceDebugVariant = wantDebug;
        }
        if (!shaders[static_cast<size_t>(Program::SURFACE)]) {
            if (auto res = compileSpecializedShader(Program::SURFACE, "water/WaterSurface.slang", "VSMain", "FSMain", useTileLocalRead, true,
                                                    wantDebug);
                std::holds_alternative<aurora::FrameError>(res))
                return res;
        }
        if (stage.temporalResponse.graph && !shaders[static_cast<size_t>(Program::REACTIVE)]) {
            if (auto res = compileSpecializedShader(Program::REACTIVE, "water/WaterSurface.slang", "VSReactive", "FSReactive",
                                                    useTileLocalRead, true, false);
                std::holds_alternative<aurora::FrameError>(res))
                return res;
        }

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

        if (!flowSampler) {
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
            flowSampler = std::get<aurora::SamplerPtr>(createdSampler);
        }

        if (!sceneColorSampler) {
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
            sceneColorSampler = std::get<aurora::SamplerPtr>(createdSampler);
        }

        if (!depthSampler) {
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
            depthSampler = std::get<aurora::SamplerPtr>(createdSampler);
        }

        const bool    reverseDepth = stage.view.view.depthMode == aurora::RenderDepthMode::REVERSE;
        const Vector3 cameraPos{camera.v[12], camera.v[13], camera.v[14]};
        const Vector4 cameraVec{cameraPos.x, cameraPos.y, cameraPos.z, stage.view.view.projection.v[15] != 0.f ? 1.f : 0.f};
        const Vector4 displayVec{1.f / stage.extent.width, 1.f / stage.extent.height, backend == aurora::API::VULKAN ? 1.f : -1.f,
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
            bool     dirty = false;
            uint64_t hash  = 0;
            uint64_t bytes = 0;
        } pendingOceanSeedCommit;

        const auto resolvePersistentInstance = [&](PersistentBufferSlot     &slot,
                                                   const WaterPatchInstance &inst,
                                                   const char               *label)
            -> std::variant<aurora::FrameError, aurora::RasterBufferRange> {
            const auto existing = importedInstanceSlots.find(&slot);
            if (existing != importedInstanceSlots.end())
                return existing->second;

            constexpr uint64_t kBytes = sizeof(WaterPatchInstance);
            if (persistentBuffersSupported && slot.gpu && (slot.uploaded || slot.staging)) {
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

        // Build upfront 3-cascade compute FFT textures if any active ocean body has wave energy.
        constexpr uint32_t             kFftSize       = 256u;
        constexpr uint32_t             kFftDerivMips  = 5u;
        constexpr std::array<float, 3> kFftLengths    = {{389.f, 79.f, 13.7f}};
        constexpr std::array<float, 3> kFftKMin       = {{0.f, (2.f * kPi) / 26.f, (2.f * kPi) / 5.2f}};
        constexpr std::array<float, 3> kFftKMax       = {{(2.f * kPi) / 26.f, (2.f * kPi) / 5.2f, (kPi * static_cast<float>(kFftSize)) / 13.7f}};
        constexpr std::array<float, 3> kFftSeeds      = {{1013.f, 2719.f, 4099.f}};
        constexpr std::array<float, 3> kFftAmpBoosts  = {{2.15f, 1.36f, 0.96f}};
        constexpr std::array<float, 3> kFftChopScales = {{1.42f, 1.38f, 1.18f}};
        constexpr std::array<float, 3> kFftFoamBiases = {{0.92f, 0.86f, 0.76f}};
        constexpr std::array<float, 3> kFftDirAligns  = {{0.72f, 0.48f, 0.24f}};
        // Must match kC1/kC2 rotation constants in WaterDepth.slang (0 deg, +29 deg, -41 deg).
        constexpr std::array<float, 3> kFftRotCos     = {{1.0f, 0.8746197f, 0.7547096f}};
        constexpr std::array<float, 3> kFftRotSin     = {{0.0f, 0.4848096f, -0.6560590f}};

        const uint32_t activeDraws = wire.drawCount;
        bool           hasFftOcean = false;
        const WaterRenderBodyDraw *primaryOcean = nullptr;
        for (uint32_t bodyIdx = 0; bodyIdx < activeDraws; ++bodyIdx) {
            if (wire.draws[bodyIdx].bodyType == WaterBodyType::OCEAN) {
                primaryOcean = &wire.draws[bodyIdx];
                hasFftOcean  = true;
                break;
            }
        }

        std::array<aurora::GraphImageHandle, 3> fftDispHandles{};
        std::array<aurora::GraphImageHandle, 3> fftDerivHandles{};
        bool                                    fftActive = false;

        if (hasFftOcean && primaryOcean) {
            const uint32_t pWaveCount = std::min(primaryOcean->gerstner.waveCount, WaterStateLimits::MAX_GERSTNER_WAVES);
            float          ampSqSum   = 0.f;
            float          steepSum   = 0.f;
            float          speedSum   = 0.f;
            uint32_t       activeW    = 0u;
            for (uint32_t i = 0u; i < pWaveCount; ++i) {
                const auto &w = primaryOcean->gerstner.waves[i];
                if (w.amplitude > 1e-5f) {
                    ampSqSum += w.amplitude * w.amplitude;
                    steepSum += w.steepness;
                    speedSum += w.speedScale;
                    ++activeW;
                }
            }
            const float windSpeedRaw = std::hypot(wire.wind.x, wire.wind.z);
            const float gerstnerRms  = std::sqrt(0.5f * ampSqSum);
            float       targetRms    = gerstnerRms;
            if (activeW == 0u && windSpeedRaw > 0.25f)
                targetRms = std::clamp(0.035f * windSpeedRaw, 0.05f, 1.5f);

            if (targetRms > 1e-4f) {
                float windDirX = 1.f;
                float windDirZ = 0.f;
                if (windSpeedRaw > 0.25f) {
                    windDirX = wire.wind.x / windSpeedRaw;
                    windDirZ = wire.wind.z / windSpeedRaw;
                } else if (pWaveCount > 0u) {
                    windDirX = std::cos(primaryOcean->gerstner.waves[0].directionRadians);
                    windDirZ = std::sin(primaryOcean->gerstner.waves[0].directionRadians);
                }

                constexpr float kFetch         = 80000.f;
                const float     effectiveWind  = std::clamp(std::max(windSpeedRaw, 8.0f + gerstnerRms * 20.0f), 5.0f, 26.0f);
                const float     specRms        = EstimateJonswapRms(effectiveWind, kFetch);
                const float     amplitudeScale = std::clamp(targetRms / std::max(specRms, 1e-4f), 0.f, 4.0f);
                const float     avgSteep       = activeW > 0u ? (steepSum / static_cast<float>(activeW)) : 0.25f;
                const float     baseLambda     = std::clamp(avgSteep * 2.8f, 0.45f, 1.25f);
                const float     avgSpeedScale  = activeW > 0u ? std::max(speedSum / static_cast<float>(activeW), 0.05f) : 1.0f;
                const float     phaseSec       = static_cast<float>(wire.wavePhaseSeconds);

                if (amplitudeScale > 1e-4f) {
                    const aurora::RasterImageView mip0View{aurora::ImageViewType::VIEW_2D, 0u, 1u, 0u, 1u};
                    std::array<float, 3>          windCX{};
                    std::array<float, 3>          windCZ{};
                    for (uint32_t c = 0u; c < 3u; ++c) {
                        const float rc = kFftRotCos[c];
                        const float rs = kFftRotSin[c];
                        windCX[c]      = windDirX * rc + windDirZ * rs;
                        windCZ[c]      = -windDirX * rs + windDirZ * rc;
                    }

                    // Persistent 768x256 RGBA32_SFLOAT H0 spectrum atlas (3 cascades side-by-side).
                    const FftH0CacheKey nextKey{
                        .valid         = true,
                        .fetch         = kFetch,
                        .effectiveWind = effectiveWind,
                        .amp0          = amplitudeScale * kFftAmpBoosts[0],
                        .amp1          = amplitudeScale * kFftAmpBoosts[1],
                        .amp2          = amplitudeScale * kFftAmpBoosts[2],
                        .windC0X       = windCX[0],
                        .windC0Z       = windCZ[0],
                        .windC1X       = windCX[1],
                        .windC1Z       = windCZ[1],
                        .windC2X       = windCX[2],
                        .windC2Z       = windCZ[2],
                    };
                    aurora::GraphImageHandle h0Handle{};
                    bool                     needH0Init = true;
                    bool                     h0Export   = false;
                    if (fftH0Supported) {
                        aurora::Image::Descriptor h0Desc;
                        h0Desc.format = aurora::PixelFormat::RGBA32_SFLOAT;
                        h0Desc.extent = {kFftSize * 3u, kFftSize, 1u};
                        h0Desc.usage  = aurora::ImageUsageFlagBit::STORAGE | aurora::ImageUsageFlagBit::SAMPLED;
                        if (!fftH0Image.HasBorrowers() && !fftH0Key.valid) {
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
                                needH0Init         = !impInfo.initialized || !fftH0Key.Matches(nextKey);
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
                    hParams.cascadeLengths     = {kFftLengths[0], kFftLengths[1], kFftLengths[2], kFetch};
                    hParams.cascadeKMin        = {kFftKMin[0], kFftKMin[1], kFftKMin[2], 0.f};
                    hParams.cascadeKMax        = {kFftKMax[0], kFftKMax[1], kFftKMax[2], 0.f};
                    hParams.cascadeSeeds       = {kFftSeeds[0], kFftSeeds[1], kFftSeeds[2], 0.f};
                    hParams.cascadeAmpScales   = {nextKey.amp0, nextKey.amp1, nextKey.amp2, avgSpeedScale};
                    hParams.cascadeDirAligns   = {kFftDirAligns[0], kFftDirAligns[1], kFftDirAligns[2], 0.f};
                    hParams.cascadeWindXY01    = {windCX[0], windCZ[0], windCX[1], windCZ[1]};
                    hParams.cascadeWindXY2AndEnv = {windCX[2], windCZ[2], effectiveWind, phaseSec};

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
                            fftH0Key = nextKey;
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
                    vParams.lambdas    = {baseLambda * kFftChopScales[0], baseLambda * kFftChopScales[1],
                                          baseLambda * kFftChopScales[2], 0.f};
                    vParams.foamBiases = {kFftFoamBiases[0], kFftFoamBiases[1], kFftFoamBiases[2], 2.8f};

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
            }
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
                                                         ? Vector4{1.f / kFftLengths[0], 1.f / kFftLengths[1], 1.f / kFftLengths[2], 1.f}
                                                         : Vector4{0.f, 0.f, 0.f, 0.f};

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
                    if (it != customMeshGpuCache.end() && it->second.vb && it->second.ib)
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
                draw.shader        = shaders[static_cast<uint32_t>(Program::DEPTH)];
                draw.scissor       = {{0, 0}, stage.extent};
                draw.depth.test    = true;
                draw.depth.write   = true;
                draw.depth.compare = reverseDepth ? aurora::CompareOp::GREATER_OR_EQUAL : aurora::CompareOp::LESS_OR_EQUAL;
                draw.vertices.push_back({meshBinding.vbRange, sizeof(WaterMeshVertex), aurora::VertexInputRate::PER_VERTEX});
                draw.vertices.push_back(
                    {std::get<aurora::RasterBufferRange>(instUploaded), sizeof(WaterPatchInstance), aurora::VertexInputRate::PER_INSTANCE});
                draw.attributes.assign(depthAttributes.begin(), depthAttributes.end());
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

                const Vector3 boundsMin{geom.centerOffset.x - geom.extentX * 0.5f, geom.elevation,
                                        geom.centerOffset.z - geom.extentZ * 0.5f};
                const Vector3 boundsMax{geom.centerOffset.x + geom.extentX * 0.5f, geom.elevation,
                                        geom.centerOffset.z + geom.extentZ * 0.5f};

                // Cache CPU 3D octree traversal across frames when camera/viewProj/params are unchanged.
                OceanOctreeCacheKey nextOctKey;
                nextOctKey.valid         = true;
                nextOctKey.bodyIdx       = bodyIdx;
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

                if (!oceanOctreeKey.Matches(nextOctKey)) {
                    const auto octNodes =
                        InfiniteOceanGeometry(s).BuildOctreeNodes(cameraPos, boundsMin, boundsMax, &viewProj, cullVertPad, &ssLod);
                    cachedOceanSeeds.clear();
                    cachedOceanSeeds.reserve(octNodes.size());
                    for (const auto &node : octNodes) {
                        const uint32_t packedMask = (static_cast<uint32_t>(node.edgeStitchMask) & 0xFu) |
                                                    ((static_cast<uint32_t>(node.finerNeighborMask) & 0xFu) << 4u);
                        const float minX = node.center.x - node.size * 0.5f;
                        const float minZ = node.center.z - node.size * 0.5f;
                        cachedOceanSeeds.push_back(WaterPatchInstance{
                            {minX, geom.elevation, minZ, node.size},
                            {static_cast<float>(packedMask), 0.f, 0.f, 0.f},
                        });
                    }
                    cachedOceanSeedHash = cachedOceanSeeds.empty()
                                              ? 0u
                                              : HashBytesFnv1a64(cachedOceanSeeds.data(),
                                                                 cachedOceanSeeds.size() * sizeof(WaterPatchInstance));
                    oceanOctreeKey      = nextOctKey;
                }

                // Try single-grid GPU Compute Soft-Meshlet culling + Hi-Z occlusion + DrawIndexedIndirect.
                const uint32_t seedCount = static_cast<uint32_t>(cachedOceanSeeds.size());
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
                                if (it != unitGridCache.end() && it->second.vb && it->second.ib)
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
                        if (persistentBuffersSupported && oceanSeedGpu.gpu && oceanSeedGpu.capacityBytes >= seedBytes) {
                            const auto initState = oceanSeedGpu.uploaded ? aurora::CopyBufferState::SHADER_READ
                                                                         : aurora::CopyBufferState::COMMON;
                            auto imp = context.ImportBuffer(oceanSeedGpu.gpu, initState, aurora::CopyBufferState::SHADER_READ,
                                                            oceanSeedGpu.uploaded);
                            if (const auto *error = std::get_if<aurora::FrameError>(&imp)) {
                                if (error->code == aurora::FrameErrorCode::UNSUPPORTED)
                                    persistentBuffersSupported = false;
                                else
                                    return *error;
                            } else {
                                const auto seedHandle = std::get<aurora::GraphBufferHandle>(imp);
                                const bool needUpload = !oceanSeedGpu.uploaded || oceanSeedGpu.contentHash != cachedOceanSeedHash ||
                                                        oceanSeedGpu.validBytes != seedBytes;
                                if (needUpload) {
                                    auto seedUploaded = context.Upload(
                                        std::as_bytes(std::span<const WaterPatchInstance>(cachedOceanSeeds)),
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
                                    pendingOceanSeedCommit = {true, cachedOceanSeedHash, seedBytes};
                                }
                                seedRange          = {seedHandle, 0, seedBytes};
                                usedPersistentSeed = true;
                            }
                        }
                        if (!usedPersistentSeed) {
                            auto seedUploaded = context.Upload(std::as_bytes(std::span<const WaterPatchInstance>(cachedOceanSeeds)),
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
                        cParams.displayAndFft     = {displayVec.z, 1.f / kFftLengths[0], 1.f / kFftLengths[1], 1.f / kFftLengths[2]};
                        cParams.indirectAndFlags  = {static_cast<float>(gridBinding.indexCount), bodyUsesFft ? 1.f : 0.f,
                                                     useHiz ? 1.f : 0.f, 0.f};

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
                        draw.shader        = shaders[static_cast<uint32_t>(Program::DEPTH)];
                        draw.scissor       = {{0, 0}, stage.extent};
                        draw.depth.test    = true;
                        draw.depth.write   = true;
                        draw.depth.compare = reverseDepth ? aurora::CompareOp::GREATER_OR_EQUAL : aurora::CompareOp::LESS_OR_EQUAL;
                        draw.vertices.push_back({gridBinding.vbRange, sizeof(WaterMeshVertex), aurora::VertexInputRate::PER_VERTEX});
                        draw.vertices.push_back({{*outMeshletBuf, 0u, outMeshletBytes},
                                                 sizeof(WaterPatchInstance), aurora::VertexInputRate::PER_INSTANCE});
                        draw.attributes.assign(depthAttributes.begin(), depthAttributes.end());
                        draw.indexed  = aurora::RasterIndexedDraw{gridBinding.ibRange, gridBinding.indexType,
                                                                  aurora::CmdDrawIndexed{}};
                        draw.indirect = aurora::RasterIndirectDraw{{indirectBuf, 0u, sizeof(aurora::CmdDrawIndexed)}, 1u, 0u};
                        pendingDepthDraws.push_back({std::move(draw), depthBindings});
                        continue;
                    }
                }

                // CPU soft-meshlet fallback (mock contexts without transient GPU storage buffers).
                for (const auto &seed : cachedOceanSeeds) {
                    const uint32_t parentMask = static_cast<uint32_t>(seed.scaleZStitchSubdivFlag.x + 0.5f);
                    const float    mSize      = seed.originAndScaleX.w * 0.5f;
                    const float    baseX      = seed.originAndScaleX.x;
                    const float    baseZ      = seed.originAndScaleX.z;
                    for (uint32_t cz = 0u; cz < 2u; ++cz) {
                        for (uint32_t cx = 0u; cx < 2u; ++cx) {
                            uint32_t childMask = 0u;
                            childMask |= (cx == 0u) ? (parentMask & 0x11u) : (parentMask & 0x22u);
                            childMask |= (cz == 0u) ? (parentMask & 0x44u) : (parentMask & 0x88u);
                            addToBucket(meshletSubdiv, meshletSubdiv,
                                        WaterPatchInstance{
                                            {baseX + static_cast<float>(cx) * mSize, geom.elevation,
                                             baseZ + static_cast<float>(cz) * mSize, mSize},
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
                    if (it != unitGridCache.end() && it->second.vb && it->second.ib)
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
                draw.shader        = shaders[static_cast<uint32_t>(Program::DEPTH)];
                draw.scissor       = {{0, 0}, stage.extent};
                draw.depth.test    = true;
                draw.depth.write   = true;
                draw.depth.compare = reverseDepth ? aurora::CompareOp::GREATER_OR_EQUAL : aurora::CompareOp::LESS_OR_EQUAL;
                draw.vertices.push_back({meshBinding.vbRange, sizeof(WaterMeshVertex), aurora::VertexInputRate::PER_VERTEX});
                draw.vertices.push_back(
                    {std::get<aurora::RasterBufferRange>(instUploaded), sizeof(WaterPatchInstance), aurora::VertexInputRate::PER_INSTANCE});
                draw.attributes.assign(depthAttributes.begin(), depthAttributes.end());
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

        const auto         &surfaceShader = shaders[static_cast<uint32_t>(Program::SURFACE)];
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

        aurora::PassResourceBindings surfaceBindings(surfaceShader->GetReflection());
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
            const auto        &reactiveShader = shaders[static_cast<uint32_t>(Program::REACTIVE)];
            aurora::RasterDraw reactiveDraw;
            reactiveDraw.shader  = reactiveShader;
            reactiveDraw.command = {3, 1, 0, 0};
            reactiveDraw.scissor = {{0, 0}, stage.extent};
            reactiveDraw.blend.blendEn  = true;
            reactiveDraw.blend.srcColor = reactiveDraw.blend.dstColor = reactiveDraw.blend.srcAlpha = reactiveDraw.blend.dstAlpha =
                aurora::BlendFactor::ONE;
            reactiveDraw.blend.colorBlendOp = reactiveDraw.blend.alphaBlendOp = aurora::BlendOp::ADD;

            aurora::PassResourceBindings reactiveBindings(reactiveShader->GetReflection());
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
            entry->uploaded  = true;
            entry->vbStaging = {};
            entry->ibStaging = {};
        }
        for (PersistentBufferSlot *slot : newlyUploadedSlots) {
            slot->uploaded = true;
            slot->staging  = {};
        }
        if (pendingOceanSeedCommit.dirty) {
            oceanSeedGpu.uploaded    = true;
            oceanSeedGpu.contentHash = pendingOceanSeedCommit.hash;
            oceanSeedGpu.validBytes  = pendingOceanSeedCommit.bytes;
        }
        return aurora::FrameOperationComplete{};
    }

    void WaterRenderFeature::OnRetired()
    {
        shaders                    = {};
        depthAttributes            = {};
        flowSampler                = {};
        sceneColorSampler          = {};
        depthSampler               = {};
        surfaceTileLocalRead       = false;
        depthDebugVariant          = false;
        surfaceDebugVariant        = false;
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
        oceanSeedGpu.Reset();
        staticInstanceCache.clear();
        oceanOctreeKey = {};
        cachedOceanSeeds.clear();
        cachedOceanSeedHash = 0;
        seedDataScratch.clear();
        unitGridCache.clear();
        customMeshGpuCache.clear();
        persistentBuffersSupported = true;
        backend                    = aurora::API::DEFAULT;
        epoch                      = 0;
    }
} // namespace sky::water
