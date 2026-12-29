//
// Created on 2026/12/22.
//

#include <water/render/WaterRenderFeature.h>

#include "HostSceneFixture.h"
#include <algorithm>
#include <array>
#include <aurora/pipeline/SceneRenderFeature.h>
#include <aurora/renderer/RendererProvider.h>
#include <aurora/rhi/Instance.h>
#include <aurora/shader/ShaderCacheHost.h>
#include <aurora/shader/ShaderCacheService.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderTechnique.h>
#include <chrono>
#include <cmath>
#include <core/file/FileSystem.h>
#include <core/math/Transform.h>
#include <framework/platform/PlatformBase.h>
#include <functional>
#include <gtest/gtest.h>
#include <map>
#include <thread>
#include <vector>
#include <water/WaterSnapshot.h>
#include <water/body/OceanAnomaly.h>
#include <water/body/OceanWaterBody.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/wave/GerstnerWaveSimulator.h>

using namespace sky;
using namespace sky::aurora;
using namespace sky::water;
using namespace std::chrono_literals;

namespace {
    struct AnomalyShaderScope {
        ShaderCompilerSlang        compiler;
        IShaderCompiler           *previous            = nullptr;
        bool                       platformInitialized = false;
        std::map<API, ShaderResources> resources;

        bool Init()
        {
            previous = ShaderCompilerFactory::Get().GetCompiler();
            ShaderCompilerFactory::Get().Register(&compiler);
            platformInitialized = Platform::Get()->GetImpl() == nullptr && Platform::Get()->Init({});
            ConfigureShaderCacheHost({}, Platform::Get()->GetImpl() ? Platform::Get()->GetCachePath() : std::string{});
            NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
#if defined(_WIN32)
            constexpr std::array kApis = {API::VULKAN, API::DX12, API::METAL};
#else
            constexpr std::array kApis = {API::VULKAN, API::METAL};
#endif
            for (const API api : kApis) {
                auto loaded = LoadShaderResources(bundle, api, ShaderResourceMode::DEVELOPMENT);
                if (!std::holds_alternative<ShaderResources>(loaded)) {
                    ADD_FAILURE() << std::get<std::string>(loaded);
                    return false;
                }
                resources[api] = std::get<ShaderResources>(std::move(loaded));
            }
            return true;
        }

        const ShaderResources &Get(API api) const
        {
            const auto it = resources.find(api);
            return it != resources.end() ? it->second : resources.at(API::VULKAN);
        }

        ~AnomalyShaderScope()
        {
            resources.clear();
            ShaderCacheService::Get().ShutdownLocalCache();
            if (platformInitialized)
                Platform::Get()->Shutdown();
            ShaderCompilerFactory::Get().Register(previous);
        }
    };

    Vector3 NormVec(Vector3 v)
    {
        const float len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
        return len > 1e-6f ? Vector3{v.x / len, v.y / len, v.z / len} : Vector3{0.f, 0.f, 1.f};
    }

    Matrix4 LookAtMat(const Vector3 &eye, const Vector3 &target, const Vector3 &upHint)
    {
        const Vector3 f = NormVec(target - eye);
        const Vector3 r = NormVec(upHint.Cross(f));
        const Vector3 u = f.Cross(r);
        Matrix4       m = RenderIdentityMatrix();
        m.v[0] = r.x; m.v[1] = u.x; m.v[2] = f.x;
        m.v[4] = r.y; m.v[5] = u.y; m.v[6] = f.y;
        m.v[8] = r.z; m.v[9] = u.z; m.v[10] = f.z;
        m.v[12] = -r.Dot(eye); m.v[13] = -u.Dot(eye); m.v[14] = -f.Dot(eye);
        return m;
    }

    Matrix4 PerspMat(uint32_t width, uint32_t height, float nearZ, float farZ, float focal)
    {
        const float aspect = static_cast<float>(height) / static_cast<float>(width);
        return Matrix4{
            {focal * aspect, 0.f, 0.f, 0.f},
            {0.f, focal, 0.f, 0.f},
            {0.f, 0.f, farZ / (farZ - nearZ), 1.f},
            {0.f, 0.f, -nearZ * farZ / (farZ - nearZ), 0.f},
        };
    }

    struct AnomalyGpuHost {
        std::unique_ptr<IRendererProvider> provider;
        std::unique_ptr<IRenderer>         renderer;
        HostResourceSet                    retain;
        std::vector<RendererEvent>         events;

        bool Init()
        {
            RendererInitInfo initInfo;
#if defined(__APPLE__)
            initInfo.backend = API::METAL;
#else
            initInfo.backend                 = API::VULKAN;
            initInfo.vulkan.dynamicRendering = true;
#endif
            initInfo.enableValidation = false;
            initInfo.prepareWorkers   = 2;
            initInfo.encodeWorkers    = 2;
            provider                  = CreateRendererProvider();
            if (!provider) {
                ADD_FAILURE() << "CreateRendererProvider returned null";
                return false;
            }
            auto created = provider->Create(initInfo);
            if (const auto *err = std::get_if<RendererError>(&created)) {
                ADD_FAILURE() << err->message;
                provider.reset();
                Instance::Destroy();
                return false;
            }
            renderer = std::move(std::get<std::unique_ptr<IRenderer>>(created));
            return true;
        }

        bool PumpUntil(const std::function<bool()> &predicate)
        {
            const auto deadline = std::chrono::steady_clock::now() + 30s;
            while (std::chrono::steady_clock::now() < deadline) {
                std::array<RendererEvent, 16> batch;
                const size_t                  count = renderer->PollEvents(batch);
                for (size_t i = 0; i < count; ++i)
                    events.push_back(std::move(batch[i]));
                if (predicate())
                    return true;
                std::this_thread::sleep_for(1ms);
            }
            return false;
        }

        const ViewportReadback *FindReadback(ViewportId id) const
        {
            for (const auto &ev : events) {
                if (const auto *rb = std::get_if<ViewportReadback>(&ev); rb && rb->viewport == id)
                    return rb;
            }
            return nullptr;
        }

        const RendererFailure *FindFailure() const
        {
            for (const auto &ev : events) {
                if (const auto *err = std::get_if<RendererFailure>(&ev))
                    return err;
            }
            return nullptr;
        }

        void Shutdown()
        {
            if (!renderer)
                return;
            events.clear();
            renderer->RequestShutdown();
            EXPECT_TRUE(PumpUntil([&] {
                return std::any_of(events.begin(), events.end(), [](const auto &e) { return std::holds_alternative<RendererStopped>(e); });
            }));
            retain.Clear();
            renderer.reset();
            provider.reset();
            Instance::Destroy();
        }
    };

