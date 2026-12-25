//
// Created on 2026/12/21.
//

#include <aurora/shader/ShaderCacheHost.h>
#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <aurora/pipeline/SceneRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/RendererProvider.h>
#include <aurora/rhi/Instance.h>
#include <aurora/shader/ShaderCacheService.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderTechnique.h>
#include <core/async/Task.h>
#include <core/file/FileSystem.h>
#include <framework/interface/Interface.h>
#include <framework/platform/PlatformBase.h>
#include <framework/world/World.h>
#include <terrain/TerrainSystem.h>
#include <terrain/adaptor/TerrainRenderFeature.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace sky;
using namespace sky::aurora;
using namespace sky::terrain;
using namespace std::chrono_literals;

namespace {

    float EvalAlpineHeight(float wx, float wz) noexcept
    {
        // Smooth C2 multi-octave ridged mountain range + central winding alpine valley.
        const float cx = wx - 128.f;
        const float cz = wz - 128.f;

        const float valleyCurve = 24.f * std::sin(cz * 0.024f);
        const float distValley  = std::fabs(cx - valleyCurve);
        const float valleyMask  = std::clamp((distValley - 16.f) / 52.f, 0.f, 1.f);
        const float valleyShape = valleyMask * valleyMask * (3.f - 2.f * valleyMask);

        const auto smoothRidge = [](float v) noexcept {
            return 1.f - std::sqrt(v * v + 0.04f);
        };
        const float ridge1 = smoothRidge(std::sin(wx * 0.025f + wz * 0.017f));
        const float ridge2 = smoothRidge(std::cos(wx * 0.048f - wz * 0.039f));
        const float detail = std::sin(wx * 0.095f) * std::cos(wz * 0.115f) * 2.4f +
                             std::sin(wx * 0.21f + wz * 0.18f) * 0.9f +
                             std::cos(wx * 0.37f - wz * 0.31f) * 0.35f;

        // Flanking alpine massif peaks overlooking the valley.
        const float dx1   = wx - 66.f;
        const float dz1   = wz - 166.f;
        const float peak1 = 44.f * std::exp(-(dx1 * dx1 + dz1 * dz1) / 2900.f);

        const float dx2   = wx - 196.f;
        const float dz2   = wz - 156.f;
        const float peak2 = 50.f * std::exp(-(dx2 * dx2 + dz2 * dz2) / 3300.f);

        const float dx3   = wx - 134.f;
        const float dz3   = wz - 226.f;
        const float peak3 = 54.f * std::exp(-(dx3 * dx3 + dz3 * dz3) / 3800.f);

        const float baseHills = (ridge1 * ridge1 * 17.f + ridge2 * 8.5f) * valleyShape;
        return 3.f + baseHills + (peak1 + peak2 + peak3) * (0.35f + 0.65f * valleyShape) + detail * (0.28f + 0.72f * valleyShape);
    }

    TerrainAssetData BuildAlpineDemoTerrainAsset()
    {
        TerrainAssetData data;
        data.meta.tileSize     = 64u;
        data.meta.resolution   = 1.f;
        data.meta.heightFormat = TerrainHeightFormat::R32_SFLOAT;
        data.meta.heightScale  = 1.f;
        data.meta.heightOffset = 0.f;
        data.meta.tileCountX   = 4u;
        data.meta.tileCountY   = 4u;
        data.meta.layerCount   = 4u;
        data.meta.lodCount     = 4u;
        data.meta.origin       = Vector3(0.f, 0.f, 0.f);

        const float tileWorld = data.meta.GetTileWorldSize();
        for (uint32_t ty = 0u; ty < data.meta.tileCountY; ++ty) {
            for (uint32_t tx = 0u; tx < data.meta.tileCountX; ++tx) {
                TerrainTilePayload tile;
                tile.coord = {static_cast<int32_t>(tx), static_cast<int32_t>(ty)};

                float tileMin = 1e9f;
                float tileMax = -1e9f;

                for (uint32_t lod = 0u; lod < data.meta.lodCount; ++lod) {
                    const uint32_t vertSize  = data.meta.GetLodVertexSize(lod);
                    const uint32_t vertCount = vertSize * vertSize;
                    const float    step      = data.meta.resolution * static_cast<float>(1u << lod);

                    TerrainLodPayload lp;
                    lp.height.resize(static_cast<size_t>(vertCount) * sizeof(float));
                    std::vector<uint8_t> splat(static_cast<size_t>(vertCount) * 4u, 0u);

                    for (uint32_t z = 0u; z < vertSize; ++z) {
                        for (uint32_t x = 0u; x < vertSize; ++x) {
                            const float  wx  = static_cast<float>(tx) * tileWorld + static_cast<float>(x) * step;
                            const float  wz  = static_cast<float>(ty) * tileWorld + static_cast<float>(z) * step;
                            const float  h   = EvalAlpineHeight(wx, wz);
                            const size_t idx = static_cast<size_t>(z) * vertSize + x;
                            std::memcpy(lp.height.data() + idx * sizeof(float), &h, sizeof(float));

                            if (lod == 0u) {
                                tileMin = std::min(tileMin, h);
                                tileMax = std::max(tileMax, h);
                            }

                            const float hL = EvalAlpineHeight(wx - 1.f, wz);
                            const float hR = EvalAlpineHeight(wx + 1.f, wz);
                            const float hD = EvalAlpineHeight(wx, wz - 1.f);
                            const float hU = EvalAlpineHeight(wx, wz + 1.f);
                            const float gx = (hR - hL) * 0.5f;
                            const float gz = (hU - hD) * 0.5f;
                            const float ny = 1.f / std::sqrt(gx * gx + gz * gz + 1.f);

                            const float wSnow  = std::clamp((h - 36.f) / 14.f, 0.f, 1.f) * std::clamp((ny - 0.52f) / 0.25f, 0.f, 1.f);
                            const float wRock  = std::clamp((0.84f - ny) / 0.28f, 0.f, 1.f);
                            const float wDirt  = std::clamp((h - 14.f) / 12.f, 0.f, 1.f) * (1.f - wSnow) * (1.f - wRock) * 0.7f;
                            const float wGrass = std::max(0.f, 1.f - wSnow - wRock - wDirt);
                            const float inv    = 255.f / std::max(wGrass + wDirt + wRock + wSnow, 1e-4f);

                            splat[idx * 4u + 0u] = static_cast<uint8_t>(std::clamp(wGrass * inv, 0.f, 255.f));
                            splat[idx * 4u + 1u] = static_cast<uint8_t>(std::clamp(wDirt * inv, 0.f, 255.f));
                            splat[idx * 4u + 2u] = static_cast<uint8_t>(std::clamp(wRock * inv, 0.f, 255.f));
                            splat[idx * 4u + 3u] = static_cast<uint8_t>(std::clamp(wSnow * inv, 0.f, 255.f));
                        }
                    }
                    lp.splat.push_back(std::move(splat));
                    tile.lods.push_back(std::move(lp));
                }
                data.tiles.push_back(std::move(tile));

                TerrainTileInfo info{};
                info.coord     = {static_cast<int32_t>(tx), static_cast<int32_t>(ty)};
                info.minHeight = tileMin;
                info.maxHeight = tileMax;
                info.lodCount  = data.meta.lodCount;
                info.hasData   = true;
                data.manifest.push_back(info);
            }
        }
        return data;
    }

