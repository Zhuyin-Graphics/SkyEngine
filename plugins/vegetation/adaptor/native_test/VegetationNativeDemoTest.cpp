//
// Created on 2026/12/22.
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
#include <vegetation/VegetationRenderAdaptor.h>
#include <vegetation/VegetationSystem.h>
#include <vegetation/adaptor/VegetationRenderFeature.h>
#include <vegetation/terrain/TerrainSurfaceProvider.h>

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
using namespace sky::vegetation;
using namespace std::chrono_literals;

namespace {

    float EvalMeadowHeight(float wx, float wz) noexcept
    {
        // Gentle sunlit meadow valley (256m x 256m) ideal for showcasing grass tufts, wildflowers, shrubs, and distant billboards.
        const float cx = wx - 128.f;
        const float cz = wz - 128.f;
        const float valleyCurve = 18.f * std::sin(cz * 0.025f);
        const float distValley  = std::fabs(cx - valleyCurve);
        const float valleyMask  = std::clamp((distValley - 18.f) / 68.f, 0.f, 1.f);
        const float valleyShape = valleyMask * valleyMask * (3.f - 2.f * valleyMask);

        const float hill1  = (0.5f + 0.5f * std::sin(wx * 0.022f + wz * 0.017f)) * 12.f;
        const float hill2  = (0.5f + 0.5f * std::cos(wx * 0.041f - wz * 0.036f)) * 5.5f;
        const float undul  = std::sin(wx * 0.085f) * std::cos(wz * 0.092f) * 1.1f;
        return 2.f + (hill1 + hill2) * (0.20f + 0.80f * valleyShape) + undul;
    }

    TerrainAssetData BuildMeadowTerrainAsset()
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
                            const float  h   = EvalMeadowHeight(wx, wz);
                            const size_t idx = static_cast<size_t>(z) * vertSize + x;
                            std::memcpy(lp.height.data() + idx * sizeof(float), &h, sizeof(float));

                            if (lod == 0u) {
                                tileMin = std::min(tileMin, h);
                                tileMax = std::max(tileMax, h);
                            }

                            const float hL = EvalMeadowHeight(wx - 1.f, wz);
                            const float hR = EvalMeadowHeight(wx + 1.f, wz);
                            const float hD = EvalMeadowHeight(wx, wz - 1.f);
                            const float hU = EvalMeadowHeight(wx, wz + 1.f);
                            const float gx = (hR - hL) * 0.5f;
                            const float gz = (hU - hD) * 0.5f;
                            const float ny = 1.f / std::sqrt(gx * gx + gz * gz + 1.f);

                            const float wRock  = std::clamp((0.94f - ny) / 0.14f, 0.f, 1.f);
                            const float wDirt  = std::clamp((h - 12.f) / 10.f, 0.f, 1.f) * (1.f - wRock) * 0.45f;
                            const float wGrass = std::max(0.f, 1.f - wRock - wDirt);
                            const float inv    = 255.f / std::max(wGrass + wDirt + wRock, 1e-4f);

                            splat[idx * 4u + 0u] = static_cast<uint8_t>(std::clamp(wGrass * inv, 0.f, 255.f));
                            splat[idx * 4u + 1u] = static_cast<uint8_t>(std::clamp(wDirt * inv, 0.f, 255.f));
                            splat[idx * 4u + 2u] = static_cast<uint8_t>(std::clamp(wRock * inv, 0.f, 255.f));
                            splat[idx * 4u + 3u] = 0u;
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