    OceanWhirlpoolFeature MakeNativeWhirlpool(const Vector2 &center = {0.f, 0.f})
    {
        OceanWhirlpoolFeature w;
        w.enabled         = true;
        w.mode            = WhirlpoolMode::POLAR_FUNNEL;
        w.centerXZ        = center;
        w.outerRadius     = 32.f;
        w.coreRadius      = 3.5f;
        w.seamRadiusRatio = 0.78f;
        w.tangentialSpeed = 8.f;
        w.inflowSpeed     = 2.f;
        w.drawdownDepth   = 6.f;
        w.spiralArms      = 4u;
        w.spiralTwist     = 2.5f;
        w.spiralWaveAmp   = 0.35f;
        w.foamIntensity   = 0.85f;
        w.throatMist      = 0.65f;
        w.seed            = 1u;
        return w;
    }

    OceanBreakingWaveFeature MakeNativeBreakingWave(const Vector2 &center = {0.f, 0.f}, const Vector2 &dir = {0.f, -1.f})
    {
        OceanBreakingWaveFeature b;
        b.enabled          = true;
        b.mode             = BreakingWaveMode::PLUNGING_RIBBON;
        b.centerXZ         = center;
        b.directionXZ      = dir;
        b.crestLength      = 36.f;
        b.wavelength       = 18.f;
        b.waveHeight       = 6.f;
        b.curlStrength     = 0.9f;
        b.barrelThickness  = 0.7f;
        b.phase            = 0.58f;
        b.cycleDuration    = 8.f;
        b.autoLoop         = false;
        b.foamIntensity    = 0.95f;
        b.sprayIntensity   = 0.8f;
        b.trailLength      = 24.f;
        b.emitImpactRipple = false;
        return b;
    }

    WaterRenderFrame BuildNativeOceanFrame(const std::vector<OceanWhirlpoolFeature>    &wps,
                                           const std::vector<OceanBreakingWaveFeature> &bws,
                                           WaterDebugView                               debugView,
                                           double                                       phaseSeconds = 1.5,
                                           bool                                         enableWaves  = false)
    {
        GerstnerWaveConfig gerstner;
        if (enableWaves) {
            gerstner.waveCount = 2u;
            gerstner.waves[0]  = {36.f, 0.72f, 0.42f, 0.35f, 1.05f, 0.4f};
            gerstner.waves[1]  = {15.f, 0.28f, 0.32f, -0.9f, 1.2f, 1.2f};
        } else {
            gerstner.waveCount = 0u;
        }

        OceanBodyParams params;
        params.seaLevel                            = 0.f;
        params.bedElevation                        = -20.f;
        params.fft.enabled                         = false;
        params.procedural.shoreline.enabled        = false;
        params.whirlpools                          = wps;
        params.breakingWaves                       = bws;

        WaterShadingSettings shading;
        shading.debugView = debugView;
        OceanWaterBody ocean(Uuid::Create(), params, std::make_unique<GerstnerWaveSimulator>(gerstner),
                             std::make_unique<InfiniteOceanGeometry>(InfiniteOceanMeshSettings{512.f, 4u, 16u, 2.0f, false}), shading);

        WaterSnapshot snapshot;
        snapshot.wavePhaseSeconds = phaseSeconds;
        snapshot.bodies           = {ocean.CaptureSurface()};

        WaterRenderFrame frame;
        EXPECT_FALSE(snapshot.BuildRenderFrame(nullptr, frame).has_value());
        frame.compositeShading.debugView = debugView;
        for (uint32_t i = 0; i < frame.drawCount; ++i)
            frame.draws[i].shading.debugView = debugView;
        return frame;
    }