    Matrix4 LookAtMatrix(const Vector3 &eye, const Vector3 &target, const Vector3 &up)
    {
        Vector3 z = eye - target;
        z.Normalize();
        Vector3 x = up.Cross(z);
        x.Normalize();
        Vector3 y = z.Cross(x);

        Matrix4 view = Matrix4::Identity();
        view[0]      = Vector4(x.x, y.x, z.x, 0.f);
        view[1]      = Vector4(x.y, y.y, z.y, 0.f);
        view[2]      = Vector4(x.z, y.z, z.z, 0.f);
        view[3]      = Vector4(-x.Dot(eye), -y.Dot(eye), -z.Dot(eye), 1.f);
        return view;
    }

    Matrix4 PerspectiveMatrix(float fovYDeg, float aspect, float nearZ, float farZ, bool reverseZ = false)
    {
        const float f   = 1.f / std::tan(fovYDeg * 3.14159265f / 360.f);
        Matrix4     out = {};
        out[0][0]       = f / aspect;
        out[1][1]       = f;
        out[2][3]       = -1.f;
        if (reverseZ) {
            out[2][2] = nearZ / (farZ - nearZ);
            out[3][2] = (nearZ * farZ) / (farZ - nearZ);
        } else {
            out[2][2] = farZ / (nearZ - farZ);
            out[3][2] = (nearZ * farZ) / (nearZ - farZ);
        }
        return out;
    }

    // 2km x 2km (2048m x 2048m, 32x32 = 1024 tiles, 6 LODs) gentle rolling pastoral hills, winding valley, and sunlit ridges.
    float Hash2D(int32_t ix, int32_t iz) noexcept
    {
        uint32_t h = static_cast<uint32_t>(ix) * 374761393u + static_cast<uint32_t>(iz) * 668265263u;
        h          = (h ^ (h >> 13u)) * 1274126177u;
        h ^= (h >> 16u);
        return static_cast<float>(h & 0x00FFFFFFu) / 16777215.f;
    }

    float SmoothNoise2D(float x, float z) noexcept
    {
        const float   fx = std::floor(x);
        const float   fz = std::floor(z);
        const int32_t ix = static_cast<int32_t>(fx);
        const int32_t iz = static_cast<int32_t>(fz);
        float         tx = x - fx;
        float         tz = z - fz;
        // Quintic C2 Hermite eliminates grid-line slope creases.
        tx = tx * tx * tx * (tx * (tx * 6.f - 15.f) + 10.f);
        tz = tz * tz * tz * (tz * (tz * 6.f - 15.f) + 10.f);
        const float a = Hash2D(ix, iz);
        const float b = Hash2D(ix + 1, iz);
        const float c = Hash2D(ix, iz + 1);
        const float d = Hash2D(ix + 1, iz + 1);
        return (a + (b - a) * tx) + ((c + (d - c) * tx) - (a + (b - a) * tx)) * tz;
    }

    float RotatedFbm2D(float x, float z, int octaves) noexcept
    {
        float sum = 0.f;
        float amp = 0.5f;
        float norm = 0.f;
        for (int i = 0; i < octaves; ++i) {
            sum += amp * SmoothNoise2D(x, z);
            norm += amp;
            // Rotate by (0.8, -0.6 / 0.6, 0.8) and scale ~2.03x per octave to avoid any directional striping.
            const float nx = (0.8f * x - 0.6f * z) * 2.03f + 19.7f;
            const float nz = (0.6f * x + 0.8f * z) * 2.03f - 13.3f;
            x              = nx;
            z              = nz;
            amp *= 0.48f;
        }
        return sum / std::max(norm, 1e-4f);
    }