    // Minimal test-only upstream sky backdrop (order 5 < terrain 20 < vegetation 25).
    class MeadowSkyExtension final : public ISceneRenderExtension, public IRenderStageContributor {
    public:
        IRenderStageContributor     *AsStageContributor() noexcept override { return this; }
        Name                         GetName() const override { return Name("test.vegetation.sky"); }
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
            files->AddVirtualFile("test/MeadowSky.slang.json", R"({"entries":["VSMain","FSMain"],"sources":[],"variants":[]})");
            files->AddVirtualFile("test/MeadowSky.slang", R"(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut VSMain(uint id : SV_VertexID) {
    float2 p = float2((id << 1) & 2, id & 2);
    VSOut o;
    o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);
    o.uv  = p;
    return o;
}
float4 FSMain(VSOut i) : SV_Target {
    float t = pow(saturate(1.0 - i.uv.y * 1.15), 0.72);
    float3 horizon = float3(0.62, 0.79, 0.96);
    float3 zenith  = float3(0.11, 0.32, 0.76);
    return float4(lerp(horizon, zenith, t), 1.0);
}
)");
            ShaderResources res;
            res.sources = files;
            res.mode    = ShaderResourceMode::DEVELOPMENT;
            ShaderTechnique tech;
            tech.vertex         = {.relativePath = "test/MeadowSky.slang", .entry = "VSMain"};
            tech.fragment       = {.relativePath = "test/MeadowSky.slang", .entry = "FSMain"};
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
            pass.profileLabel = "test.vegetation.sky";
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

    class VegetationNativeTestEnvironment final : public ::testing::Environment {
    public:
        static VegetationNativeTestEnvironment *Instance() { return active; }

        void SetUp() override
        {
            active   = this;
            previous = ShaderCompilerFactory::Get().GetCompiler();
            ShaderCompilerFactory::Get().Register(&compiler);
            platformInitialized = Platform::Get()->GetImpl() == nullptr && Platform::Get()->Init({});
            ConfigureShaderCacheHost({}, Platform::Get()->GetImpl() ? Platform::Get()->GetCachePath() : std::string{});
            NativeFileSystem bundle{FilePath(VEGETATION_TEST_BUNDLE)};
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
        static VegetationNativeTestEnvironment *active;
        ShaderCompilerSlang                     compiler;
        IShaderCompiler                        *previous            = nullptr;
        bool                                    platformInitialized = false;
        ShaderResources                         vulkanResources;
    };

    VegetationNativeTestEnvironment *VegetationNativeTestEnvironment::active = nullptr;

    class VegetationNativeDemoTest : public ::testing::Test {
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

            terrainSource = std::make_unique<TerrainRenderSource>(RenderFeatureId{BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR, 1u});
            Interface<ITerrainRenderSink>::Get()->Register(*terrainSource);

            vegSource = std::make_shared<VegetationRenderSource>(RenderFeatureId{BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR + 1u, 1u});
            VegetationRenderFactory::Get()->Register(std::make_shared<AuroraSceneVegetationRenderFactory>(vegSource));

            world      = World::CreateWorld();
            terrainSys = new TerrainSystem();
            world->AddSubSystem(Name(TerrainSystem::NAME.data()), terrainSys);
            ASSERT_NE(terrainSys, nullptr);
            meadowAsset = BuildMeadowTerrainAsset();
            ASSERT_TRUE(terrainSys->Setup(meadowAsset));

            TerrainMaterialConfig tCfg = terrainSys->GetMaterialConfig();
            tCfg.layerColors           = {
                Vector4(0.14f, 0.28f, 0.09f, 0.88f),
                Vector4(0.38f, 0.31f, 0.18f, 0.90f),
                Vector4(0.36f, 0.34f, 0.31f, 0.92f),
                Vector4(0.55f, 0.52f, 0.42f, 0.85f),
            };
            tCfg.clipmapLevels = 4u;
            terrainSys->SetMaterialConfig(tCfg);
            terrainSys->SetStreamingEnabled(true);
            terrainSys->SetStreamingRadii(260.f, 340.f);
            terrainSys->SetLoadBudget(64u);
            terrainSys->SetStreamingFocus(Vector3(128.f, 4.f, 128.f));
            PumpStreaming();

            surfaceProvider = std::make_unique<TerrainSurfaceProvider>(terrainSys);
            vegSys          = new VegetationSystem();
            world->AddSubSystem(Name(VegetationSystem::NAME.data()), vegSys);
            ASSERT_NE(vegSys, nullptr);
            vegSys->SetSurfaceProvider(surfaceProvider.get());

            VegetationBiome meadowBiome;
            meadowBiome.id          = 1u;
            meadowBiome.minSlopeDeg = 0.f;
            meadowBiome.maxSlopeDeg = 32.f;
            meadowBiome.density     = 1.f;
            meadowBiome.species     = {
                VegetationSpecies{Uuid::Create(), 5.5f, 0.85f, 1.35f, 360.f, 1.0f},  // 0: lush grass tufts
                VegetationSpecies{Uuid::Create(), 1.8f, 0.85f, 1.25f, 360.f, 1.15f}, // 1: golden wildflowers
                VegetationSpecies{Uuid::Create(), 0.7f, 0.80f, 1.25f, 360.f, 0.55f}, // 2: woodland shrubs
                VegetationSpecies{Uuid::Create(), 0.25f, 0.85f, 1.20f, 360.f, 0.35f}, // 3: highland bushes
            };
            VegetationPalette palette;
            palette.biomes.push_back(meadowBiome);
            vegSys->SetPalette(palette);

            VegetationPlacementConfig place;
            place.seed                 = 2026u;
            place.pointsPerSquareMeter = 0.55f; // ~2250 tufts per 64m cell -> ~35,000 lush tufts across the meadow!
            vegSys->SetPlacementConfig(place);

            vegSys->SetStreamingEnabled(true);
            vegSys->SetStreamingRadii(220.f, 280.f);
            vegSys->SetLoadBudget(32u);
            vegSys->SetStreamingFocus(Vector3(128.f, 4.f, 128.f));
            PumpStreaming();
        }

        void TearDown() override
        {
            if (vegSys != nullptr) {
                vegSys->SetSurfaceProvider(nullptr);
            }
            surfaceProvider.reset();
            world.Reset(nullptr);
            vegSys     = nullptr;
            terrainSys = nullptr;

            VegetationRenderFactory::Get()->UnRegister();
            if (vegSource) {
                vegSource->RequestRetire();
                vegSource.reset();
            }
            Interface<ITerrainRenderSink>::Get()->UnRegister();
            if (terrainSource) {
                terrainSource->RequestRetire();
                terrainSource.reset();
            }
            if (renderer) {
                renderer->RequestShutdown();
                EXPECT_TRUE(Until([&] { return Find<RendererStopped>() != nullptr; }, 15s));
                renderer.reset();
            }
            provider.reset();
            Instance::Destroy();
        }

        void PumpStreaming()
        {
            for (int i = 0; i < 32; ++i) {
                world->Tick(0.016f);
                TaskExecutor::Get()->WaitForAll();
                world->Tick(0.016f);
                const bool tDone = terrainSys == nullptr || terrainSys->GetPendingLoadCount() == 0u;
                const bool vDone = vegSys == nullptr || vegSys->GetPendingCellCount() == 0u;
                if (tDone && vDone) {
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
                                            double         timeSeconds,
                                            const char    *captureName = nullptr)
        {
            vegSys->SyncRenderState();
            events.clear();
            auto packet         = std::make_unique<FramePacket>();
            packet->sequence    = ++frameSeq;
            packet->timeSeconds = timeSeconds;

            ViewDesc camera;
            camera.scene          = {0u, 1u};
            camera.output         = {0u, 1u};
            camera.cameraPosition = eye;
            camera.view           = LookAtMatrix(eye, target, Vector3(0.f, 1.f, 0.f));
            camera.projection     = PerspectiveMatrix(55.f, static_cast<float>(kWidth) / static_cast<float>(kHeight), 0.4f, 800.f, true);
            camera.depthMode      = RenderDepthMode::REVERSE;

            const auto &resources = VegetationNativeTestEnvironment::Instance()->VulkanResources();
            if (!sceneCreated) {
                ViewportDesc vp;
                vp.extent        = {kWidth, kHeight};
                vp.format        = PixelFormat::RGBA8_UNORM;
                packet->commands = {CreateScene{{0u, 1u}, {}}, CreateViewport{{0u, 1u}, vp}, CreateView{{0u, 1u}, camera}};

                // Warm low-angle golden sunlight to showcase foliage translucency and meadow depth.
                CreateRenderEntity sun;
                sun.id    = {{0u, 1u}, {10u, 1u}};
                sun.light = RenderLightDesc{
                    .color     = {1.0f, 0.93f, 0.78f},
                    .intensity = 2.9f,
                    .kind      = RenderLightKind::DIRECTIONAL,
                    .direction = {-0.62f, -0.34f, -0.70f},
                };
                packet->commands.push_back(std::move(sun));
                EXPECT_FALSE(RegisterScenePass(*packet, {63u, 1u}, resources, {}).has_value());
                packet->featureCommands.push_back(
                    RegisterSceneExtension{{5u, 1u}, {63u, 1u}, std::make_shared<MeadowSkyExtension>()});
                sceneCreated = true;
            } else {
                packet->commands.push_back(UpdateView{{0u, 1u}, camera, frameSeq});
            }

            SceneViewSettings viewSettings{};
            viewSettings.hdr                = 1u;
            viewSettings.toneMap            = RenderToneMapMode::ACES_FITTED;
            viewSettings.exposure           = 0.0f;
            viewSettings.environmentEnabled = 1u;
            packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), {0u, 1u}, viewSettings));
            packet->readbacks.push_back({0u, 1u});

            FrameExtensionPayload skyPayload;
            skyPayload.feature = Name("test.vegetation.sky");
            skyPayload.outputs.push_back({0u, 1u});
            packet->extensions.push_back(std::move(skyPayload));

            SceneExtensionSourceView    extView{world->GetRuntimeId(), {0u, 1u}, eye};
            SceneExtensionSourceContext extCtx;
            extCtx.scene     = {63u, 1u};
            extCtx.hostEpoch = 1u;
            extCtx.renderer  = renderer->GetInfo();
            extCtx.views     = std::span(&extView, 1u);
            extCtx.shaders   = resources;

            EXPECT_FALSE(terrainSource->Append(*packet, extCtx).has_value());
            EXPECT_FALSE(vegSource->Append(*packet, extCtx).has_value());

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
                if (const char *dir = std::getenv("SKY_VEGETATION_DEMO_CAPTURE_DIR"); dir != nullptr && dir[0] != '\0') {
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

        static double MeanChannelDiff(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b)
        {
            if (a.size() != b.size() || a.empty()) {
                return 255.0;
            }
            double sum = 0.0;
            for (size_t i = 0u; i + 3u < a.size(); i += 4u) {
                sum += std::fabs(static_cast<double>(a[i + 0u]) - static_cast<double>(b[i + 0u]));
                sum += std::fabs(static_cast<double>(a[i + 1u]) - static_cast<double>(b[i + 1u]));
                sum += std::fabs(static_cast<double>(a[i + 2u]) - static_cast<double>(b[i + 2u]));
            }
            return sum / static_cast<double>((a.size() / 4u) * 3u);
        }

        std::unique_ptr<IRendererProvider>      provider;
        std::unique_ptr<IRenderer>              renderer;
        WorldPtr                                world;
        TerrainSystem                          *terrainSys = nullptr;
        TerrainAssetData                        meadowAsset;
        std::unique_ptr<TerrainSurfaceProvider> surfaceProvider;
        VegetationSystem                       *vegSys = nullptr;
        std::unique_ptr<TerrainRenderSource>    terrainSource;
        std::shared_ptr<VegetationRenderSource> vegSource;
        std::vector<RendererEvent>              events;
        uint64_t                                frameSeq     = 0u;
        bool                                    sceneCreated = false;
    };

    TEST_F(VegetationNativeDemoTest, GpuDrivenAndCpuFallbackParityWithWindInteractionAndTiers)
    {
        ASSERT_GE(vegSys->GetLoadedCellCount(), 12u);

        VegetationRenderConfig gpuCfg = vegSys->GetRenderConfig();
        gpuCfg.preferGpuDriven        = true;
        gpuCfg.nearTierDistance       = 58.f;
        gpuCfg.farTierDistance        = 145.f;
        gpuCfg.maxDrawDistance        = 230.f;
        gpuCfg.fadeWidth              = 24.f;
        vegSys->SetRenderConfig(gpuCfg);

        VegetationWindConfig calmWind;
        calmWind.strength = 0.25f;
        vegSys->SetWindConfig(calmWind);
        vegSys->SetInteractors({});

        // Low scenic eye-level camera right in the wildflower meadow looking down the sunlit valley.
        const float   eyeH = EvalMeadowHeight(122.f, 76.f) + 4.2f;
        const Vector3 eye(122.f, eyeH, 76.f);
        const Vector3 target(130.f, EvalMeadowHeight(130.f, 150.f) + 2.2f, 150.f);

        // 1. GPU-driven path (compute cull + near/far tier split + DrawIndexedIndirect on Reverse-Z terrain).
        const auto *gpuRb = RenderFrame(eye, target, 1.0, "vegetation_gpu_driven");
        ASSERT_NE(gpuRb, nullptr);
        const std::vector<uint8_t> gpuPixels = gpuRb->bytes;

        const auto gpuStats = vegSource->GetFeature()->GetStats();
        EXPECT_GE(gpuStats.gpuDrivenFrames, 1u);
        EXPECT_GT(gpuStats.residentInstances, 5000u);
        EXPECT_GT(gpuStats.lastVisibleCells, 0u);
        EXPECT_GT(gpuStats.lastCandidateInstances, 0u);

        // 2. CPU-fallback path on identical camera, time, wind, and cells must match pixel-for-pixel.
        VegetationRenderConfig cpuCfg = gpuCfg;
        cpuCfg.preferGpuDriven        = false;
        vegSys->SetRenderConfig(cpuCfg);
        const auto *cpuRb = RenderFrame(eye, target, 1.0, "vegetation_cpu_fallback");
        ASSERT_NE(cpuRb, nullptr);
        const auto cpuStats = vegSource->GetFeature()->GetStats();
        EXPECT_GE(cpuStats.cpuFallbackFrames, 1u);
        EXPECT_GT(cpuStats.lastCpuNearInstances, 0u);
        EXPECT_GT(cpuStats.lastCpuFarInstances, 0u);

        const double parityDiff = MeanChannelDiff(gpuPixels, cpuRb->bytes);
        EXPECT_LT(parityDiff, 1.5);

        // 3. Strong wind gust + character interactor clearing a visible path in front of the camera.
        vegSys->SetRenderConfig(gpuCfg);
        VegetationWindConfig gustWind;
        gustWind.direction     = Vector3(0.95f, 0.f, 0.31f);
        gustWind.strength      = 1.65f;
        gustWind.gustFrequency = 2.4f;
        vegSys->SetWindConfig(gustWind);

        const Vector3 actorPos(123.5f, EvalMeadowHeight(123.5f, 89.f) + 0.8f, 89.f);
        vegSys->SetInteractors({VegetationInteractor{actorPos, 6.5f, 1.8f}});
        const auto *windIntRb = RenderFrame(eye, target, 2.75, "vegetation_wind_interaction");
        ASSERT_NE(windIntRb, nullptr);
        const double windInteractionDiff = MeanChannelDiff(gpuPixels, windIntRb->bytes);
        EXPECT_GT(windInteractionDiff, 1.0); // Wind + actor bend must visibly displace foliage!

        // 4. Sweeping hillside overlook demonstrating near 3D tufts blending into far billboard meadow patches + cell culling.
        vegSys->SetWindConfig(calmWind);
        vegSys->SetInteractors({});
        const Vector3 vistaEye(78.f, EvalMeadowHeight(78.f, 44.f) + 18.f, 44.f);
        const Vector3 vistaTarget(158.f, EvalMeadowHeight(158.f, 195.f) + 2.f, 195.f);
        const auto   *vistaRb = RenderFrame(vistaEye, vistaTarget, 1.5, "vegetation_tier_vista");
        ASSERT_NE(vistaRb, nullptr);

        const auto finalStats = vegSource->GetFeature()->GetStats();
        std::cout << "[VEGETATION DEMO TELEMETRY] residentCells=" << finalStats.residentCells
                  << " residentInstances=" << finalStats.residentInstances << " visibleCells=" << finalStats.lastVisibleCells
                  << " culledCells=" << finalStats.lastCulledCells << " cpuNear=" << cpuStats.lastCpuNearInstances
                  << " cpuFar=" << cpuStats.lastCpuFarInstances << " gpuVsCpuMeanDiff=" << parityDiff
                  << " windInteractionDiff=" << windInteractionDiff << "\n";
    }

} // namespace

int main(int argc, char *argv[])
{
    testing::InitGoogleTest(&argc, argv);
    testing::AddGlobalTestEnvironment(new VegetationNativeTestEnvironment());
    return RUN_ALL_TESTS();
}