    bool RenderShot(AnomalyGpuHost                      &host,
                    const ShaderResources               &resources,
                    std::shared_ptr<WaterRenderFeature>  feature,
                    uint64_t                             seq,
                    uint32_t                             width,
                    uint32_t                             height,
                    const Vector3                       &eye,
                    const Vector3                       &target,
                    const Vector3                       &upHint,
                    bool                                 hasSeabed,
                    const Vector4                       &seabedColor,
                    const WaterRenderFrame              &waterFrame,
                    bool                                 initScene,
                    std::vector<uint8_t>                &outBytes,
                    bool                                 addSunLight = false)
    {
        const auto info    = host.renderer->GetInfo();
        auto       encoded = EncodeWaterFrame(waterFrame, {0, 1});
        if (const auto *err = std::get_if<RendererError>(&encoded)) {
            ADD_FAILURE() << err->message;
            return false;
        }

        host.events.clear();
        auto packet          = std::make_unique<FramePacket>();
        packet->sequence     = seq;
        packet->timeSeconds  = waterFrame.wavePhaseSeconds;
        packet->deltaSeconds = 0.016f;

        ViewportDesc viewport;
        viewport.extent = {width, height};
        viewport.format = PixelFormat::RGBA8_UNORM;

        ViewDesc camera;
        camera.scene          = {0, 1};
        camera.output         = {0, 1};
        camera.depthMode      = RenderDepthMode::FORWARD;
        camera.cameraPosition = eye;
        camera.view           = LookAtMat(eye, target, upHint);
        camera.projection     = PerspMat(width, height, 0.25f, 1000.f, 1.7320508f);

        if (initScene) {
            packet->commands.push_back(CreateScene{{0, 1}, {}});
            packet->commands.push_back(CreateViewport{{0, 1}, viewport});
            packet->commands.push_back(CreateView{{0, 1}, camera});
            if (hasSeabed) {
                const RenderResourceKey meshKey{Uuid::CreateWithSeed(9601), 1u, 1u};
                const RenderResourceKey matKey{Uuid::CreateWithSeed(9602), 1u, 1u};
                auto                    resHost = host.renderer->GetResourceHost();
                EXPECT_TRUE(resHost);
                auto seabedMat                                                = HostMaterialData(info);
                seabedMat.techniques.front().parameters.values.front().value  = MakeShaderData(seabedColor);
                seabedMat.techniques.front().program.depth                    = {true, true, CompareOp::LESS_OR_EQUAL};
                auto meshProxy = PublishMesh(*resHost, meshKey, HostMeshGeometry(), host.retain);
                auto matProxy  = PublishMaterial(*resHost, matKey, std::move(seabedMat), host.retain);
                const RenderMeshDesc desc{
                    .mesh           = {meshKey, 1u},
                    .material       = {matKey, 1u},
                    .meshHandle     = meshProxy.GetHandle(),
                    .materialHandle = matProxy.GetDefaultInstance().GetHandle(),
                };
                Transform trs;
                trs.translation = {0.f, -20.f, 0.f};
                trs.scale       = {500.f, 500.f, 1.f};
                trs.rotation    = Quaternion(1.57079632679f, Vector3{1.f, 0.f, 0.f});
                packet->commands.push_back(CreateRenderEntity{{{0, 1}, {0, 1}}, trs.ToMatrix(), {}, desc});
            }
            if (addSunLight) {
                RenderLightDesc sunLight;
                sunLight.kind      = RenderLightKind::DIRECTIONAL;
                sunLight.direction = NormVec({0.35f, -0.55f, 0.75f});
                sunLight.color     = {1.f, 0.95f, 0.86f};
                sunLight.intensity = 3.2f;
                packet->commands.push_back(CreateRenderEntity{{{0, 1}, {0, 2}}, RenderIdentityMatrix(), {}, std::nullopt, nullptr, sunLight});
            }
            if (RegisterScenePass(*packet, {63, 1}, resources)) {
                ADD_FAILURE() << "RegisterScenePass failed";
                return false;
            }
            packet->featureCommands.push_back(RegisterSceneExtension{{13, 1}, {63, 1}, feature});
        } else {
            packet->commands.push_back(UpdateView{{0, 1}, camera, seq});
        }

        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), {0, 1},
                                                    {.hdr                = 0u,
                                                     .toneMap            = RenderToneMapMode::REINHARD,
                                                     .environmentEnabled = 0u}));
        packet->extensions.push_back(std::get<FrameExtensionPayload>(std::move(encoded)));
        packet->readbacks.push_back({0, 1});

        const auto submit = host.renderer->TrySubmit(packet);
        if (submit.status != PacketSubmitStatus::ACCEPTED) {
            ADD_FAILURE() << submit.error.message;
            return false;
        }
        if (!host.PumpUntil([&] { return host.FindFailure() != nullptr || host.FindReadback({0, 1}) != nullptr; })) {
            ADD_FAILURE() << "Timed out waiting for readback";
            return false;
        }
        if (const auto *failure = host.FindFailure()) {
            ADD_FAILURE() << failure->error.message;
            return false;
        }
        const auto *rb = host.FindReadback({0, 1});
        if (!rb || rb->bytes.size() != static_cast<size_t>(width) * height * 4u) {
            ADD_FAILURE() << "Invalid readback size";
            return false;
        }
        outBytes = rb->bytes;
        return true;
    }

    struct AvgRgb {
        double r = 0.0;
        double g = 0.0;
        double b = 0.0;
    };

    AvgRgb RegionAvgRgb(const std::vector<uint8_t> &rgba, uint32_t width, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
    {
        AvgRgb acc;
        size_t count = 0;
        for (uint32_t y = y0; y < y1; ++y) {
            for (uint32_t x = x0; x < x1; ++x) {
                const size_t idx = (static_cast<size_t>(y) * width + x) * 4u;
                acc.r += rgba[idx + 0];
                acc.g += rgba[idx + 1];
                acc.b += rgba[idx + 2];
                ++count;
            }
        }
        if (count > 0) {
            acc.r /= static_cast<double>(count);
            acc.g /= static_cast<double>(count);
            acc.b /= static_cast<double>(count);
        }
        return acc;
    }

    double ColorDist(const AvgRgb &a, const AvgRgb &b)
    {
        const double dr = a.r - b.r;
        const double dg = a.g - b.g;
        const double db = a.b - b.b;
        return std::sqrt(dr * dr + dg * dg + db * db);
    }

    size_t CountDiffPixels(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b, int threshold = 4)
    {
        size_t diff = 0;
        const size_t n = std::min(a.size(), b.size());
        for (size_t i = 0; i + 2u < n; i += 4u) {
            const int dr = std::abs(static_cast<int>(a[i + 0]) - static_cast<int>(b[i + 0]));
            const int dg = std::abs(static_cast<int>(a[i + 1]) - static_cast<int>(b[i + 1]));
            const int db = std::abs(static_cast<int>(a[i + 2]) - static_cast<int>(b[i + 2]));
            if (dr > threshold || dg > threshold || db > threshold)
                ++diff;
        }
        return diff;
    }
} // namespace

TEST(WaterAnomalyNative, ShadersAndDebugVariantsCompileAcrossBackends)
{
    AnomalyShaderScope env;
    ASSERT_TRUE(env.Init());

#if defined(_WIN32)
    constexpr std::array kBackends = {API::VULKAN, API::DX12, API::METAL};
#else
    constexpr std::array kBackends = {API::VULKAN, API::METAL};
#endif

    for (const API api : kBackends) {
        const auto &res = env.Get(api);

        // Depth shader with WATER_DEBUG_VIEW false/true.
        for (const bool dbg : {false, true}) {
            ShaderTechnique tech;
            tech.vertex   = {.relativePath = "water/WaterDepth.slang", .entry = "VSMain"};
            tech.fragment = {.relativePath = "water/WaterDepth.slang", .entry = "FSMain"};
            tech.variant.entries.push_back({Name("WATER_DEBUG_VIEW"), dbg ? 1u : 0u, ShaderVariantType::BOOL});
            const auto out = CompileShaderTechnique(res, api, tech);
            ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(out)) << std::get<RendererError>(out).message;
        }

        // Surface & FSReactive shaders across TBDR & WATER_DEBUG_VIEW variants.
        for (const bool tileLocal : {false, true}) {
            if (tileLocal && api == API::DX12)
                continue;
            for (const bool dbg : {false, true}) {
                for (const char *frag : {"FSMain", "FSReactive"}) {
                    ShaderTechnique tech;
                    tech.vertex   = {.relativePath = "water/WaterSurface.slang", .entry = std::string(frag) == "FSReactive" ? "VSReactive" : "VSMain"};
                    tech.fragment = {.relativePath = "water/WaterSurface.slang", .entry = frag};
                    tech.variant.entries.push_back({Name("AURORA_TILE_LOCAL_READ"), tileLocal ? 1u : 0u, ShaderVariantType::BOOL});
                    tech.variant.entries.push_back({Name("WATER_DEBUG_VIEW"), dbg ? 1u : 0u, ShaderVariantType::BOOL});
                    const auto out = CompileShaderTechnique(res, api, tech);
                    ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(out)) << std::get<RendererError>(out).message;
                }
            }
        }

        // Meshlet cull compute shader.
        {
            ShaderTechnique tech;
            tech.compute = {.relativePath = "water/WaterMeshletCull.slang", .entry = "CSMain"};
            const auto out = CompileShaderTechnique(res, api, tech);
            ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(out)) << std::get<RendererError>(out).message;
        }
    }
}