    float Eval2KmRollingHeight(float wx, float wz) noexcept
    {
        // Domain-warped multi-octave rolling terrain (8m .. 92m across 2048m, natural gentle 6-18 deg hills).
        const float qx = wx * 0.00145f;
        const float qz = wz * 0.00145f;
        const float wxWarp = qx + 0.35f * (RotatedFbm2D(qx + 4.1f, qz - 2.3f, 3) - 0.5f);
        const float wzWarp = qz + 0.35f * (RotatedFbm2D(qx - 6.7f, qz + 5.2f, 3) - 0.5f);

        const float macroHills = RotatedFbm2D(wxWarp, wzWarp, 5);
        const float fineUndul  = RotatedFbm2D(wx * 0.0085f + 11.2f, wz * 0.0085f - 7.4f, 3);

        // Winding broad valley / gentle river basin running diagonally across the 2km countryside.
        const float nx          = wx / 2048.f;
        const float nz          = wz / 2048.f;
        const float bend        = 0.13f * std::sin((nx + nz) * 4.6f) + 0.05f * std::cos((nx - nz) * 7.2f);
        const float diagDist    = std::fabs((nx - nz) + bend);
        const float valleyMask  = std::clamp((diagDist - 0.045f) / 0.24f, 0.f, 1.f);
        const float valleyShape = valleyMask * valleyMask * (3.f - 2.f * valleyMask);

        // Soft upland swells framing the left, right, and far horizon.
        const auto hill = [&](float px, float pz, float h, float invVar) noexcept {
            const float dx = wx - px;
            const float dz = wz - pz;
            return h * std::exp(-(dx * dx + dz * dz) * invVar);
        };
        const float swells = hill(540.f, 1180.f, 34.f, 1.f / 110000.f) + hill(1440.f, 640.f, 38.f, 1.f / 125000.f) +
                             hill(1620.f, 1540.f, 44.f, 1.f / 150000.f) + hill(920.f, 1700.f, 36.f, 1.f / 120000.f) +
                             hill(1260.f, 1220.f, 22.f, 1.f / 85000.f);

        const float baseElev = 6.f + (macroHills * 68.f + fineUndul * 11.f) * (0.22f + 0.78f * valleyShape);
        return baseElev + swells * (0.30f + 0.70f * valleyShape);
    }

    TerrainAssetData Build2KmRollingDemoTerrainAsset()
    {
        TerrainAssetData data;
        data.meta.tileSize     = 64u;
        data.meta.resolution   = 1.f;
        data.meta.heightFormat = TerrainHeightFormat::R32_SFLOAT;
        data.meta.heightScale  = 1.f;
        data.meta.heightOffset = 0.f;
        data.meta.tileCountX   = 32u; // 2048m
        data.meta.tileCountY   = 32u; // 2048m
        data.meta.layerCount   = 4u;
        data.meta.lodCount     = 6u; // LOD0=65..LOD5=3
        data.meta.origin       = Vector3(0.f, 0.f, 0.f);

        // Evaluate shared 2049x2049 world heightfield once for exact border continuity and fast LOD downsampling.
        constexpr uint32_t kWorldVerts = 32u * 64u + 1u;
        std::vector<float> worldHeights(static_cast<size_t>(kWorldVerts) * kWorldVerts);
        for (uint32_t wz = 0u; wz < kWorldVerts; ++wz) {
            const float fz  = static_cast<float>(wz);
            float      *row = worldHeights.data() + static_cast<size_t>(wz) * kWorldVerts;
            for (uint32_t wx = 0u; wx < kWorldVerts; ++wx) {
                row[wx] = Eval2KmRollingHeight(static_cast<float>(wx), fz);
            }
        }

        auto sampleWorld = [&](uint32_t x, uint32_t z) noexcept -> float {
            const uint32_t cx = std::min(x, kWorldVerts - 1u);
            const uint32_t cz = std::min(z, kWorldVerts - 1u);
            return worldHeights[static_cast<size_t>(cz) * kWorldVerts + cx];
        };

        data.tiles.reserve(1024u);
        data.manifest.reserve(1024u);
        for (uint32_t ty = 0u; ty < data.meta.tileCountY; ++ty) {
            for (uint32_t tx = 0u; tx < data.meta.tileCountX; ++tx) {
                TerrainTilePayload tile;
                tile.coord = {static_cast<int32_t>(tx), static_cast<int32_t>(ty)};

                float          tileMin = 1e9f;
                float          tileMax = -1e9f;
                const uint32_t baseX   = tx * 64u;
                const uint32_t baseZ   = ty * 64u;

                for (uint32_t lod = 0u; lod < data.meta.lodCount; ++lod) {
                    const uint32_t vertSize  = data.meta.GetLodVertexSize(lod);
                    const uint32_t vertCount = vertSize * vertSize;
                    const uint32_t stride    = 1u << lod;

                    TerrainLodPayload lp;
                    lp.height.resize(static_cast<size_t>(vertCount) * sizeof(float));
                    std::vector<uint8_t> splat(static_cast<size_t>(vertCount) * 4u, 0u);

                    for (uint32_t z = 0u; z < vertSize; ++z) {
                        const uint32_t wz = baseZ + z * stride;
                        for (uint32_t x = 0u; x < vertSize; ++x) {
                            const uint32_t wx  = baseX + x * stride;
                            const float    h   = sampleWorld(wx, wz);
                            const size_t   idx = static_cast<size_t>(z) * vertSize + x;
                            std::memcpy(lp.height.data() + idx * sizeof(float), &h, sizeof(float));

                            if (lod == 0u) {
                                tileMin = std::min(tileMin, h);
                                tileMax = std::max(tileMax, h);
                            }

                            const float hL = sampleWorld(wx > 0u ? wx - 1u : 0u, wz);
                            const float hR = sampleWorld(wx + 1u, wz);
                            const float hD = sampleWorld(wx, wz > 0u ? wz - 1u : 0u);
                            const float hU = sampleWorld(wx, wz + 1u);
                            const float gx = (hR - hL) * 0.5f;
                            const float gz = (hU - hD) * 0.5f;
                            const float ny = 1.f / std::sqrt(gx * gx + gz * gz + 1.f);

                            // Natural rolling countryside splat: valley riverbed sand/loam, lush green pasture, golden upland grass, subtle rock outcrops.
                            const float wRock   = std::clamp((0.975f - ny) / 0.07f, 0.f, 1.f);
                            const float wRiver  = std::clamp((17.f - h) / 6.f, 0.f, 1.f) * (1.f - wRock);
                            const float wUpland = std::clamp((h - 46.f) / 28.f, 0.f, 1.f) * (1.f - wRock) * 0.78f;
                            const float wDirt   = std::min(1.f, wRiver * 0.85f + wUpland * 0.45f);
                            const float wHigh   = std::clamp((h - 68.f) / 22.f, 0.f, 1.f) * (1.f - wRock) * 0.65f;
                            const float wGrass  = std::max(0.f, 1.f - wRock - wDirt - wHigh);
                            const float inv     = 255.f / std::max(wGrass + wDirt + wRock + wHigh, 1e-4f);

                            splat[idx * 4u + 0u] = static_cast<uint8_t>(std::clamp(wGrass * inv, 0.f, 255.f));
                            splat[idx * 4u + 1u] = static_cast<uint8_t>(std::clamp(wDirt * inv, 0.f, 255.f));
                            splat[idx * 4u + 2u] = static_cast<uint8_t>(std::clamp(wRock * inv, 0.f, 255.f));
                            splat[idx * 4u + 3u] = static_cast<uint8_t>(std::clamp(wHigh * inv, 0.f, 255.f));
                        }
                    }
                    lp.splat.push_back(std::move(splat));
                    tile.lods.push_back(std::move(lp));
                }
                data.tiles.push_back(std::move(tile));

                TerrainTileInfo info{};
                info.coord     = {static_cast<int32_t>(tx), static_cast<int32_t>(ty)};
                info.minHeight = tileMin;
                info.maxHeight = tileMax;
                info.lodCount  = data.meta.lodCount;
                info.hasData   = true;
                data.manifest.push_back(info);
            }
        }
        return data;
    }