TEST(WaterAnomalyNative, PolarFunnelHasWatertightSeamAndRetainsDistantSilhouette)
{
    AnomalyShaderScope env;
    ASSERT_TRUE(env.Init());
    AnomalyGpuHost host;
    ASSERT_TRUE(host.Init());

    const auto &resources = env.Get(host.renderer->GetInfo().backend);
    auto        feature   = std::make_shared<WaterRenderFeature>(resources);
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 256u;

    const auto wp = MakeNativeWhirlpool({0.f, 0.f});
    std::vector<uint8_t> closeFlat, closeFunnel, farFlat, farFunnel;

    // Bright magenta seabed exposes any hole-punch crack or seam gap immediately.
    const Vector4 magentaSeabed{1.f, 0.f, 1.f, 1.f};
    ASSERT_TRUE(RenderShot(host, resources, feature, 1u, kW, kH, {0.f, 45.f, -35.f}, {0.f, 0.f, 0.f}, {0.f, 1.f, 0.f},
                           true, magentaSeabed, BuildNativeOceanFrame({}, {}, WaterDebugView::NONE), true, closeFlat));
    ASSERT_TRUE(RenderShot(host, resources, feature, 2u, kW, kH, {0.f, 45.f, -35.f}, {0.f, 0.f, 0.f}, {0.f, 1.f, 0.f},
                           true, magentaSeabed, BuildNativeOceanFrame({wp}, {}, WaterDebugView::NONE), false, closeFunnel));

    EXPECT_GT(CountDiffPixels(closeFlat, closeFunnel), 500u);

    // No crack/leak pixels matching magenta seabed (R high, B high, G very low).
    size_t leakPixels = 0;
    for (size_t i = 0; i + 2u < closeFunnel.size(); i += 4u) {
        if (closeFunnel[i + 0] > 200u && closeFunnel[i + 2] > 200u && closeFunnel[i + 1] < 40u)
            ++leakPixels;
    }
    EXPECT_EQ(leakPixels, 0u);

    // Distant silhouette retention where surrounding quadtree ocean cells are coarse.
    ASSERT_TRUE(RenderShot(host, resources, feature, 3u, kW, kH, {0.f, 65.f, -220.f}, {0.f, 0.f, 0.f}, {0.f, 1.f, 0.f},
                           true, magentaSeabed, BuildNativeOceanFrame({}, {}, WaterDebugView::NONE), false, farFlat));
    ASSERT_TRUE(RenderShot(host, resources, feature, 4u, kW, kH, {0.f, 65.f, -220.f}, {0.f, 0.f, 0.f}, {0.f, 1.f, 0.f},
                           true, magentaSeabed, BuildNativeOceanFrame({wp}, {}, WaterDebugView::NONE), false, farFunnel));
    EXPECT_GT(CountDiffPixels(farFlat, farFunnel), 50u);

    host.Shutdown();
}

TEST(WaterAnomalyNative, PlungingRibbonObbHolePunchHasWatertightSeam)
{
    AnomalyShaderScope env;
    ASSERT_TRUE(env.Init());
    AnomalyGpuHost host;
    ASSERT_TRUE(host.Init());

    const auto &resources = env.Get(host.renderer->GetInfo().backend);
    auto        feature   = std::make_shared<WaterRenderFeature>(resources);
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 256u;

    const auto    bw = MakeNativeBreakingWave({0.f, 0.f}, {0.f, -1.f});
    const Vector4 magentaSeabed{1.f, 0.f, 1.f, 1.f};

    std::vector<uint8_t> angleFlat, angleRibbon, topFlat, topRibbon;
    ASSERT_TRUE(RenderShot(host, resources, feature, 1u, kW, kH, {0.f, 45.f, -35.f}, {0.f, 0.f, 0.f}, {0.f, 1.f, 0.f},
                           true, magentaSeabed, BuildNativeOceanFrame({}, {}, WaterDebugView::NONE), true, angleFlat));
    ASSERT_TRUE(RenderShot(host, resources, feature, 2u, kW, kH, {0.f, 45.f, -35.f}, {0.f, 0.f, 0.f}, {0.f, 1.f, 0.f},
                           true, magentaSeabed, BuildNativeOceanFrame({}, {bw}, WaterDebugView::NONE), false, angleRibbon));
    EXPECT_GT(CountDiffPixels(angleFlat, angleRibbon), 500u);

    size_t angleLeakPixels = 0;
    for (size_t i = 0; i + 2u < angleRibbon.size(); i += 4u) {
        if (angleRibbon[i + 0] > 200u && angleRibbon[i + 2] > 200u && angleRibbon[i + 1] < 40u)
            ++angleLeakPixels;
    }
    EXPECT_EQ(angleLeakPixels, 0u);

    // Top-down view inspecting all four OBB perimeter seams around the active ribbon hole-punch.
    ASSERT_TRUE(RenderShot(host, resources, feature, 3u, kW, kH, {0.f, 55.f, 0.f}, {0.f, 0.f, 0.f}, {0.f, 0.f, 1.f},
                           true, magentaSeabed, BuildNativeOceanFrame({}, {}, WaterDebugView::NONE), false, topFlat));
    ASSERT_TRUE(RenderShot(host, resources, feature, 4u, kW, kH, {0.f, 55.f, 0.f}, {0.f, 0.f, 0.f}, {0.f, 0.f, 1.f},
                           true, magentaSeabed, BuildNativeOceanFrame({}, {bw}, WaterDebugView::NONE), false, topRibbon));
    EXPECT_GT(CountDiffPixels(topFlat, topRibbon), 500u);

    size_t topLeakPixels = 0;
    for (size_t i = 0; i + 2u < topRibbon.size(); i += 4u) {
        if (topRibbon[i + 0] > 200u && topRibbon[i + 2] > 200u && topRibbon[i + 1] < 40u)
            ++topLeakPixels;
    }
    EXPECT_EQ(topLeakPixels, 0u);

    host.Shutdown();
}