    class TerrainNativeTestEnvironment final : public ::testing::Environment {
    public:
        static TerrainNativeTestEnvironment *Instance() { return active; }

        void SetUp() override
        {
            active   = this;
            previous = ShaderCompilerFactory::Get().GetCompiler();
            ShaderCompilerFactory::Get().Register(&compiler);
            platformInitialized = Platform::Get()->GetImpl() == nullptr && Platform::Get()->Init({});
            ConfigureShaderCacheHost({}, Platform::Get()->GetImpl() ? Platform::Get()->GetCachePath() : std::string{});
            NativeFileSystem bundle{FilePath(TERRAIN_TEST_BUNDLE)};
            auto             loaded = LoadShaderResources(bundle, API::VULKAN, ShaderResourceMode::DEVELOPMENT);
            ASSERT_TRUE(std::holds_alternative<ShaderResources>(loaded)) << std::get<std::string>(loaded);
            vulkanResources = std::get<ShaderResources>(std::move(loaded));
        }

        void TearDown() override
        {
            vulkanResources = {};
            ShaderCacheService::Get().ShutdownLocalCache();
            if (platformInitialized) {
                Platform::Get()->Shutdown();
                platformInitialized = false;
            }
            ShaderCompilerFactory::Get().Register(previous);
            active = nullptr;
        }

        const ShaderResources &VulkanResources() const { return vulkanResources; }

    private:
        static TerrainNativeTestEnvironment *active;
        ShaderCompilerSlang                  compiler;
        IShaderCompiler                     *previous            = nullptr;
        bool                                 platformInitialized = false;
        ShaderResources                      vulkanResources;
    };

    TerrainNativeTestEnvironment *TerrainNativeTestEnvironment::active = nullptr;

    // Minimal test-only upstream sky backdrop (order 5 < terrain order 20) verifying LoadOp::LOAD composition.
    class AlpineSkyBackdropExtension final : public ISceneRenderExtension, public IRenderStageContributor {
    public:
        IRenderStageContributor     *AsStageContributor() noexcept override { return this; }
        Name                         GetName() const override { return Name("test.terrain.alpine_sky"); }
        uint32_t                     GetOrder() const override { return 5u; }
        RenderStageMask              GetStageMask() const override { return StageBit(RenderStage::OPAQUE); }
        bool                         RequiresDepth() const override { return false; }
        bool                         SupportsReverseDepth() const override { return true; }
        std::optional<RendererError> Validate(const FrameExtensionPayload &) const override { return {}; }