TEST(WaterAnomalyNative, PlungingRibbonThinWallSssFoamTrailNoCausticsAndOpenSky)
{
    AnomalyShaderScope env;
    ASSERT_TRUE(env.Init());
    AnomalyGpuHost host;
    ASSERT_TRUE(host.Init());

    const auto &resources = env.Get(host.renderer->GetInfo().backend);
    auto        feature   = std::make_shared<WaterRenderFeature>(resources);
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 256u;

    const auto bw = MakeNativeBreakingWave({0.f, 0.f}, {0.f, -1.f});

    // With seabed: inner overhanging wall view + foam trail behind the lip.
    std::vector<uint8_t> ribbonShot, flatShot, foamWithRibbon, foamFlat;
    ASSERT_TRUE(RenderShot(host, resources, feature, 1u, kW, kH, {0.f, 2.5f, -18.f}, {0.f, 3.0f, 0.f}, {0.f, 1.f, 0.f},
                           true, {0.25f, 0.25f, 0.25f, 1.f}, BuildNativeOceanFrame({ }, {bw}, WaterDebugView::NONE), true, ribbonShot));
    ASSERT_TRUE(RenderShot(host, resources, feature, 2u, kW, kH, {0.f, 2.5f, -18.f}, {0.f, 3.0f, 0.f}, {0.f, 1.f, 0.f},
                           true, {0.25f, 0.25f, 0.25f, 1.f}, BuildNativeOceanFrame({}, {}, WaterDebugView::NONE), false, flatShot));
    {
        AvgRgb ribSum{};
        size_t ribCount = 0u;
        size_t ribBlack = 0u;
        for (size_t i = 0; i + 2u < ribbonShot.size(); i += 4u) {
            const int d = std::abs(static_cast<int>(ribbonShot[i + 0]) - static_cast<int>(flatShot[i + 0])) +
                          std::abs(static_cast<int>(ribbonShot[i + 1]) - static_cast<int>(flatShot[i + 1])) +
                          std::abs(static_cast<int>(ribbonShot[i + 2]) - static_cast<int>(flatShot[i + 2]));
            if (d > 12) {
                const uint8_t r = ribbonShot[i + 0];
                const uint8_t g = ribbonShot[i + 1];
                const uint8_t b = ribbonShot[i + 2];
                if (r == 0u && g == 0u && b == 0u)
                    ++ribBlack;
                ribSum.r += static_cast<double>(r);
                ribSum.g += static_cast<double>(g);
                ribSum.b += static_cast<double>(b);
                ++ribCount;
            }
        }
        ASSERT_GT(ribCount, 500u);
        EXPECT_EQ(ribBlack, 0u);
        EXPECT_LT(ribSum.r / static_cast<double>(ribCount), 220.0);
        EXPECT_LT(ribSum.g / static_cast<double>(ribCount), 220.0);
        EXPECT_LT(ribSum.b / static_cast<double>(ribCount), 220.0);
    }

    // Base-ocean decaying whitewater foam trail behind the active plunging ribbon.
    ASSERT_TRUE(RenderShot(host, resources, feature, 3u, kW, kH, {0.f, 45.f, 18.f}, {0.f, 0.f, 10.f}, {0.f, 1.f, 0.f},
                           true, {0.25f, 0.25f, 0.25f, 1.f}, BuildNativeOceanFrame({}, {}, WaterDebugView::FOAM_MASK), false, foamFlat));
    ASSERT_TRUE(RenderShot(host, resources, feature, 4u, kW, kH, {0.f, 45.f, 18.f}, {0.f, 0.f, 10.f}, {0.f, 1.f, 0.f},
                           true, {0.25f, 0.25f, 0.25f, 1.f}, BuildNativeOceanFrame({}, {bw}, WaterDebugView::FOAM_MASK), false, foamWithRibbon));
    {
        auto luma = [](const std::vector<uint8_t> &img, size_t i) -> double {
            return 0.2126 * static_cast<double>(img[i + 0]) +
                   0.7152 * static_cast<double>(img[i + 1]) +
                   0.0722 * static_cast<double>(img[i + 2]);
        };
        double flatLumaSum  = 0.0;
        double trailLumaSum = 0.0;
        double maxTrailLuma = 0.0;
        size_t trailCount   = 0u;
        for (size_t i = 0; i + 2u < foamWithRibbon.size(); i += 4u) {
            const double lf = luma(foamFlat, i);
            const double lt = luma(foamWithRibbon, i);
            if (std::abs(lt - lf) > 4.0) {
                flatLumaSum += lf;
                trailLumaSum += lt;
                maxTrailLuma = std::max(maxTrailLuma, lt);
                ++trailCount;
            }
        }
        ASSERT_GT(trailCount, 250u);
        const double avgFlatLuma  = flatLumaSum / static_cast<double>(trailCount);
        const double avgTrailLuma = trailLumaSum / static_cast<double>(trailCount);
        EXPECT_GT(avgTrailLuma, avgFlatLuma + 10.0);
        EXPECT_GT(maxTrailLuma, 60.0);
    }

    host.Shutdown();

    // Separate host with hasSeabed == false (open sky behind thin-wall plunging ribbon).
    AnomalyGpuHost openSkyHost;
    ASSERT_TRUE(openSkyHost.Init());
    auto openFeature = std::make_shared<WaterRenderFeature>(env.Get(openSkyHost.renderer->GetInfo().backend));
    std::vector<uint8_t> openSkyRibbon, openSkyFlat;
    ASSERT_TRUE(RenderShot(openSkyHost, env.Get(openSkyHost.renderer->GetInfo().backend), openFeature, 1u, kW, kH,
                           {0.f, 2.5f, -18.f}, {0.f, 3.0f, 0.f}, {0.f, 1.f, 0.f},
                           false, {}, BuildNativeOceanFrame({}, {bw}, WaterDebugView::NONE), true, openSkyRibbon));
    ASSERT_TRUE(RenderShot(openSkyHost, env.Get(openSkyHost.renderer->GetInfo().backend), openFeature, 2u, kW, kH,
                           {0.f, 2.5f, -18.f}, {0.f, 3.0f, 0.f}, {0.f, 1.f, 0.f},
                           false, {}, BuildNativeOceanFrame({}, {}, WaterDebugView::NONE), false, openSkyFlat));
    {
        AvgRgb skyLipSum{};
        size_t skyLipCount = 0u;
        size_t skyLipBlack = 0u;
        for (uint32_t y = 64u; y < 128u; ++y) {
            for (uint32_t x = 64u; x < 192u; ++x) {
                const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
                const int    d   = std::abs(static_cast<int>(openSkyRibbon[idx + 0]) - static_cast<int>(openSkyFlat[idx + 0])) +
                                   std::abs(static_cast<int>(openSkyRibbon[idx + 1]) - static_cast<int>(openSkyFlat[idx + 1])) +
                                   std::abs(static_cast<int>(openSkyRibbon[idx + 2]) - static_cast<int>(openSkyFlat[idx + 2]));
                if (d > 12) {
                    const uint8_t r = openSkyRibbon[idx + 0];
                    const uint8_t g = openSkyRibbon[idx + 1];
                    const uint8_t b = openSkyRibbon[idx + 2];
                    if (r == 0u && g == 0u && b == 0u)
                        ++skyLipBlack;
                    skyLipSum.r += static_cast<double>(r);
                    skyLipSum.g += static_cast<double>(g);
                    skyLipSum.b += static_cast<double>(b);
                    ++skyLipCount;
                }
            }
        }
        ASSERT_GT(skyLipCount, 200u);
        EXPECT_EQ(skyLipBlack, 0u);
        const double avgR = skyLipSum.r / static_cast<double>(skyLipCount);
        const double avgG = skyLipSum.g / static_cast<double>(skyLipCount);
        const double avgB = skyLipSum.b / static_cast<double>(skyLipCount);
        EXPECT_GT(avgR + avgG + avgB, 15.0);
        EXPECT_LT(avgR, 190.0);
        EXPECT_LT(avgG, 220.0);
        EXPECT_LT(avgB, 190.0);
    }
    openSkyHost.Shutdown();
}

TEST(WaterAnomalyNative, AnomalyPatchesDebugViewRendersDistinctColorsAndReactiveRunsCleanly)
{
    AnomalyShaderScope env;
    ASSERT_TRUE(env.Init());
    AnomalyGpuHost host;
    ASSERT_TRUE(host.Init());

    const auto &resources = env.Get(host.renderer->GetInfo().backend);
    auto        feature   = std::make_shared<WaterRenderFeature>(resources);
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 256u;

    const auto wp = MakeNativeWhirlpool({-35.f, 0.f});
    const auto bw = MakeNativeBreakingWave({35.f, 0.f}, {0.f, -1.f});

    std::vector<uint8_t> debugShot, beautyShot;
    // Camera sees base ocean (top/center), polar funnel (left), plunging ribbon (right).
    ASSERT_TRUE(RenderShot(host, resources, feature, 1u, kW, kH, {0.f, 65.f, -85.f}, {0.f, 0.f, 0.f}, {0.f, 1.f, 0.f},
                           true, {0.2f, 0.2f, 0.2f, 1.f}, BuildNativeOceanFrame({wp}, {bw}, WaterDebugView::ANOMALY_PATCHES), true, debugShot));
    // Subpass 2 water.tsaa.reactive runs over rendered POLAR_FUNNEL and PLUNGING_RIBBON pixels without error.
    ASSERT_TRUE(RenderShot(host, resources, feature, 2u, kW, kH, {0.f, 65.f, -85.f}, {0.f, 0.f, 0.f}, {0.f, 1.f, 0.f},
                           true, {0.2f, 0.2f, 0.2f, 1.f}, BuildNativeOceanFrame({wp}, {bw}, WaterDebugView::NONE), false, beautyShot));

    const AvgRgb oceanColor = RegionAvgRgb(debugShot, kW, 112u, 200u, 144u, 232u);

    auto measureAnomalyCluster = [&](uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, AvgRgb &outMean) {
        AvgRgb sum{};
        size_t count = 0u;
        for (uint32_t y = y0; y < y1; ++y) {
            for (uint32_t x = x0; x < x1; ++x) {
                const size_t i = (static_cast<size_t>(y) * kW + x) * 4u;
                const AvgRgb px{static_cast<double>(debugShot[i + 0]),
                                static_cast<double>(debugShot[i + 1]),
                                static_cast<double>(debugShot[i + 2])};
                if (ColorDist(px, oceanColor) > 30.0) {
                    sum.r += px.r;
                    sum.g += px.g;
                    sum.b += px.b;
                    ++count;
                }
            }
        }
        if (count > 0u) {
            outMean = {sum.r / static_cast<double>(count),
                       sum.g / static_cast<double>(count),
                       sum.b / static_cast<double>(count)};
        }
        return count;
    };

    AvgRgb funnelColor{};
    AvgRgb ribbonColor{};
    EXPECT_GT(measureAnomalyCluster(32u, 100u, 96u, 160u, funnelColor), 200u);
    EXPECT_GT(measureAnomalyCluster(160u, 100u, 224u, 160u, ribbonColor), 200u);

    auto chromaDist = [](const AvgRgb &a, const AvgRgb &b) -> double {
        const double drg = (a.r - a.g) - (b.r - b.g);
        const double dgb = (a.g - a.b) - (b.g - b.b);
        const double drb = (a.r - a.b) - (b.r - b.b);
        return std::sqrt(drg * drg + dgb * dgb + drb * drb);
    };

    EXPECT_GT(oceanColor.r + oceanColor.g + oceanColor.b, 15.0);
    EXPECT_GT(funnelColor.r + funnelColor.g + funnelColor.b, 15.0);
    EXPECT_GT(ribbonColor.r + ribbonColor.g + ribbonColor.b, 15.0);
    EXPECT_GT(ColorDist(oceanColor, funnelColor), 20.0);
    EXPECT_GT(ColorDist(oceanColor, ribbonColor), 20.0);
    EXPECT_GT(ColorDist(funnelColor, ribbonColor), 20.0);
    EXPECT_GT(chromaDist(oceanColor, funnelColor), 12.0);
    EXPECT_GT(chromaDist(oceanColor, ribbonColor), 12.0);
    EXPECT_GT(chromaDist(funnelColor, ribbonColor), 12.0);
    EXPECT_GT(CountDiffPixels(debugShot, beautyShot), 1000u);

    host.Shutdown();
}

TEST(WaterAnomalyNative, PlungingRibbonWireframeRendersDenseInteriorSubdivisions)
{
    AnomalyShaderScope env;
    ASSERT_TRUE(env.Init());
    AnomalyGpuHost host;
    ASSERT_TRUE(host.Init());

    const auto &resources = env.Get(host.renderer->GetInfo().backend);
    auto        feature   = std::make_shared<WaterRenderFeature>(resources);
    constexpr uint32_t kW = 384u;
    constexpr uint32_t kH = 384u;

    const auto bw = MakeNativeBreakingWave({0.f, 0.f}, {0.f, -1.f});
    std::vector<uint8_t> flatWire, ribbonWire;

    // Top-down view close enough that ribbon template grid cells span ~3-4 px inside [64, 320] x [96, 288].
    ASSERT_TRUE(RenderShot(host, resources, feature, 1u, kW, kH, {0.f, 22.f, 0.f}, {0.f, 0.f, 0.f}, {0.f, 0.f, 1.f},
                           true, {0.2f, 0.2f, 0.2f, 1.f}, BuildNativeOceanFrame({}, {}, WaterDebugView::WIREFRAME), true, flatWire));
    ASSERT_TRUE(RenderShot(host, resources, feature, 2u, kW, kH, {0.f, 22.f, 0.f}, {0.f, 0.f, 0.f}, {0.f, 0.f, 1.f},
                           true, {0.2f, 0.2f, 0.2f, 1.f}, BuildNativeOceanFrame({}, {bw}, WaterDebugView::WIREFRAME), false, ribbonWire));
    EXPECT_GT(CountDiffPixels(flatWire, ribbonWire), 500u);

    auto pixelRgb = [&](uint32_t x, uint32_t y) -> AvgRgb {
        const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
        return {static_cast<double>(ribbonWire[idx + 0]),
                static_cast<double>(ribbonWire[idx + 1]),
                static_cast<double>(ribbonWire[idx + 2])};
    };

    // Estimate dominant interior fill RGB via per-channel median across the interior ROI.
    constexpr uint32_t kX0 = 64u, kX1 = 320u, kY0 = 96u, kY1 = 288u;
    std::vector<uint8_t> rs, gs, bs;
    rs.reserve((kX1 - kX0) * (kY1 - kY0));
    gs.reserve((kX1 - kX0) * (kY1 - kY0));
    bs.reserve((kX1 - kX0) * (kY1 - kY0));
    for (uint32_t y = kY0; y < kY1; ++y) {
        for (uint32_t x = kX0; x < kX1; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            rs.push_back(ribbonWire[idx + 0]);
            gs.push_back(ribbonWire[idx + 1]);
            bs.push_back(ribbonWire[idx + 2]);
        }
    }
    std::nth_element(rs.begin(), rs.begin() + rs.size() / 2, rs.end());
    std::nth_element(gs.begin(), gs.begin() + gs.size() / 2, gs.end());
    std::nth_element(bs.begin(), bs.begin() + bs.size() / 2, bs.end());
    const AvgRgb fillRgb{static_cast<double>(rs[rs.size() / 2]),
                         static_cast<double>(gs[gs.size() / 2]),
                         static_cast<double>(bs[bs.size() / 2])};

    auto isWirePixel = [&](uint32_t x, uint32_t y) { return ColorDist(pixelRgb(x, y), fillRgb) > 20.0; };

    size_t interiorWirePixels = 0;
    for (uint32_t y = kY0; y < kY1; ++y) {
        for (uint32_t x = kX0; x < kX1; ++x) {
            if (isWirePixel(x, y))
                ++interiorWirePixels;
        }
    }
    EXPECT_GT(interiorWirePixels, 600u);

    std::vector<uint32_t> horizCrossings;
    for (const uint32_t y : {120u, 156u, 192u, 228u, 264u}) {
        uint32_t crossings = 0;
        bool     prev      = false;
        for (uint32_t x = kX0; x < kX1; ++x) {
            const bool cur = isWirePixel(x, y);
            if (cur && !prev)
                ++crossings;
            prev = cur;
        }
        horizCrossings.push_back(crossings);
    }
    std::sort(horizCrossings.begin(), horizCrossings.end());
    EXPECT_GE(horizCrossings[horizCrossings.size() / 2], 8u);

    std::vector<uint32_t> vertCrossings;
    for (const uint32_t x : {96u, 144u, 192u, 240u, 288u}) {
        uint32_t crossings = 0;
        bool     prev      = false;
        for (uint32_t y = kY0; y < kY1; ++y) {
            const bool cur = isWirePixel(x, y);
            if (cur && !prev)
                ++crossings;
            prev = cur;
        }
        vertCrossings.push_back(crossings);
    }
    std::sort(vertCrossings.begin(), vertCrossings.end());
    EXPECT_GE(vertCrossings[vertCrossings.size() / 2], 6u);

    host.Shutdown();
}