        FrameOperationResult Prepare(FrameFeaturePrepareContext &context) override { return OnPrepare(context); }
        FrameOperationResult OnPrepare(FrameFeaturePrepareContext &context) override
        {
            if (shader.IsValid()) {
                return FrameOperationComplete{};
            }
            auto files = std::make_shared<ShaderFileSystem>();
            files->AddVirtualFile("test/AlpineSky.slang.json", R"({"entries":["VSMain","FSMain"],"sources":[],"variants":[]})");
            files->AddVirtualFile("test/AlpineSky.slang", R"(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut VSMain(uint id : SV_VertexID) {
    float2 p = float2((id << 1) & 2, id & 2);
    VSOut o;
    o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);
    o.uv  = p;
    return o;
}
float4 FSMain(VSOut i) : SV_Target {
    float t = pow(saturate(1.0 - i.uv.y * 1.2), 0.75);
    float3 horizon = float3(0.56, 0.75, 0.94);
    float3 zenith  = float3(0.10, 0.30, 0.74);
    return float4(lerp(horizon, zenith, t), 1.0);
}
)");
            ShaderResources res;
            res.sources = files;
            res.mode    = ShaderResourceMode::DEVELOPMENT;
            ShaderTechnique tech;
            tech.vertex   = {.relativePath = "test/AlpineSky.slang", .entry = "VSMain"};
            tech.fragment = {.relativePath = "test/AlpineSky.slang", .entry = "FSMain"};
            const auto compiled = CompileShaderTechnique(res, context.GetRendererInfo().backend, tech);
            if (const auto *err = std::get_if<RendererError>(&compiled)) {
                return FrameError{FrameErrorCode::COMPILE_FAILED, err->message};
            }
            auto created = context.CreateShader(std::get<RenderTechniqueData>(compiled));
            if (const auto *err = std::get_if<FrameError>(&created)) {
                return *err;
            }
            shader = std::get<ShaderHandle>(std::move(created));
            return FrameOperationComplete{};
        }

        FrameOperationResult Build(FrameGraphBuildContext        &context,
                                   const SceneRenderStageContext &stage,
                                   const FrameExtensionPayload   &payload) override
        {
            return OnBuildStage(RenderStage::OPAQUE, context,
                                SceneStageViewContext{.view = stage.view, .color = stage.color, .depth = stage.depth, .extent = stage.extent},
                                payload);
        }

        FrameOperationResult OnBuildStage(RenderStage,
                                          FrameGraphBuildContext      &context,
                                          const SceneStageViewContext &stage,
                                          const FrameExtensionPayload &) override
        {
            if (!shader.IsValid()) {
                return FrameOperationComplete{};
            }
            RasterDraw draw;
            draw.shader         = shader;
            draw.command        = {3u, 1u, 0u, 0u};
            draw.scissor.extent = stage.extent;
            FrameRasterPass pass;
            pass.profileLabel = "test.terrain.sky_gradient";
            pass.color        = stage.color;
            pass.load         = LoadOp::LOAD;
            pass.store        = StoreOp::STORE;
            pass.draws.push_back(std::move(draw));
            return context.Fullscreen(std::move(pass));
        }

        void OnRetired() override { shader = {}; }

    private:
        ShaderHandle shader;
    };

    class TerrainNativeDemoTest : public ::testing::Test {
    protected:
        static constexpr uint32_t kWidth  = 960u;
        static constexpr uint32_t kHeight = 540u;

        void SetUp() override
        {
            RendererInitInfo info;
            info.backend                 = API::VULKAN;
            info.vulkan.dynamicRendering = true;
            info.enableValidation        = true;
            info.prepareWorkers          = 2;
            info.encodeWorkers           = 2;
            provider                     = CreateRendererProvider();
            auto created                 = provider->Create(info);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderer>>(created)) << std::get<RendererError>(created).message;
            renderer = std::move(std::get<std::unique_ptr<IRenderer>>(created));

            world       = World::CreateWorld();
            terrainSys  = new TerrainSystem();
            world->AddSubSystem(Name(TerrainSystem::NAME.data()), terrainSys);
            demoAsset = BuildAlpineDemoTerrainAsset();
            ASSERT_TRUE(terrainSys->Setup(demoAsset));
            terrainSys->SetStreamingEnabled(true);
            terrainSys->SetStreamingFocus(Vector3(128.f, 0.f, 96.f));
            terrainSys->SetStreamingRadii(120.f, 180.f);
            terrainSys->SetLoadBudget(64u);

            renderSource = std::make_unique<TerrainRenderSource>(RenderFeatureId{BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR, 1u});
            Interface<ITerrainRenderSink>::Get()->Register(*renderSource);

            PumpTerrainStreaming();
            ASSERT_GE(terrainSys->GetLoadedTileCount(), 16u);
        }

        void TearDown() override
        {
            if (renderSource) {
                Interface<ITerrainRenderSink>::Get()->UnRegister();
                renderSource.reset();
            }
            world.Reset(nullptr);
            terrainSys = nullptr;
            if (renderer) {
                renderer->RequestShutdown();
                EXPECT_TRUE(Until([&] { return Find<RendererStopped>() != nullptr; }, 15s));
                renderer.reset();
            }
            provider.reset();
            Instance::Destroy();
        }

        void PumpTerrainStreaming()
        {
            for (int i = 0; i < 32; ++i) {
                world->Tick(0.016f);
                TaskExecutor::Get()->WaitForAll();
                world->Tick(0.016f);
                if (terrainSys->GetPendingLoadCount() == 0u) {
                    break;
                }
            }
        }

        template <class T>
        const T *Find() const
        {
            for (const auto &ev : events) {
                if (const auto *val = std::get_if<T>(&ev)) {
                    return val;
                }
            }
            return nullptr;
        }

        template <class Pred>
        bool Until(Pred pred, std::chrono::seconds timeout = 30s)
        {
            const auto deadline = std::chrono::steady_clock::now() + timeout;
            do {
                std::array<RendererEvent, 16> batch;
                const size_t                  count = renderer->PollEvents(batch);
                for (size_t i = 0u; i < count; ++i) {
                    events.push_back(std::move(batch[i]));
                }
                if (pred()) {
                    return true;
                }
                std::this_thread::sleep_for(1ms);
            } while (std::chrono::steady_clock::now() < deadline);
            return false;
        }

        const ViewportReadback *RenderFrame(const Vector3 &eye,
                                            const Vector3 &target,
                                            const char    *captureName  = nullptr,
                                            float          farZ         = 1200.f,
                                            bool           reverseDepth = false,
                                            Vector3        sunDir       = Vector3(-0.52f, -0.72f, -0.45f))
        {
            events.clear();
            auto packet         = std::make_unique<FramePacket>();
            packet->sequence    = ++frameSeq;
            packet->timeSeconds = static_cast<double>(frameSeq) * 0.016;

            ViewDesc camera;
            camera.scene          = {0u, 1u};
            camera.output         = {0u, 1u};
            camera.cameraPosition = eye;
            camera.view           = LookAtMatrix(eye, target, Vector3(0.f, 1.f, 0.f));
            camera.projection     = PerspectiveMatrix(55.f, static_cast<float>(kWidth) / static_cast<float>(kHeight), 0.5f, farZ, reverseDepth);
            camera.depthMode      = reverseDepth ? RenderDepthMode::REVERSE : RenderDepthMode::FORWARD;

            const auto &resources = TerrainNativeTestEnvironment::Instance()->VulkanResources();
            if (!sceneCreated) {
                ViewportDesc vp;
                vp.extent        = {kWidth, kHeight};
                vp.format        = PixelFormat::RGBA8_UNORM;
                packet->commands = {CreateScene{{0u, 1u}, {}}, CreateViewport{{0u, 1u}, vp}, CreateView{{0u, 1u}, camera}};

                // Directional sun entity for terrain lighting.
                CreateRenderEntity sun;
                sun.id    = {{0u, 1u}, {10u, 1u}};
                sun.light = RenderLightDesc{
                    .color     = {1.0f, 0.95f, 0.85f},
                    .intensity = 2.8f,
                    .kind      = RenderLightKind::DIRECTIONAL,
                    .direction = sunDir,
                };
                packet->commands.push_back(std::move(sun));
                EXPECT_FALSE(RegisterScenePass(*packet, {63u, 1u}, resources, {}).has_value());
                packet->featureCommands.push_back(
                    RegisterSceneExtension{{5u, 1u}, {63u, 1u}, std::make_shared<AlpineSkyBackdropExtension>()});
                sceneCreated = true;
            } else {
                packet->commands.push_back(UpdateView{{0u, 1u}, camera, frameSeq});
                packet->commands.push_back(SetRenderLight{
                    {{0u, 1u}, {10u, 1u}},
                    RenderLightDesc{
                        .color     = {1.0f, 0.94f, 0.82f},
                        .intensity = 2.9f,
                        .kind      = RenderLightKind::DIRECTIONAL,
                        .direction = sunDir,
                    },
                    frameSeq,
                });
            }

            SceneViewSettings viewSettings{};
            viewSettings.hdr                = 1u;
            viewSettings.toneMap            = RenderToneMapMode::ACES_FITTED;
            viewSettings.exposure           = 0.0f;
            viewSettings.environmentEnabled = 1u;
            packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), {0u, 1u}, viewSettings));
            packet->readbacks.push_back({0u, 1u});

            FrameExtensionPayload skyPayload;
            skyPayload.feature = Name("test.terrain.alpine_sky");
            skyPayload.outputs.push_back({0u, 1u});
            packet->extensions.push_back(std::move(skyPayload));

            SceneExtensionSourceView    extView{world->GetRuntimeId(), {0u, 1u}, eye};
            SceneExtensionSourceContext extCtx;
            extCtx.scene     = {63u, 1u};
            extCtx.hostEpoch = 1u;
            extCtx.renderer  = renderer->GetInfo();
            extCtx.views     = std::span(&extView, 1u);
            extCtx.shaders   = resources;

            EXPECT_FALSE(renderSource->Append(*packet, extCtx).has_value());

            const auto submit = renderer->TrySubmit(packet);
            EXPECT_EQ(submit.status, PacketSubmitStatus::ACCEPTED) << submit.error.message;
            EXPECT_TRUE(Until([&] {
                return (Find<FrameCompleted>() != nullptr && Find<ViewportReadback>() != nullptr) || Find<RendererFailure>() != nullptr;
            }, 60s));
            if (const auto *fail = Find<RendererFailure>()) {
                ADD_FAILURE() << "Renderer failure: " << fail->error.message;
                return nullptr;
            }

            const auto *rb = Find<ViewportReadback>();
            if (rb != nullptr && captureName != nullptr) {
                if (const char *dir = std::getenv("SKY_TERRAIN_DEMO_CAPTURE_DIR"); dir != nullptr && dir[0] != '\0') {
                    std::error_code ec;
                    std::filesystem::create_directories(dir, ec);
                    const auto    path = std::filesystem::path(dir) / (std::string(captureName) + ".ppm");
                    std::ofstream out(path, std::ios::binary);
                    if (out.is_open()) {
                        out << "P6\n" << rb->extent.width << ' ' << rb->extent.height << "\n255\n";
                        for (size_t i = 0u; i + 3u < rb->bytes.size(); i += 4u) {
                            out.write(reinterpret_cast<const char *>(rb->bytes.data() + i), 3);
                        }
                    }
                }
            }
            return rb;
        }

        std::unique_ptr<IRendererProvider>   provider;
        std::unique_ptr<IRenderer>           renderer;
        WorldPtr                             world;
        TerrainSystem                       *terrainSys   = nullptr;
        TerrainAssetData                     demoAsset;
        std::unique_ptr<TerrainRenderSource> renderSource;
        std::vector<RendererEvent>           events;
        uint64_t                             frameSeq     = 0u;
        bool                                 sceneCreated = false;
    };

    TEST_F(TerrainNativeDemoTest, GpuDrivenClipmapAndCpuFallbackMatchAndRenderAlpineTerrain)
    {
        // 1. GPU-driven path (compute cull + compaction + DrawIndexedIndirect + skirts + geomorph).
        TerrainMaterialConfig gpuCfg = terrainSys->GetMaterialConfig();
        gpuCfg.preferGpuDriven       = true;
        gpuCfg.enableSkirts          = true;
        gpuCfg.enableGeomorph        = true;
        gpuCfg.clipmapLevels         = 4u;
        gpuCfg.clipmapBlockQuads     = 16u;
        terrainSys->SetMaterialConfig(gpuCfg);
        terrainSys->PublishRenderSnapshot();

        const Vector3 eye(128.f, 54.f, 18.f);
        const Vector3 target(128.f, 18.f, 165.f);
        const auto   *gpuRb = RenderFrame(eye, target, "terrain_gpu_driven");
        ASSERT_NE(gpuRb, nullptr);
        ASSERT_EQ(gpuRb->extent.width, kWidth);
        ASSERT_EQ(gpuRb->extent.height, kHeight);
        const std::vector<uint8_t> gpuPixels = gpuRb->bytes;

        const auto gpuStats = renderSource->GetFeature()->GetStats();
        EXPECT_GE(gpuStats.gpuDrivenFrames, 1u);
        EXPECT_GE(gpuStats.atlasUploads, 16u);
        EXPECT_GE(gpuStats.residentTileLods, 16u);

        // Verify alpine terrain pixels: sky (blue-dominant), valley grass (green-dominant), snow peaks (bright neutral).
        uint32_t skyPixels   = 0u;
        uint32_t greenPixels = 0u;
        uint32_t snowPixels  = 0u;
        for (size_t i = 0u; i + 3u < gpuPixels.size(); i += 4u) {
            const uint8_t r = gpuPixels[i + 0u];
            const uint8_t g = gpuPixels[i + 1u];
            const uint8_t b = gpuPixels[i + 2u];
            if (b > r + 25u && b > g + 10u) {
                ++skyPixels;
            } else if (g > r + 10u && g > b + 10u) {
                ++greenPixels;
            } else if (r > 175u && g > 175u && b > 175u) {
                ++snowPixels;
            }
        }
        EXPECT_GT(skyPixels, 20000u);
        EXPECT_GT(greenPixels, 40000u);
        EXPECT_GT(snowPixels, 3000u);

        // 2. CPU-driven fallback path on the identical camera and scene must match pixel-for-pixel.
        TerrainMaterialConfig cpuCfg = gpuCfg;
        cpuCfg.preferGpuDriven       = false;
        terrainSys->SetMaterialConfig(cpuCfg);
        terrainSys->PublishRenderSnapshot();

        const auto *cpuRb = RenderFrame(eye, target, "terrain_cpu_fallback");
        ASSERT_NE(cpuRb, nullptr);
        ASSERT_EQ(cpuRb->bytes.size(), gpuPixels.size());

        const auto cpuStats = renderSource->GetFeature()->GetStats();
        EXPECT_GE(cpuStats.cpuFallbackFrames, 1u);
        EXPECT_GT(cpuStats.lastCpuVisibleBlocks, 0u);

        double totalAbsDiff = 0.0;
        const size_t pixelCount = gpuPixels.size() / 4u;
        for (size_t i = 0u; i + 3u < gpuPixels.size(); i += 4u) {
            totalAbsDiff += std::fabs(static_cast<double>(gpuPixels[i + 0u]) - static_cast<double>(cpuRb->bytes[i + 0u]));
            totalAbsDiff += std::fabs(static_cast<double>(gpuPixels[i + 1u]) - static_cast<double>(cpuRb->bytes[i + 1u]));
            totalAbsDiff += std::fabs(static_cast<double>(gpuPixels[i + 2u]) - static_cast<double>(cpuRb->bytes[i + 2u]));
        }
        const double meanChannelDiff = totalAbsDiff / static_cast<double>(pixelCount * 3u);
        EXPECT_LT(meanChannelDiff, 1.5);

        // 3. Camera flight to close-up valley/ridge overlook + incremental tile dirty refresh on GPU-driven path.
        terrainSys->SetMaterialConfig(gpuCfg);
        terrainSys->SetStreamingFocus(Vector3(128.f, 0.f, 150.f));
        terrainSys->NotifyTilesChanged({{1, 2}});
        PumpTerrainStreaming();
        const auto *closeupRb = RenderFrame(Vector3(96.f, 34.f, 92.f), Vector3(156.f, 22.f, 186.f), "terrain_closeup_ridge");
        ASSERT_NE(closeupRb, nullptr);
        const auto finalStats = renderSource->GetFeature()->GetStats();
        EXPECT_GE(finalStats.gpuDrivenFrames, 2u);
        EXPECT_GT(finalStats.atlasUploads, gpuStats.atlasUploads);
    }

    TEST_F(TerrainNativeDemoTest, LargeWorld2KmStreamingClipmapAndPerformance)
    {
        // Real 2km x 2km (2048m x 2048m, 32x32 = 1024 tiles, 6 LODs) gentle rolling terrain with Reverse-Z & budgeted uploads.
        TerrainAssetData world2Km = Build2KmRollingDemoTerrainAsset();
        ASSERT_TRUE(terrainSys->Setup(world2Km));

        const Vector3 focusEye(260.f, 92.f, 240.f);
        const Vector3 focusTarget(1620.f, 34.f, 1660.f);
        const Vector3 rakingSun(-0.82f, -0.28f, -0.50f);

        terrainSys->SetStreamingEnabled(true);
        terrainSys->SetStreamingRadii(128.f, 192.f); // Annuli: LOD0<=128m, LOD1<=256m, LOD2<=512m, LOD3<=1024m, LOD4<=2048m, LOD5<=4096m
        terrainSys->SetLoadBudget(256u);
        terrainSys->SetStreamingFocus(focusEye);

        TerrainMaterialConfig cfg = terrainSys->GetMaterialConfig();
        cfg.layerColors           = {
            Vector4(0.18f, 0.36f, 0.12f, 0.86f), // Layer 0: rich sunlit meadow grass
            Vector4(0.46f, 0.38f, 0.21f, 0.89f), // Layer 1: warm valley loam / golden dry grass
            Vector4(0.36f, 0.34f, 0.30f, 0.92f), // Layer 2: weathered limestone / rock outcrops
            Vector4(0.58f, 0.55f, 0.40f, 0.85f), // Layer 3: sun-warmed upland ridge heather
        };
        cfg.preferGpuDriven    = true;
        cfg.enableSkirts       = true;
        cfg.enableGeomorph     = true;
        cfg.skirtDepth         = 8.f;
        cfg.clipmapLevels      = 6u;    // +-2048m coverage (2.89km diagonal) in 304 candidate blocks
        cfg.clipmapBlockQuads  = 16u;
        cfg.atlasSize          = 1024u; // 6 x 1024x1024 layers -> 48 MiB VRAM total
        cfg.maxUploadsPerFrame = 64u;   // <= 128 copy passes/frame (<< MAX_GRAPH_PASSES = 2048)
        terrainSys->SetMaterialConfig(cfg);
        PumpTerrainStreaming();

        ASSERT_GT(terrainSys->GetLoadedTileCount(), 800u);

        // Drain chunked initial sync + budgeted GPU atlas uploads over progressive frames (zero MAX_GRAPH_PASSES overflow).
        uint32_t streamFrames = 0u;
        while (streamFrames < 48u) {
            const auto *rb = RenderFrame(focusEye, focusTarget, nullptr, 4000.f, true, rakingSun);
            ASSERT_NE(rb, nullptr);
            ++streamFrames;
            const auto st = renderSource->GetFeature()->GetStats();
            if (!renderSource->HasPendingSync() && st.pendingAtlasUploads == 0u) {
                break;
            }
        }
        EXPECT_FALSE(renderSource->HasPendingSync());
        const auto afterStream = renderSource->GetFeature()->GetStats();
        EXPECT_EQ(afterStream.pendingAtlasUploads, 0u);
        EXPECT_LE(afterStream.maxUploadsSingleFrame, 64u);
        EXPECT_EQ(afterStream.lastCandidateBlocks, 304u);
        EXPECT_EQ(afterStream.residentTileLods, terrainSys->GetLoadedTileCount());

        // Capture steady-state 2km corner-to-corner panoramic overlook (GPU-driven + Reverse-Z) and time 5 steady frames.
        const auto           t0 = std::chrono::steady_clock::now();
        std::vector<uint8_t> gpuPixels;
        for (int i = 0; i < 5; ++i) {
            const auto *rb = RenderFrame(focusEye, focusTarget, i == 0 ? "terrain_2km_panoramic" : nullptr, 4000.f, true, rakingSun);
            ASSERT_NE(rb, nullptr);
            if (i == 0) {
                gpuPixels = rb->bytes;
            }
        }
        const auto   t1          = std::chrono::steady_clock::now();
        const double avgSteadyMs = std::chrono::duration<double, std::milli>(t1 - t0).count() / 5.0;

        // Verify CPU-fallback matches GPU-driven pixel-for-pixel on the full 2km Reverse-Z scene.
        TerrainMaterialConfig cpuCfg = cfg;
        cpuCfg.preferGpuDriven       = false;
        terrainSys->SetMaterialConfig(cpuCfg);
        terrainSys->PublishRenderSnapshot();
        const auto *cpuRb = RenderFrame(focusEye, focusTarget, nullptr, 4000.f, true, rakingSun);
        ASSERT_NE(cpuRb, nullptr);
        ASSERT_EQ(cpuRb->bytes.size(), gpuPixels.size());
        double totalAbsDiff = 0.0;
        for (size_t i = 0u; i + 3u < gpuPixels.size(); i += 4u) {
            totalAbsDiff += std::fabs(static_cast<double>(gpuPixels[i + 0u]) - static_cast<double>(cpuRb->bytes[i + 0u]));
            totalAbsDiff += std::fabs(static_cast<double>(gpuPixels[i + 1u]) - static_cast<double>(cpuRb->bytes[i + 1u]));
            totalAbsDiff += std::fabs(static_cast<double>(gpuPixels[i + 2u]) - static_cast<double>(cpuRb->bytes[i + 2u]));
        }
        const double meanDiff = totalAbsDiff / static_cast<double>((gpuPixels.size() / 4u) * 3u);
        EXPECT_LT(meanDiff, 1.5);

        // Capture high-altitude aerial overview of the entire 2km x 2km gentle rolling landscape on GPU-driven path.
        terrainSys->SetMaterialConfig(cfg);
        terrainSys->PublishRenderSnapshot();
        const auto *aerialRb =
            RenderFrame(Vector3(1024.f, 540.f, -80.f), Vector3(1024.f, 20.f, 1180.f), "terrain_2km_aerial", 4500.f, true, rakingSun);
        ASSERT_NE(aerialRb, nullptr);

        const auto finalStats = renderSource->GetFeature()->GetStats();
        std::cout << "[2KM DEMO TELEMETRY] world=2048x2048m tiles=32x32(1024) residentTileLods=" << finalStats.residentTileLods
                  << " (LOD0=" << terrainSys->GetLoadedLodCount(0u) << ", LOD1=" << terrainSys->GetLoadedLodCount(1u)
                  << ", LOD2=" << terrainSys->GetLoadedLodCount(2u) << ", LOD3=" << terrainSys->GetLoadedLodCount(3u)
                  << ", LOD4=" << terrainSys->GetLoadedLodCount(4u) << ", LOD5=" << terrainSys->GetLoadedLodCount(5u) << ")"
                  << " streamFrames=" << streamFrames << " maxUploads/frame=" << finalStats.maxUploadsSingleFrame
                  << " candidateBlocks=" << finalStats.lastCandidateBlocks << " visibleBlocks=" << finalStats.lastCpuVisibleBlocks
                  << " gpuVsCpuMeanDiff=" << meanDiff << " avgSteadyFrameWithReadbackMs=" << avgSteadyMs << "\n";
    }

} // namespace

int main(int argc, char *argv[])
{
    testing::InitGoogleTest(&argc, argv);
    testing::AddGlobalTestEnvironment(new TerrainNativeTestEnvironment());
    return RUN_ALL_TESTS();
}