TEST(WaterAnomalyNative, PlungingRibbonBeautyObbSeamHasSmoothShadingTransition)
{
    AnomalyShaderScope env;
    ASSERT_TRUE(env.Init());
    AnomalyGpuHost host;
    ASSERT_TRUE(host.Init());

    const auto &resources = env.Get(host.renderer->GetInfo().backend);
    auto        feature   = std::make_shared<WaterRenderFeature>(resources);
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 256u;

    auto bw          = MakeNativeBreakingWave({0.f, 0.f}, {0.f, -1.f});
    bw.foamIntensity = 0.f; // isolate pure geometry/normal shading across s = +/-halfW

    std::vector<uint8_t> oceanBeauty, ribbonBeauty, oceanNormal, ribbonNormal;
    ASSERT_TRUE(RenderShot(host, resources, feature, 1u, kW, kH, {0.f, 40.f, 0.f}, {0.f, 0.f, 0.f}, {0.f, 0.f, 1.f},
                           true, {0.2f, 0.25f, 0.3f, 1.f},
                           BuildNativeOceanFrame({}, {}, WaterDebugView::NONE, 1.5, true), true, oceanBeauty, true));
    ASSERT_TRUE(RenderShot(host, resources, feature, 2u, kW, kH, {0.f, 40.f, 0.f}, {0.f, 0.f, 0.f}, {0.f, 0.f, 1.f},
                           true, {0.2f, 0.25f, 0.3f, 1.f},
                           BuildNativeOceanFrame({}, {bw}, WaterDebugView::NONE, 1.5, true), false, ribbonBeauty, true));
    ASSERT_TRUE(RenderShot(host, resources, feature, 3u, kW, kH, {0.f, 40.f, 0.f}, {0.f, 0.f, 0.f}, {0.f, 0.f, 1.f},
                           true, {0.2f, 0.25f, 0.3f, 1.f},
                           BuildNativeOceanFrame({}, {}, WaterDebugView::SURFACE_NORMAL, 1.5, true), false, oceanNormal, true));
    ASSERT_TRUE(RenderShot(host, resources, feature, 4u, kW, kH, {0.f, 40.f, 0.f}, {0.f, 0.f, 0.f}, {0.f, 0.f, 1.f},
                           true, {0.2f, 0.25f, 0.3f, 1.f},
                           BuildNativeOceanFrame({}, {bw}, WaterDebugView::SURFACE_NORMAL, 1.5, true), false, ribbonNormal, true));

    EXPECT_GT(CountDiffPixels(oceanBeauty, ribbonBeauty), 500u);

    auto px = [&](const std::vector<uint8_t> &img, uint32_t x, uint32_t y) -> AvgRgb {
        const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
        return {static_cast<double>(img[idx + 0]), static_cast<double>(img[idx + 1]), static_cast<double>(img[idx + 2])};
    };

    // Outside OBB (far beyond s = +/-9 -> y in [30, 56] and [200, 226]), beauty matches base ocean cleanly.
    EXPECT_LT(ColorDist(RegionAvgRgb(oceanBeauty, kW, 84u, 30u, 172u, 56u),
                        RegionAvgRgb(ribbonBeauty, kW, 84u, 30u, 172u, 56u)),
              5.0);
    EXPECT_LT(ColorDist(RegionAvgRgb(oceanBeauty, kW, 84u, 200u, 172u, 226u),
                        RegionAvgRgb(ribbonBeauty, kW, 84u, 200u, 172u, 226u)),
              5.0);

    // At y = 40 and focal = 1.73205, z = +/-9 (s = +/-halfW) projects to y = 78 and y = 178.
    // Check central crest columns x in [88, 168] for absence of step edge or double-counted normal jump.
    for (const uint32_t seamY : {78u, 178u}) {
        double beautyStepSum   = 0.0;
        double oceanBeautyStep = 0.0;
        double normalStepSum   = 0.0;
        double oceanNormalStep = 0.0;
        double maxNormalStep   = 0.0;
        size_t samples         = 0u;
        for (uint32_t x = 88u; x <= 168u; x += 2u) {
            double colMaxRibbonB = 0.0, colMaxOceanB = 0.0;
            double colMaxRibbonN = 0.0, colMaxOceanN = 0.0;
            for (uint32_t y = seamY - 3u; y <= seamY + 3u; ++y) {
                colMaxRibbonB = std::max(colMaxRibbonB, ColorDist(px(ribbonBeauty, x, y - 1u), px(ribbonBeauty, x, y + 1u)));
                colMaxOceanB  = std::max(colMaxOceanB, ColorDist(px(oceanBeauty, x, y - 1u), px(oceanBeauty, x, y + 1u)));
                colMaxRibbonN = std::max(colMaxRibbonN, ColorDist(px(ribbonNormal, x, y - 1u), px(ribbonNormal, x, y + 1u)));
                colMaxOceanN  = std::max(colMaxOceanN, ColorDist(px(oceanNormal, x, y - 1u), px(oceanNormal, x, y + 1u)));
            }
            beautyStepSum += colMaxRibbonB;
            oceanBeautyStep += colMaxOceanB;
            normalStepSum += colMaxRibbonN;
            oceanNormalStep += colMaxOceanN;
            maxNormalStep = std::max(maxNormalStep, colMaxRibbonN);
            ++samples;
        }
        const double avgRibbonB = beautyStepSum / static_cast<double>(samples);
        const double avgOceanB  = oceanBeautyStep / static_cast<double>(samples);
        const double avgRibbonN = normalStepSum / static_cast<double>(samples);
        const double avgOceanN  = oceanNormalStep / static_cast<double>(samples);

        EXPECT_LT(avgRibbonB, std::max(avgOceanB * 2.5 + 4.0, 14.0));
        EXPECT_LT(avgRibbonN, std::max(avgOceanN * 2.5 + 6.0, 18.0));
        EXPECT_LT(maxNormalStep, 36.0);
    }

    host.Shutdown();
}

TEST(WaterAnomalyNative, ThinWallBacklitLipOpenSkyEmeraldAndPolarFunnelCoreSmoothness)
{
    AnomalyShaderScope env;
    ASSERT_TRUE(env.Init());
    AnomalyGpuHost host;
    ASSERT_TRUE(host.Init());

    const auto &resources = env.Get(host.renderer->GetInfo().backend);
    auto        feature   = std::make_shared<WaterRenderFeature>(resources);
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 256u;

    auto bw          = MakeNativeBreakingWave({0.f, 0.f}, {0.f, 1.f});
    bw.foamIntensity = 0.f;

    // Above-water camera on +Z looking toward -Z at the backlit overhanging lip against open sky (sun is in -Z).
    std::vector<uint8_t> openSkyFlat, openSkyLip;
    ASSERT_TRUE(RenderShot(host, resources, feature, 1u, kW, kH, {0.f, 2.5f, 18.f}, {0.f, 3.0f, 0.f}, {0.f, 1.f, 0.f},
                           false, {}, BuildNativeOceanFrame({}, {}, WaterDebugView::NONE, 1.5, false), true, openSkyFlat, true));
    ASSERT_TRUE(RenderShot(host, resources, feature, 2u, kW, kH, {0.f, 2.5f, 18.f}, {0.f, 3.0f, 0.f}, {0.f, 1.f, 0.f},
                           false, {}, BuildNativeOceanFrame({}, {bw}, WaterDebugView::NONE, 1.5, false), false, openSkyLip, true));

    AvgRgb lipSum{};
    size_t lipCount    = 0u;
    size_t lipBlackNan = 0u;
    // Upper-lip ROI (y_world >= 3.0m, excluding the thick non-thin-wall base below y_screen=128).
    for (uint32_t y = 64u; y < 128u; ++y) {
        for (uint32_t x = 64u; x < 192u; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            const int    dr  = std::abs(static_cast<int>(openSkyLip[idx + 0]) - static_cast<int>(openSkyFlat[idx + 0]));
            const int    dg  = std::abs(static_cast<int>(openSkyLip[idx + 1]) - static_cast<int>(openSkyFlat[idx + 1]));
            const int    db  = std::abs(static_cast<int>(openSkyLip[idx + 2]) - static_cast<int>(openSkyFlat[idx + 2]));
            if (dr + dg + db > 18) {
                const uint8_t r = openSkyLip[idx + 0];
                const uint8_t g = openSkyLip[idx + 1];
                const uint8_t b = openSkyLip[idx + 2];
                if (r == 0u && g == 0u && b == 0u)
                    ++lipBlackNan;
                lipSum.r += static_cast<double>(r);
                lipSum.g += static_cast<double>(g);
                lipSum.b += static_cast<double>(b);
                ++lipCount;
            }
        }
    }
    ASSERT_GT(lipCount, 200u);
    EXPECT_EQ(lipBlackNan, 0u);
    const AvgRgb avgLip{lipSum.r / static_cast<double>(lipCount),
                        lipSum.g / static_cast<double>(lipCount),
                        lipSum.b / static_cast<double>(lipCount)};
    EXPECT_GT(avgLip.g, avgLip.r);
    EXPECT_GT(avgLip.g, avgLip.b);
    EXPECT_LT(avgLip.r, 140.0);
    EXPECT_LT(avgLip.g, 190.0);
    EXPECT_LT(avgLip.b, 140.0);

    host.Shutdown();

    // POLAR_FUNNEL core (dist <= coreR, seamR, outerR) renders smoothly without Metal/Vulkan reversed-smoothstep NaN/black hole.
    AnomalyGpuHost funnelHost;
    ASSERT_TRUE(funnelHost.Init());
    const auto &funnelRes     = env.Get(funnelHost.renderer->GetInfo().backend);
    auto        funnelFeature = std::make_shared<WaterRenderFeature>(funnelRes);
    const auto  wp            = MakeNativeWhirlpool({0.f, 0.f});
    std::vector<uint8_t> funnelBeauty, funnelNormal;
    ASSERT_TRUE(RenderShot(funnelHost, funnelRes, funnelFeature, 1u, kW, kH, {0.f, 28.f, -22.f}, {0.f, -2.f, 0.f}, {0.f, 1.f, 0.f},
                           true, {0.25f, 0.25f, 0.25f, 1.f},
                           BuildNativeOceanFrame({wp}, {}, WaterDebugView::NONE, 1.5, false), true, funnelBeauty, true));
    ASSERT_TRUE(RenderShot(funnelHost, funnelRes, funnelFeature, 2u, kW, kH, {0.f, 28.f, -22.f}, {0.f, -2.f, 0.f}, {0.f, 1.f, 0.f},
                           true, {0.25f, 0.25f, 0.25f, 1.f},
                           BuildNativeOceanFrame({wp}, {}, WaterDebugView::SURFACE_NORMAL, 1.5, false), false, funnelNormal, true));

    size_t coreBlackNormal = 0u;
    size_t coreBlackBeauty = 0u;
    for (uint32_t y = 112u; y < 144u; ++y) {
        for (uint32_t x = 112u; x < 144u; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            if (funnelNormal[idx + 0] == 0u && funnelNormal[idx + 1] == 0u && funnelNormal[idx + 2] == 0u)
                ++coreBlackNormal;
            if (funnelBeauty[idx + 0] == 0u && funnelBeauty[idx + 1] == 0u && funnelBeauty[idx + 2] == 0u)
                ++coreBlackBeauty;
        }
    }
    EXPECT_EQ(coreBlackNormal, 0u);
    EXPECT_EQ(coreBlackBeauty, 0u);
    const AvgRgb avgCore = RegionAvgRgb(funnelBeauty, kW, 112u, 112u, 144u, 144u);
    EXPECT_GT(avgCore.r + avgCore.g + avgCore.b, 15.0);

    funnelHost.Shutdown();
}
