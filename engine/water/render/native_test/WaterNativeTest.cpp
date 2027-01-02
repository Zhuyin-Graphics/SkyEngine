//
// Created on 2026/12/18.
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
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <framework/platform/PlatformBase.h>
#include <fstream>
#include <functional>
#include <map>
#include <thread>
#include <water/WaterSession.h>
#include <water/WaterSnapshot.h>
#include <water/WaterSync.h>
#include <water/body/LakeWaterBody.h>
#include <water/body/OceanWaterBody.h>
#include <water/body/RiverWaterBody.h>
#include <water/body/WaterfallWaterBody.h>
#include <water/geometry/CustomMeshGeometry.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/geometry/SimpleMeshGeometry.h>
#include <water/wave/CompositeWaveSimulator.h>
#include <water/wave/GerstnerWaveSimulator.h>
#include <water/wave/WaveParticleSimulator.h>

using namespace sky;
using namespace sky::aurora;
using namespace sky::water;
using namespace std::chrono_literals;

namespace {
    class WaterNativeTestEnvironment final : public ::testing::Environment {
    public:
        static WaterNativeTestEnvironment *Instance()
        {
            return active;
        }

        void SetUp() override
        {
            active   = this;
            previous = ShaderCompilerFactory::Get().GetCompiler();
            ShaderCompilerFactory::Get().Register(&compiler);
            platformInitialized = Platform::Get()->GetImpl() == nullptr && Platform::Get()->Init({});
            ConfigureShaderCacheHost({}, Platform::Get()->GetImpl() ? Platform::Get()->GetCachePath() : std::string{});
            NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
            for (const API api : {API::VULKAN, API::DX12, API::METAL}) {
                auto loaded = LoadShaderResources(bundle, api, ShaderResourceMode::DEVELOPMENT);
                ASSERT_TRUE(std::holds_alternative<ShaderResources>(loaded)) << std::get<std::string>(loaded);
                resources[api] = std::get<ShaderResources>(std::move(loaded));
            }
        }

        void TearDown() override
        {
            LogShaderCacheSummary("WaterNativeTest", "done");
            resources.clear();
            ShaderCacheService::Get().ShutdownLocalCache();
            if (platformInitialized) {
                Platform::Get()->Shutdown();
                platformInitialized = false;
            }
            ShaderCompilerFactory::Get().Register(previous);
            active = nullptr;
        }

        const ShaderResources &Resources(API api) const
        {
            const auto found = resources.find(api);
            return found != resources.end() ? found->second : resources.at(API::VULKAN);
        }

    private:
        static WaterNativeTestEnvironment *active;
        ShaderCompilerSlang                compiler;
        IShaderCompiler                   *previous            = nullptr;
        bool                               platformInitialized = false;
        std::map<API, ShaderResources>     resources;
    };

    WaterNativeTestEnvironment *WaterNativeTestEnvironment::active = nullptr;

    Vector3 NormalizeVec(Vector3 v)
    {
        const float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
        return l > 1e-6f ? Vector3{v.x / l, v.y / l, v.z / l} : Vector3{0.f, 0.f, 1.f};
    }

    Matrix4 MakeLookAtView(const Vector3 &eye, const Vector3 &target, const Vector3 &upHint)
    {
        const Vector3 f = NormalizeVec(target - eye);
        const Vector3 r = NormalizeVec(upHint.Cross(f));
        const Vector3 u = f.Cross(r);
        Matrix4       m = RenderIdentityMatrix();
        m.v[0]          = r.x;
        m.v[1]          = u.x;
        m.v[2]          = f.x;
        m.v[4]          = r.y;
        m.v[5]          = u.y;
        m.v[6]          = f.y;
        m.v[8]          = r.z;
        m.v[9]          = u.z;
        m.v[10]         = f.z;
        m.v[12]         = -r.Dot(eye);
        m.v[13]         = -u.Dot(eye);
        m.v[14]         = -f.Dot(eye);
        return m;
    }

    Matrix4 MakePerspective(uint32_t width, uint32_t height, float nearZ, float farZ, float focal)
    {
        const float aspect = static_cast<float>(height) / static_cast<float>(width);
        return Matrix4{
            {focal * aspect, 0.f, 0.f, 0.f},
            {0.f, focal, 0.f, 0.f},
            {0.f, 0.f, farZ / (farZ - nearZ), 1.f},
            {0.f, 0.f, -nearZ * farZ / (farZ - nearZ), 0.f},
        };
    }

    void MaybeWritePpm(const char *filename, const ViewportReadback &readback)
    {
        const char *dir = std::getenv("SKY_WATER_TEST_ARTIFACT_DIR");
        if (!dir || !*dir)
            return;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        const auto    path = std::filesystem::path(dir) / filename;
        std::ofstream out(path, std::ios::binary);
        if (!out)
            return;
        out << "P6\n" << readback.extent.width << " " << readback.extent.height << "\n255\n";
        for (uint32_t y = 0; y < readback.extent.height; ++y) {
            for (uint32_t x = 0; x < readback.extent.width; ++x) {
                const size_t idx   = (static_cast<size_t>(y) * readback.extent.width + x) * 4u;
                const char   rgb[] = {static_cast<char>(readback.bytes[idx]),
                                      static_cast<char>(readback.bytes[idx + 1]),
                                      static_cast<char>(readback.bytes[idx + 2])};
                out.write(rgb, 3);
            }
        }
    }

    struct FrameMetrics {
        uint64_t sum     = 0;
        uint64_t nonZero = 0;
        uint64_t hash    = 14695981039346656037ull;
    };

    FrameMetrics AnalyzeFrame(const ViewportReadback &rb)
    {
        FrameMetrics m;
        for (size_t i = 0; i + 2u < rb.bytes.size(); i += 4u) {
            const uint32_t r = rb.bytes[i];
            const uint32_t g = rb.bytes[i + 1];
            const uint32_t b = rb.bytes[i + 2];
            m.sum += r + g + b;
            if (r + g + b > 15u)
                ++m.nonZero;
            m.hash ^= (r | (g << 8) | (b << 16));
            m.hash *= 1099511628211ull;
        }
        return m;
    }

    double MeanAbsRgbDiff(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b)
    {
        const size_t n = std::min(a.size(), b.size());
        if (n < 4u)
            return 0.0;
        uint64_t diffSum = 0;
        size_t   pixels  = 0;
        for (size_t i = 0; i + 2u < n; i += 4u) {
            diffSum += static_cast<uint64_t>(std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
            diffSum += static_cast<uint64_t>(std::abs(static_cast<int>(a[i + 1]) - static_cast<int>(b[i + 1])));
            diffSum += static_cast<uint64_t>(std::abs(static_cast<int>(a[i + 2]) - static_cast<int>(b[i + 2])));
            ++pixels;
        }
        return pixels > 0u ? static_cast<double>(diffSum) / static_cast<double>(pixels * 3u) : 0.0;
    }

    struct GpuTestHost {
        std::unique_ptr<IRendererProvider> provider;
        std::unique_ptr<IRenderer>         renderer;
        HostResourceSet                    retain;
        std::vector<RendererEvent>         events;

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

    bool InitGpuTestHost(GpuTestHost &outHost, uint64_t transientPoolBytes = 0u)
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
        if (transientPoolBytes != 0u)
            initInfo.transientPoolBytes = transientPoolBytes;
        outHost.provider          = CreateRendererProvider();
        if (!outHost.provider) {
            ADD_FAILURE() << "CreateRendererProvider returned null";
            return false;
        }
        auto created = outHost.provider->Create(initInfo);
        if (const auto *error = std::get_if<RendererError>(&created)) {
            ADD_FAILURE() << error->message;
            outHost.provider.reset();
            Instance::Destroy();
            return false;
        }
        outHost.renderer = std::move(std::get<std::unique_ptr<IRenderer>>(created));
        return true;
    }

    WaterMeshPatch MakeCustomRiverMesh()
    {
        WaterMeshPatch patch;
        const uint32_t nx = 16u;
        const uint32_t nz = 16u;
        patch.vertices.reserve((nx + 1u) * (nz + 1u));
        for (uint32_t iz = 0; iz <= nz; ++iz) {
            const float v = static_cast<float>(iz) / static_cast<float>(nz);
            const float z = -12.f + 24.f * v;
            const float xShift = std::sin(v * 3.14159265f) * 2.5f;
            for (uint32_t ix = 0; ix <= nx; ++ix) {
                const float u = static_cast<float>(ix) / static_cast<float>(nx);
                const float x = xShift - 4.f + 8.f * u;
                patch.vertices.push_back({{x, 0.f, z, u}, {0.f, 1.f, 0.f, v}});
            }
        }
        const uint32_t stride = nx + 1u;
        for (uint32_t iz = 0; iz < nz; ++iz) {
            for (uint32_t ix = 0; ix < nx; ++ix) {
                const uint32_t i0 = iz * stride + ix;
                const uint32_t i1 = i0 + 1u;
                const uint32_t i2 = i0 + stride;
                const uint32_t i3 = i2 + 1u;
                patch.indices.push_back(i0);
                patch.indices.push_back(i2);
                patch.indices.push_back(i1);
                patch.indices.push_back(i1);
                patch.indices.push_back(i2);
                patch.indices.push_back(i3);
            }
        }
        return patch;
    }

    RenderMeshDesc PublishHostQuad(IRenderer &renderer, HostResourceSet &retain, const Vector4 &tint, uint64_t seed)
    {
        const auto              info = renderer.GetInfo();
        const RenderResourceKey meshKey{Uuid::CreateWithSeed(seed), 1u, 1u};
        const RenderResourceKey matKey{Uuid::CreateWithSeed(seed + 1u), 1u, 1u};
        auto                    resHost = renderer.GetResourceHost();
        EXPECT_TRUE(resHost);
        auto matData                                               = HostMaterialData(info);
        matData.techniques.front().parameters.values.front().value = MakeShaderData(tint);
        matData.techniques.front().program.depth                   = {true, true, CompareOp::LESS_OR_EQUAL};
        auto meshProxy = PublishMesh(*resHost, meshKey, HostMeshGeometry(), retain);
        auto matProxy  = PublishMaterial(*resHost, matKey, std::move(matData), retain);
        return RenderMeshDesc{
            .mesh           = {meshKey, 1u},
            .material       = {matKey, 1u},
            .meshHandle     = meshProxy.GetHandle(),
            .materialHandle = matProxy.GetDefaultInstance().GetHandle(),
        };
    }

    RenderResourceKey PublishFlowMapTexture(IRenderer &renderer, HostResourceSet &retain)
    {
        const RenderResourceKey key{Uuid::CreateWithSeed(9001), 1u, 1u};
        DecodedTextureData      decoded;
        decoded.desc.imageType   = ImageType::IMAGE_2D;
        decoded.desc.format      = PixelFormat::RGBA8_UNORM;
        decoded.desc.extent      = {16u, 16u, 1u};
        decoded.desc.mipLevels   = 1u;
        decoded.desc.arrayLayers = 1u;
        decoded.desc.samples     = SampleCount::X1;
        decoded.desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
        decoded.desc.memory      = MemoryType::GPU_ONLY;
        DecodedImageMip mip;
        mip.mipLevel   = 0u;
        mip.arrayLayer = 0u;
        mip.extent     = {16u, 16u, 1u};
        mip.rowPitch   = 16u * 4u;
        mip.bytes.resize(16u * 16u * 4u);
        for (uint32_t y = 0; y < 16u; ++y) {
            const float v = static_cast<float>(y) / 15.f;
            for (uint32_t x = 0; x < 16u; ++x) {
                const float  u   = static_cast<float>(x) / 15.f;
                const float  fx  = std::clamp(0.5f + 0.35f * std::cos(v * 6.283185f), 0.f, 1.f);
                const float  fz  = std::clamp(0.75f + 0.2f * std::sin(u * 6.283185f), 0.f, 1.f);
                const size_t off = (static_cast<size_t>(y) * 16u + x) * 4u;
                mip.bytes[off + 0] = static_cast<uint8_t>(fx * 255.f);
                mip.bytes[off + 1] = static_cast<uint8_t>(fz * 255.f);
                mip.bytes[off + 2] = static_cast<uint8_t>(180);
                mip.bytes[off + 3] = 255u;
            }
        }
        decoded.mips.push_back(std::move(mip));
        auto resHost = renderer.GetResourceHost();
        EXPECT_TRUE(resHost);
        (void)PublishTexture(*resHost, key, std::move(decoded), retain);
        return key;
    }

    struct HeightmapCompareResult {
        size_t   totalPixels      = 0;
        size_t   mismatchedPixels = 0;
        uint32_t maxChannelDiff   = 0;
        double   meanAbsDiff      = 0.0;
    };

    HeightmapCompareResult CompareHeightmaps(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b)
    {
        HeightmapCompareResult r;
        const size_t           n = std::min(a.size(), b.size());
        uint64_t               diffSum = 0;
        for (size_t i = 0; i + 2u < n; i += 4u) {
            const uint32_t dr = static_cast<uint32_t>(std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
            const uint32_t dg = static_cast<uint32_t>(std::abs(static_cast<int>(a[i + 1]) - static_cast<int>(b[i + 1])));
            const uint32_t db = static_cast<uint32_t>(std::abs(static_cast<int>(a[i + 2]) - static_cast<int>(b[i + 2])));
            const uint32_t pm = std::max({dr, dg, db});
            if (pm > 0u)
                ++r.mismatchedPixels;
            r.maxChannelDiff = std::max(r.maxChannelDiff, pm);
            diffSum += dr + dg + db;
            ++r.totalPixels;
        }
        r.meanAbsDiff = r.totalPixels > 0u ? static_cast<double>(diffSum) / static_cast<double>(r.totalPixels * 3u) : 0.0;
        return r;
    }

    struct HeightmapStatsResult {
        uint32_t minR    = 255u;
        uint32_t maxR    = 0u;
        size_t   nonZero = 0;
    };

    HeightmapStatsResult ComputeHeightmapStats(const std::vector<uint8_t> &bytes)
    {
        HeightmapStatsResult s;
        for (size_t i = 0; i + 2u < bytes.size(); i += 4u) {
            const uint32_t r = bytes[i];
            s.minR           = std::min(s.minR, r);
            s.maxR           = std::max(s.maxR, r);
            if (r + bytes[i + 1] + bytes[i + 2] > 15u)
                ++s.nonZero;
        }
        return s;
    }

    struct OceanHeightmapRig {
        static constexpr uint32_t kWidth  = 256u;
        static constexpr uint32_t kHeight = 256u;

        GpuTestHost                         host;
        std::shared_ptr<WaterRenderFeature> feature;
        const ShaderResources              *resources   = nullptr;
        uint64_t                            sequence    = 1u;
        bool                                initialized = false;

        bool Init()
        {
            if (!InitGpuTestHost(host))
                return false;
            const auto info = host.renderer->GetInfo();
            resources       = &WaterNativeTestEnvironment::Instance()->Resources(info.backend);
            feature         = std::make_shared<WaterRenderFeature>(*resources);
            return true;
        }

        bool RenderHeightmap(WaterRenderFrame frame, std::vector<uint8_t> &outBytes)
        {
            const auto info = host.renderer->GetInfo();
            frame.compositeShading.debugView                  = WaterDebugView::WATER_DEPTH;
            frame.compositeShading.refraction.clarityDistance = 6.0f;
            for (uint32_t i = 0; i < frame.drawCount; ++i) {
                frame.draws[i].shading.debugView                  = WaterDebugView::WATER_DEPTH;
                frame.draws[i].shading.refraction.clarityDistance = 6.0f;
            }
            auto encoded = EncodeWaterFrame(frame, {0, 1});
            if (const auto *err = std::get_if<RendererError>(&encoded)) {
                ADD_FAILURE() << err->message;
                return false;
            }

            host.events.clear();
            auto packet          = std::make_unique<FramePacket>();
            packet->sequence     = sequence++;
            packet->timeSeconds  = frame.wavePhaseSeconds;
            packet->deltaSeconds = 0.016f;
            if (!initialized) {
                ViewportDesc viewport;
                viewport.extent = {kWidth, kHeight};
                viewport.format = PixelFormat::RGBA8_UNORM;

                const Vector3 eyePos{0.f, 55.f, 0.f};
                ViewDesc camera;
                camera.scene          = {0, 1};
                camera.output         = {0, 1};
                camera.depthMode      = RenderDepthMode::FORWARD;
                camera.cameraPosition = eyePos;
                camera.view           = MakeLookAtView(eyePos, {0.f, 0.f, 0.f}, {0.f, 0.f, 1.f});
                camera.projection     = MakePerspective(kWidth, kHeight, 0.5f, 500.f, 1.7320508f);

                const RenderMeshDesc seabedDesc = PublishHostQuad(*host.renderer, host.retain, {0.35f, 0.35f, 0.35f, 1.f}, 9101u);

                Transform seabedTrs;
                seabedTrs.translation = {0.f, -3.f, 0.f};
                seabedTrs.scale       = {250.f, 250.f, 1.f};
                seabedTrs.rotation    = Quaternion(1.57079632679f, Vector3{1.f, 0.f, 0.f});

                packet->commands = {
                    CreateScene{{0, 1}, {}},
                    CreateViewport{{0, 1}, viewport},
                    CreateView{{0, 1}, camera},
                    CreateRenderEntity{{{0, 1}, {0, 1}}, seabedTrs.ToMatrix(), {}, seabedDesc},
                };
                if (RegisterScenePass(*packet, {63, 1}, *resources)) {
                    ADD_FAILURE() << "RegisterScenePass failed";
                    return false;
                }
                packet->featureCommands.push_back(RegisterSceneExtension{{13, 1}, {63, 1}, feature});
                initialized = true;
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
                ADD_FAILURE() << "Timed out waiting for heightmap readback";
                return false;
            }
            if (const auto *failure = host.FindFailure()) {
                ADD_FAILURE() << failure->error.message;
                return false;
            }
            const auto *rb = host.FindReadback({0, 1});
            if (!rb || rb->bytes.size() != static_cast<size_t>(kWidth) * kHeight * 4u) {
                ADD_FAILURE() << "Invalid heightmap readback size";
                return false;
            }
            outBytes = rb->bytes;
            return true;
        }

        void Shutdown()
        {
            host.Shutdown();
        }
    };

    void AttachOceanBody(WaterSession &session, const Uuid &oceanId, std::unique_ptr<IWaterWaveSimulator> sim, const OceanBodyParams &params)
    {
        const InfiniteOceanMeshSettings geomSettings{512.f, 4u, 16u, 2.0f, false};
        std::array<SyncedWaterBodyInput, 1> bodies = {{
            {oceanId, 1u, std::make_unique<OceanWaterBody>(oceanId, params, std::move(sim), std::make_unique<InfiniteOceanGeometry>(geomSettings))},
        }};
        session.SyncBodies(bodies);
    }

    bool BuildFrameFromSession(const WaterSession &session, WaterRenderFrame &out)
    {
        const auto snap = session.AcquireSnapshot();
        if (!snap)
            return false;
        const auto err = snap->BuildRenderFrame(nullptr, out);
        if (err) {
            ADD_FAILURE() << err->message;
            return false;
        }
        return true;
    }

    void ExpectExactHeightmapMatch(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b, const char *label)
    {
        const auto cmp = CompareHeightmaps(a, b);
        EXPECT_EQ(cmp.mismatchedPixels, 0u) << label << " maxDiff=" << cmp.maxChannelDiff << " meanDiff=" << cmp.meanAbsDiff;
        EXPECT_EQ(cmp.maxChannelDiff, 0u) << label;
    }

    const char *GetSyncDumpDir()
    {
        const char *dir = std::getenv("WATER_SYNC_DUMP_DIR");
        return (dir != nullptr && dir[0] != '\0') ? dir : nullptr;
    }

    bool WriteRawRgba(const std::filesystem::path &path, const std::vector<uint8_t> &bytes)
    {
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            ADD_FAILURE() << "Failed to open raw dump file: " << path.string();
            return false;
        }
        ofs.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!ofs.good()) {
            ADD_FAILURE() << "Failed to write raw dump file: " << path.string();
            return false;
        }
        return true;
    }

    void RecordSyncDiffTimeline(OceanHeightmapRig &rig, const char *scenarioName, WaterSession &server, WaterSession &clientA,
                                WaterSession &clientB, const Uuid &oceanId, bool enableLateImpulse)
    {
        const char *baseDir = GetSyncDumpDir();
        if (!baseDir)
            return;

        const std::filesystem::path scenarioDir = std::filesystem::path(baseDir) / scenarioName;
        std::error_code             ec;
        std::filesystem::create_directories(scenarioDir, ec);
        ASSERT_FALSE(ec) << "Failed to create dump directory: " << scenarioDir.string() << " (" << ec.message() << ")";

        const std::filesystem::path metaPath = scenarioDir / "meta.tsv";
        std::ofstream               meta(metaPath, std::ios::trunc);
        ASSERT_TRUE(meta.is_open()) << "Failed to open meta file: " << metaPath.string();
        meta << "frame\ttime\tphase\tevent\tmisSA\tmaxSA\tmeanSA\tmisSB\tmaxSB\tmeanSB\tmisAB\tmaxAB\tmeanAB\n";

        constexpr uint32_t kTotalFrames     = 90u;
        constexpr uint32_t kSyncFrame       = 30u;
        constexpr uint32_t kLateSpawnFrame  = 50u;
        constexpr uint32_t kLateArriveFrame = 60u;

        WaterCommand impLate;
        bool         latePending = false;

        for (uint32_t frame = 0u; frame < kTotalFrames; ++frame) {
            const char *phase = "UNSYNCED";
            const char *event = "Divergent initial states";

            if (frame == kSyncFrame) {
                WaterSessionSyncState sync;
                ASSERT_FALSE(server.ExportSyncState(sync));
                ASSERT_TRUE(sync.capability.syncable);
                ASSERT_FALSE(sync.capability.hasTimeIntegration);
                ASSERT_FALSE(clientA.ApplySyncState(sync));
                ASSERT_FALSE(clientB.ApplySyncState(sync));
                phase = "SYNCED";
                event = "ExportSyncState -> ApplySyncState";
            } else if (frame > kSyncFrame) {
                phase = "SYNCED";
                event = enableLateImpulse && frame > kLateArriveFrame ? "Lockstep converged (0 diff)" : "Lockstep (dt: 1/16, 1/32, 1/64s)";
            }

            if (enableLateImpulse && frame == kLateSpawnFrame) {
                const auto snap = server.AcquireSnapshot();
                ASSERT_NE(snap, nullptr);
                impLate                                 = WaterCommand{};
                impLate.type                            = WaterCommandType::APPLY_WAVE_DISTURBANCE;
                impLate.targetBodyId                    = oceanId;
                impLate.disturbance.originXZ            = Vector2{-3.f, 5.f};
                impLate.disturbance.amplitude           = 1.35f;
                impLate.disturbance.radius              = 6.0f;
                impLate.disturbance.dispersionSpeed     = 4.2f;
                impLate.disturbance.lifetimeSeconds     = 5.0f;
                impLate.disturbance.spawnWavePhaseSeconds = snap->wavePhaseSeconds;
                ASSERT_TRUE(std::holds_alternative<uint64_t>(server.Enqueue(impLate)));
                ASSERT_TRUE(std::holds_alternative<uint64_t>(clientA.Enqueue(impLate)));
                ASSERT_FALSE(server.Advance(0.0, false));
                ASSERT_FALSE(clientA.Advance(0.0, false));
                latePending = true;
                phase       = "LATE_IMPULSE";
                event       = "Impulse spawned on S & A (delayed on B)";
            } else if (enableLateImpulse && frame > kLateSpawnFrame && frame < kLateArriveFrame) {
                phase = "LATE_IMPULSE";
                event = "Client B lagging (+0.625s pending)";
            } else if (enableLateImpulse && frame == kLateArriveFrame && latePending) {
                ASSERT_TRUE(std::holds_alternative<uint64_t>(clientB.Enqueue(impLate)));
                ASSERT_FALSE(clientB.Advance(0.0, false));
                latePending = false;
                phase       = "SYNCED";
                event       = "Late impulse arrived on B (reconstructed)";
            }

            WaterRenderFrame srvFrame, cliAFrame, cliBFrame;
            ASSERT_TRUE(BuildFrameFromSession(server, srvFrame));
            ASSERT_TRUE(BuildFrameFromSession(clientA, cliAFrame));
            ASSERT_TRUE(BuildFrameFromSession(clientB, cliBFrame));

            std::vector<uint8_t> srvBytes, cliABytes, cliBBytes;
            ASSERT_TRUE(rig.RenderHeightmap(srvFrame, srvBytes));
            ASSERT_TRUE(rig.RenderHeightmap(cliAFrame, cliABytes));
            ASSERT_TRUE(rig.RenderHeightmap(cliBFrame, cliBBytes));

            const auto cmpSA = CompareHeightmaps(srvBytes, cliABytes);
            const auto cmpSB = CompareHeightmaps(srvBytes, cliBBytes);
            const auto cmpAB = CompareHeightmaps(cliABytes, cliBBytes);

            char fileBuf[64];
            std::snprintf(fileBuf, sizeof(fileBuf), "frame_%03u_srv.raw", frame);
            ASSERT_TRUE(WriteRawRgba(scenarioDir / fileBuf, srvBytes));
            std::snprintf(fileBuf, sizeof(fileBuf), "frame_%03u_clia.raw", frame);
            ASSERT_TRUE(WriteRawRgba(scenarioDir / fileBuf, cliABytes));
            std::snprintf(fileBuf, sizeof(fileBuf), "frame_%03u_clib.raw", frame);
            ASSERT_TRUE(WriteRawRgba(scenarioDir / fileBuf, cliBBytes));

            char rowBuf[512];
            std::snprintf(rowBuf, sizeof(rowBuf), "%u\t%.4f\t%s\t%s\t%zu\t%u\t%.4f\t%zu\t%u\t%.4f\t%zu\t%u\t%.4f\n", frame,
                          srvFrame.wavePhaseSeconds, phase, event, cmpSA.mismatchedPixels, cmpSA.maxChannelDiff, cmpSA.meanAbsDiff,
                          cmpSB.mismatchedPixels, cmpSB.maxChannelDiff, cmpSB.meanAbsDiff, cmpAB.mismatchedPixels, cmpAB.maxChannelDiff,
                          cmpAB.meanAbsDiff);
            meta << rowBuf;

            if (frame >= kSyncFrame) {
                EXPECT_EQ(cmpSA.mismatchedPixels, 0u) << scenarioName << " frame=" << frame << " S-A mismatch";
                const bool inLateWindow = enableLateImpulse && frame >= kLateSpawnFrame && frame < kLateArriveFrame;
                if (!inLateWindow) {
                    EXPECT_EQ(cmpSB.mismatchedPixels, 0u) << scenarioName << " frame=" << frame << " S-B mismatch";
                    EXPECT_EQ(cmpAB.mismatchedPixels, 0u) << scenarioName << " frame=" << frame << " A-B mismatch";
                } else if (frame == kLateSpawnFrame + 5u) {
                    EXPECT_GT(cmpSB.mismatchedPixels, 500u) << scenarioName << " frame=" << frame << " expected visible late-impulse diff";
                }
            }

            if (frame + 1u < kTotalFrames) {
                if (frame < kSyncFrame) {
                    ASSERT_FALSE(server.Advance(0.0625));
                    ASSERT_FALSE(clientA.Advance(0.0625));
                    ASSERT_FALSE(clientB.Advance(0.0625));
                } else {
                    ASSERT_FALSE(server.Advance(0.0625));
                    for (int s = 0; s < 2; ++s)
                        ASSERT_FALSE(clientA.Advance(0.03125));
                    for (int s = 0; s < 4; ++s)
                        ASSERT_FALSE(clientB.Advance(0.015625));
                }
            }
        }
        std::fprintf(stderr, "[WaterNativeSyncDump] %s: captured %u frames -> %s\n", scenarioName, kTotalFrames, scenarioDir.string().c_str());
    }
} // namespace

TEST(WaterPrograms, AllWaterShadersCompileAcrossBackends)
{
    ASSERT_NE(WaterNativeTestEnvironment::Instance(), nullptr);
    struct Entry {
        const char *path;
        const char *fragment;
        const char *compute;
    };
    const std::array<Entry, 12> entries = {{
        {"water/WaterSceneCopy.slang", "FSMain", nullptr},
        {"water/WaterDepth.slang", "FSMain", nullptr},
        {"water/WaterSurface.slang", "FSMain", nullptr},
        {"water/WaterSurface.slang", "FSReactive", nullptr},
        {"water/WaterFftHorizontal.slang", nullptr, "CSInitSpectrum"},
        {"water/WaterFftHorizontal.slang", nullptr, "CSMain"},
        {"water/WaterFftVertical.slang", nullptr, "CSMain"},
        {"water/WaterFftMip.slang", nullptr, "CSMain"},
        {"water/WaterHiZ.slang", nullptr, "CSBuildBase"},
        {"water/WaterHiZ.slang", nullptr, "CSMipChain"},
        {"water/WaterMeshletCull.slang", nullptr, "CSInit"},
        {"water/WaterMeshletCull.slang", nullptr, "CSMain"},
    }};
#if defined(_WIN32)
    constexpr std::array kShaderBackends = {API::VULKAN, API::DX12, API::METAL};
#else
    constexpr std::array kShaderBackends = {API::VULKAN, API::METAL};
#endif
    for (const API backend : kShaderBackends) {
        SCOPED_TRACE(static_cast<uint32_t>(backend));
        const auto &resources = WaterNativeTestEnvironment::Instance()->Resources(backend);
        for (const auto &e : entries) {
            SCOPED_TRACE(std::string(e.path) + ":" + (e.compute ? e.compute : e.fragment));
            ShaderTechnique tech;
            if (e.compute) {
                tech.compute = {.relativePath = e.path, .entry = e.compute};
            } else {
                tech.vertex   = {.relativePath = e.path, .entry = "VSMain"};
                tech.fragment = {.relativePath = e.path, .entry = e.fragment};
            }
            const auto compiled = CompileShaderTechnique(resources, backend, tech);
            ASSERT_TRUE(std::holds_alternative<RenderTechniqueData>(compiled)) << std::get<RendererError>(compiled).message;
            const auto &program = std::get<RenderTechniqueData>(compiled);
            if (e.compute) {
                EXPECT_TRUE(program.compute);
            } else {
                EXPECT_TRUE(program.vertex && program.fragment);
            }
        }
    }
}

TEST(WaterNative, RendersMultiBodyOpticalWaterAndAllDebugViewsOnGpu)
{
    ASSERT_NE(WaterNativeTestEnvironment::Instance(), nullptr);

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

    auto provider = CreateRendererProvider();
    ASSERT_NE(provider, nullptr);
    auto created = provider->Create(initInfo);
    if (const auto *error = std::get_if<RendererError>(&created))
        FAIL() << error->message;
    auto renderer = std::move(std::get<std::unique_ptr<IRenderer>>(created));

    std::vector<RendererEvent> events;
    auto pumpUntil = [&](auto predicate) -> bool {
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
    };
    auto findReadback = [&](ViewportId id) -> const ViewportReadback * {
        for (const auto &ev : events) {
            if (const auto *rb = std::get_if<ViewportReadback>(&ev); rb && rb->viewport == id)
                return rb;
        }
        return nullptr;
    };
    auto findFailure = [&]() -> const RendererFailure * {
        for (const auto &ev : events) {
            if (const auto *err = std::get_if<RendererFailure>(&ev))
                return err;
        }
        return nullptr;
    };

    const auto          info      = renderer->GetInfo();
    const auto         &resources = WaterNativeTestEnvironment::Instance()->Resources(info.backend);
    constexpr uint32_t  kWidth    = 512u;
    constexpr uint32_t  kHeight   = 320u;

    ViewDesc camera;
    camera.scene          = {0, 1};
    camera.output         = {0, 1};
    camera.depthMode      = RenderDepthMode::FORWARD;
    camera.cameraPosition = {0.f, 10.f, -24.f};
    camera.view           = MakeLookAtView(camera.cameraPosition, {0.f, 0.f, 12.f}, {0.f, 1.f, 0.f});
    camera.projection     = MakePerspective(kWidth, kHeight, 0.2f, 2000.f, 1.7320508f);

    ViewportDesc viewport;
    viewport.extent = {kWidth, kHeight};
    viewport.format = PixelFormat::RGBA8_UNORM;

    // Build all 4 water bodies once.
    OceanBodyParams oceanParams;
    oceanParams.seaLevel                     = 0.f;
    oceanParams.bedElevation                 = -30.f;
    oceanParams.wavelet.enabled              = true;
    oceanParams.procedural.current           = {true, {0.8f, 0.25f}, 0.05f};
    oceanParams.procedural.whirlpool         = {true, {4.f, 10.f}, 10.f, 1.5f, 5.f, 1.8f};
    oceanParams.procedural.breakingWave      = {true, 0.45f, 0.25f, 0.6f};
    oceanParams.procedural.shoreline.enabled = true;
    auto oceanSim = std::make_unique<CompositeWaveSimulator>();
    GerstnerWaveConfig gerstner;
    gerstner.waveCount = 2;
    gerstner.waves[0]  = {18.f, 0.35f, 0.45f, 0.4f, 1.f, 0.f};
    gerstner.waves[1]  = {7.5f, 0.14f, 0.35f, -0.7f, 1.15f, 0.6f};
    oceanSim->AddSimulator(std::make_unique<GerstnerWaveSimulator>(gerstner));
    auto wpSim = std::make_unique<WaveParticleSimulator>();
    WaveDisturbance imp;
    imp.originXZ        = {-4.f, 6.f};
    imp.amplitude       = 0.45f;
    imp.radius          = 5.f;
    imp.dispersionSpeed = 2.f;
    wpSim->ApplyDisturbance(imp);
    oceanSim->AddSimulator(std::move(wpSim));
    auto oceanGeom = std::make_unique<InfiniteOceanGeometry>(InfiniteOceanMeshSettings{1024.f, 6u, 16u, 2.5f, true});

    Transform riverTrs;
    riverTrs.translation = {-14.f, 1.5f, 12.f};
    RiverBodyParams riverParams;
    riverParams.surfaceElevation = 0.f;
    riverParams.channelDepth     = 4.f;
    riverParams.flowVelocity     = {2.5f, 0.f};
    riverParams.flowMapStrength  = 0.7f;
    riverParams.customMeshAsset  = Uuid::CreateWithSeed(9002);
    riverParams.flowMapAsset     = Uuid::CreateWithSeed(9001);
    riverParams.modelMatrix      = riverTrs.ToMatrix();

    LakeBodyParams lakeParams;
    lakeParams.surfaceElevation = 0.8f;
    lakeParams.boundsMin        = {8.f, -8.f, 6.f};
    lakeParams.boundsMax        = {20.f, 8.f, 18.f};

    Transform wfTrs;
    wfTrs.translation = {14.f, 0.f, 20.f};
    WaterfallBodyParams wfParams;
    wfParams.topElevation = 7.f;
    wfParams.dropHeight   = 7.f;
    wfParams.flowSpeed    = 8.f;
    wfParams.modelMatrix  = wfTrs.ToMatrix();

    HostResourceSet          retain;
    const auto customRiverMesh = std::make_shared<const WaterMeshPatch>(MakeCustomRiverMesh());
    const RenderResourceKey  flowKey         = PublishFlowMapTexture(*renderer, retain);

    auto oceanFeature = std::make_shared<WaterRenderFeature>(resources);

    // Prepare seabed / emerging island opaque geometry and directional sun light.
    const RenderMeshDesc islandMeshDesc = PublishHostQuad(*renderer, retain, {0.62f, 0.50f, 0.34f, 1.f}, 9201u);

    Transform islandTrs;
    islandTrs.translation = {0.f, -0.4f, 12.f};
    islandTrs.scale       = {6.f, 6.f, 1.f};
    islandTrs.rotation    = Quaternion(0.65f, Vector3{1.f, 0.f, 0.f});

    RenderLightDesc sunLight;
    sunLight.kind      = RenderLightKind::DIRECTIONAL;
    sunLight.direction = NormalizeVec({-0.4f, -0.7f, 0.5f});
    sunLight.color     = {1.f, 0.95f, 0.86f};
    sunLight.intensity = 3.2f;

    const std::array<std::pair<WaterDebugView, const char *>, 13> passes = {{
        {WaterDebugView::NONE, "water_native_beauty.ppm"},
        {WaterDebugView::WATER_DEPTH, "water_native_depth.ppm"},
        {WaterDebugView::SURFACE_NORMAL, nullptr},
        {WaterDebugView::FLOW_VELOCITY, "water_native_flow.ppm"},
        {WaterDebugView::FOAM_MASK, nullptr},
        {WaterDebugView::QUADTREE_LOD, "water_native_quadtree_lod.ppm"},
        {WaterDebugView::WIREFRAME, nullptr},
        {WaterDebugView::OCTREE_SPATIAL, nullptr},
        {WaterDebugView::WAVE_VELOCITY, nullptr},
        {WaterDebugView::WAVE_ENERGY, nullptr},
        {WaterDebugView::WAVE_PARTICLES, nullptr},
        {WaterDebugView::FFT_CASCADES, nullptr},
        {WaterDebugView::ANOMALY_PATCHES, nullptr},
    }};

    std::vector<uint64_t> checksums;
    for (size_t idx = 0; idx < passes.size(); ++idx) {
        events.clear();
        const WaterDebugView debugMode = passes[idx].first;

        WaterShadingSettings shading;
        shading.debugView = debugMode;

        OceanWaterBody     ocean(Uuid::Create(), oceanParams, oceanSim->Clone(), oceanGeom->Clone(), shading);
        RiverWaterBody     river(Uuid::Create(), riverParams, std::make_unique<WaveParticleSimulator>(),
                             std::make_unique<CustomMeshGeometry>(), shading);
        LakeWaterBody      lake(Uuid::Create(), lakeParams, std::make_unique<WaveParticleSimulator>(),
                           std::make_unique<SimpleMeshGeometry>(), shading);
        WaterfallWaterBody waterfall(Uuid::Create(), wfParams, std::make_unique<WaveParticleSimulator>(),
                                     std::make_unique<SimpleMeshGeometry>(), shading);
        ocean.Step(0.25, 2.5);
        river.Step(0.25, 2.5);
        lake.Step(0.25, 2.5);
        waterfall.Step(0.25, 2.5);

        WaterSnapshot snapshot;
        snapshot.wavePhaseSeconds = 2.5;
        snapshot.bodies           = {ocean.CaptureSurface(), river.CaptureSurface(), lake.CaptureSurface(), waterfall.CaptureSurface()};

        WaterRenderFrame waterFrame;
        ASSERT_FALSE(snapshot.BuildRenderFrame(nullptr, waterFrame));
        waterFrame.compositeShading.debugView = debugMode;

        std::array<WaterEncodedDrawExtras, 4> extras{};
        for (uint32_t d = 0; d < waterFrame.drawCount; ++d) {
            if (waterFrame.draws[d].bodyType == WaterBodyType::RIVER) {
                extras[d].flowResourceIndex = 0u;
                extras[d].customMesh        = customRiverMesh;
            }
        }
        auto waterPayloadRes = EncodeWaterFrame(waterFrame, {0, 1}, std::span<const WaterEncodedDrawExtras>(extras.data(), waterFrame.drawCount));
        ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(waterPayloadRes));
        auto waterPayload = std::get<FrameExtensionPayload>(std::move(waterPayloadRes));
        waterPayload.resources.push_back(flowKey);

        auto packet       = std::make_unique<FramePacket>();
        packet->sequence  = idx + 1u;
        packet->timeSeconds = 2.5 + 0.1 * static_cast<double>(idx);
        packet->deltaSeconds = 0.016f;
        if (idx == 0u) {
            packet->commands = {
                CreateScene{{0, 1}, {}},
                CreateViewport{{0, 1}, viewport},
                CreateView{{0, 1}, camera},
                CreateRenderEntity{{{0, 1}, {0, 1}}, islandTrs.ToMatrix(), {}, islandMeshDesc},
                CreateRenderEntity{{{0, 1}, {0, 2}}, RenderIdentityMatrix(), {}, std::nullopt, nullptr, sunLight},
            };
            ASSERT_FALSE(RegisterScenePass(*packet, {63, 1}, resources));
            packet->featureCommands.push_back(RegisterSceneExtension{{13, 1}, {63, 1}, oceanFeature});
        }
        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), {0, 1},
                                                    {.hdr                = 1u,
                                                     .toneMap            = RenderToneMapMode::ACES_FITTED,
                                                     .environmentEnabled = 0u}));
        packet->extensions.push_back(std::move(waterPayload));
        packet->readbacks.push_back({0, 1});

        const auto submit = renderer->TrySubmit(packet);
        ASSERT_EQ(submit.status, PacketSubmitStatus::ACCEPTED) << submit.error.message;
        ASSERT_TRUE(pumpUntil([&] {
            return findFailure() != nullptr || findReadback({0, 1}) != nullptr;
        })) << "Timed out waiting for WaterNative pass " << idx;

        if (const auto *failure = findFailure())
            FAIL() << failure->error.message;
        const auto *rb = findReadback({0, 1});
        ASSERT_NE(rb, nullptr);
        ASSERT_EQ(rb->extent.width, kWidth);
        ASSERT_EQ(rb->extent.height, kHeight);
        ASSERT_EQ(rb->bytes.size(), static_cast<size_t>(kWidth) * kHeight * 4u);

        if (passes[idx].second != nullptr)
            MaybeWritePpm(passes[idx].second, *rb);

        uint64_t sum      = 0;
        uint64_t nonZero  = 0;
        uint64_t hash     = 14695981039346656037ull;
        for (size_t i = 0; i < rb->bytes.size(); i += 4u) {
            const uint32_t r = rb->bytes[i];
            const uint32_t g = rb->bytes[i + 1];
            const uint32_t b = rb->bytes[i + 2];
            sum += r + g + b;
            if (r + g + b > 15u)
                ++nonZero;
            hash ^= (r | (g << 8) | (b << 16));
            hash *= 1099511628211ull;
        }
        const uint64_t minLitPixels = (debugMode == WaterDebugView::FOAM_MASK) ? 500u : (kWidth * kHeight) / 4u;
        EXPECT_GT(nonZero, minLitPixels) << "Too few lit pixels for debugMode=" << static_cast<uint32_t>(debugMode);
        EXPECT_GT(sum, 0u);
        checksums.push_back(hash);
    }

    // Beauty pass and debug views must produce distinct rendered images.
    for (size_t i = 1; i < checksums.size(); ++i)
        EXPECT_NE(checksums[i], checksums[0]) << "Debug view " << i << " matched beauty pass";

    events.clear();
    renderer->RequestShutdown();
    EXPECT_TRUE(pumpUntil([&] {
        return std::any_of(events.begin(), events.end(), [](const auto &e) { return std::holds_alternative<RendererStopped>(e); });
    }));
    retain.Clear();
    renderer.reset();
    provider.reset();
    Instance::Destroy();
}

TEST(WaterNative, RendersAllDiagnosticDebugViewsOnGpu)
{
    ASSERT_NE(WaterNativeTestEnvironment::Instance(), nullptr);
    GpuTestHost host;
    ASSERT_TRUE(InitGpuTestHost(host));

    const auto          info      = host.renderer->GetInfo();
    const auto         &resources = WaterNativeTestEnvironment::Instance()->Resources(info.backend);
    constexpr uint32_t  kWidth    = 512u;
    constexpr uint32_t  kHeight   = 384u;

    auto feature = std::make_shared<WaterRenderFeature>(resources);

    GerstnerWaveConfig gCfg;
    gCfg.waveCount = 4u;
    gCfg.waves[0]  = {38.f, 0.55f, 0.45f, 0.25f, 1.0f, 0.0f};
    gCfg.waves[1]  = {18.f, 0.30f, 0.38f, -0.75f, 1.1f, 0.8f};
    gCfg.waves[2]  = {9.5f, 0.16f, 0.30f, 1.35f, 1.2f, 1.7f};
    gCfg.waves[3]  = {4.8f, 0.08f, 0.25f, -2.0f, 1.3f, 2.5f};

    auto oceanSim = std::make_unique<CompositeWaveSimulator>();
    oceanSim->AddSimulator(std::make_unique<GerstnerWaveSimulator>(gCfg));
    auto wpSim = std::make_unique<WaveParticleSimulator>();
    ASSERT_FALSE(wpSim->ApplyDisturbance({{-5.f, 12.f}, {1.f, 0.f}, 1.35f, 6.0f, 4.0f, 8.0f, 0.8}));
    ASSERT_FALSE(wpSim->ApplyDisturbance({{7.f, 16.f}, {-0.6f, 0.8f}, -1.10f, 5.5f, 3.6f, 8.0f, 1.2}));
    ASSERT_FALSE(wpSim->ApplyDisturbance({{0.f, 24.f}, {0.4f, -0.9f}, 1.20f, 6.5f, 4.2f, 8.0f, 1.5}));
    oceanSim->AddSimulator(std::move(wpSim));

    OceanBodyParams oceanParams;
    oceanParams.seaLevel                                = 0.f;
    oceanParams.bedElevation                            = -12.f;
    oceanParams.procedural.current.enabled              = true;
    oceanParams.procedural.current.velocity             = {1.4f, 0.6f};
    oceanParams.procedural.current.swirlScale           = 0.35f;
    oceanParams.procedural.breakingWave.enabled         = true;
    oceanParams.procedural.breakingWave.crestThreshold  = 0.45f;
    oceanParams.procedural.breakingWave.forwardRoll     = 0.25f;
    oceanParams.procedural.whirlpool.enabled            = true;
    oceanParams.procedural.whirlpool.centerXZ           = {14.f, 22.f};
    oceanParams.procedural.whirlpool.outerRadius        = 10.f;
    oceanParams.procedural.whirlpool.coreRadius         = 2.0f;
    oceanParams.procedural.whirlpool.drawdownDepth      = 1.2f;
    oceanParams.procedural.whirlpool.tangentialSpeed    = 4.5f;

    const InfiniteOceanMeshSettings oceanGeomSettings{256.f, 4u, 16u, 1.8f, false};
    auto                            oceanGeom = std::make_unique<InfiniteOceanGeometry>(oceanGeomSettings);

    const char *galleryEnv = std::getenv("WATER_DEBUG_GALLERY_DIR");
    const bool  dumpGallery = galleryEnv != nullptr && galleryEnv[0] != '\0';
    std::filesystem::path galleryDir;
    if (dumpGallery) {
        galleryDir = std::filesystem::path(galleryEnv);
        std::error_code ec;
        std::filesystem::create_directories(galleryDir, ec);
        ASSERT_FALSE(ec) << ec.message();
    }

    constexpr std::array<WaterDebugView, 13> allModes = {{
        WaterDebugView::NONE,
        WaterDebugView::WATER_DEPTH,
        WaterDebugView::SURFACE_NORMAL,
        WaterDebugView::FLOW_VELOCITY,
        WaterDebugView::FOAM_MASK,
        WaterDebugView::QUADTREE_LOD,
        WaterDebugView::WIREFRAME,
        WaterDebugView::OCTREE_SPATIAL,
        WaterDebugView::WAVE_VELOCITY,
        WaterDebugView::WAVE_ENERGY,
        WaterDebugView::WAVE_PARTICLES,
        WaterDebugView::FFT_CASCADES,
        WaterDebugView::ANOMALY_PATCHES,
    }};

    const RenderMeshDesc islandDesc = PublishHostQuad(*host.renderer, host.retain, {0.48f, 0.44f, 0.36f, 1.f}, 9301u);
    Transform            islandTrs;
    islandTrs.translation = {-12.f, -0.5f, 18.f};
    islandTrs.scale       = {9.f, 9.f, 1.f};
    islandTrs.rotation    = Quaternion(0.65f, Vector3{1.f, 0.f, 0.f});

    RenderLightDesc sunLight;
    sunLight.kind      = RenderLightKind::DIRECTIONAL;
    sunLight.direction = NormalizeVec({-0.4f, -0.7f, 0.5f});
    sunLight.color     = {1.f, 0.95f, 0.86f};
    sunLight.intensity = 3.2f;

    std::vector<uint64_t>             hashes;
    std::vector<std::vector<uint8_t>> images;
    hashes.reserve(allModes.size());
    images.reserve(allModes.size());

    for (size_t idx = 0; idx < allModes.size(); ++idx) {
        const WaterDebugView mode = allModes[idx];
        WaterShadingSettings shading;
        shading.debugView = mode;

        OceanWaterBody ocean(Uuid::Create(), oceanParams, oceanSim->Clone(), oceanGeom->Clone(), shading);
        ocean.Step(0.05, 2.6);

        WaterSnapshot snapshot;
        snapshot.wavePhaseSeconds = 2.6;
        snapshot.state.wind       = {7.5f, 0.f, 3.0f};
        snapshot.bodies           = {ocean.CaptureSurface()};

        WaterRenderFrame waterFrame;
        ASSERT_FALSE(snapshot.BuildRenderFrame(nullptr, waterFrame));
        waterFrame.compositeShading.debugView = mode;
        for (uint32_t i = 0; i < waterFrame.drawCount; ++i)
            waterFrame.draws[i].shading.debugView = mode;

        auto encoded = EncodeWaterFrame(waterFrame, {0, 1});
        ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(encoded));

        host.events.clear();
        auto packet          = std::make_unique<FramePacket>();
        packet->sequence     = idx + 1u;
        packet->timeSeconds  = 2.6;
        packet->deltaSeconds = 0.016f;
        if (idx == 0u) {
            ViewportDesc viewport;
            viewport.extent = {kWidth, kHeight};
            viewport.format = PixelFormat::RGBA8_UNORM;

            const Vector3 eyePos{0.f, 18.f, -12.f};
            ViewDesc      camera;
            camera.scene          = {0, 1};
            camera.output         = {0, 1};
            camera.depthMode      = RenderDepthMode::FORWARD;
            camera.cameraPosition = eyePos;
            camera.view           = MakeLookAtView(eyePos, {0.f, 0.f, 18.f}, {0.f, 1.f, 0.f});
            camera.projection     = MakePerspective(kWidth, kHeight, 0.5f, 500.f, 1.7320508f);

            packet->commands = {
                CreateScene{{0, 1}, {}},
                CreateViewport{{0, 1}, viewport},
                CreateView{{0, 1}, camera},
                CreateRenderEntity{{{0, 1}, {0, 1}}, islandTrs.ToMatrix(), {}, islandDesc},
                CreateRenderEntity{{{0, 1}, {0, 2}}, RenderIdentityMatrix(), {}, std::nullopt, nullptr, sunLight},
            };
            ASSERT_FALSE(RegisterScenePass(*packet, {63, 1}, resources));
            packet->featureCommands.push_back(RegisterSceneExtension{{13, 1}, {63, 1}, feature});
        }
        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), {0, 1},
                                                    {.hdr                = 1u,
                                                     .toneMap            = RenderToneMapMode::ACES_FITTED,
                                                     .environmentEnabled = 0u}));
        packet->extensions.push_back(std::get<FrameExtensionPayload>(std::move(encoded)));
        packet->readbacks.push_back({0, 1});

        const auto submit = host.renderer->TrySubmit(packet);
        ASSERT_EQ(submit.status, PacketSubmitStatus::ACCEPTED) << submit.error.message;
        ASSERT_TRUE(host.PumpUntil([&] { return host.FindFailure() != nullptr || host.FindReadback({0, 1}) != nullptr; }))
            << "Timed out waiting for debug view " << WaterDebugViewLabel(mode);
        if (const auto *failure = host.FindFailure())
            FAIL() << failure->error.message;
        const auto *rb = host.FindReadback({0, 1});
        ASSERT_NE(rb, nullptr);
        ASSERT_EQ(rb->bytes.size(), static_cast<size_t>(kWidth) * kHeight * 4u);

        uint64_t nonZero = 0;
        uint64_t hash    = 14695981039346656037ull;
        for (size_t p = 0; p < rb->bytes.size(); p += 4u) {
            const uint32_t r = rb->bytes[p];
            const uint32_t g = rb->bytes[p + 1];
            const uint32_t b = rb->bytes[p + 2];
            if (r + g + b > 15u)
                ++nonZero;
            hash ^= (r | (g << 8) | (b << 16));
            hash *= 1099511628211ull;
        }
        const uint64_t minLit = (mode == WaterDebugView::FOAM_MASK) ? 500u : (kWidth * kHeight) / 5u;
        EXPECT_GT(nonZero, minLit) << "Too few lit pixels for " << WaterDebugViewLabel(mode);
        hashes.push_back(hash);
        images.push_back(rb->bytes);

        if (dumpGallery) {
            char nameBuf[64];
            std::snprintf(nameBuf, sizeof(nameBuf), "view_%02u.raw", static_cast<uint32_t>(mode));
            ASSERT_TRUE(WriteRawRgba(galleryDir / nameBuf, rb->bytes));
        }
    }

    // Every new diagnostic view (6..11) must be pairwise distinct from beauty and from one another.
    for (size_t i = 6u; i < allModes.size(); ++i) {
        EXPECT_NE(hashes[i], hashes[0]) << WaterDebugViewLabel(allModes[i]) << " matched beauty";
        for (size_t j = i + 1u; j < allModes.size(); ++j) {
            const auto cmp = CompareHeightmaps(images[i], images[j]);
            EXPECT_GT(cmp.mismatchedPixels, 500u)
                << WaterDebugViewLabel(allModes[i]) << " too similar to " << WaterDebugViewLabel(allModes[j]);
        }
    }
    host.Shutdown();
}

TEST(WaterNative, DynamicMultiFrameAnimationAndCameraOrbitOnGpu)
{
    ASSERT_NE(WaterNativeTestEnvironment::Instance(), nullptr);
    GpuTestHost host;
    ASSERT_TRUE(InitGpuTestHost(host));

    const auto          info      = host.renderer->GetInfo();
    const auto         &resources = WaterNativeTestEnvironment::Instance()->Resources(info.backend);
    constexpr uint32_t  kWidth    = 512u;
    constexpr uint32_t  kHeight   = 320u;

    ViewDesc camera;
    camera.scene          = {0, 1};
    camera.output         = {0, 1};
    camera.depthMode      = RenderDepthMode::FORWARD;
    camera.cameraPosition = {0.f, 9.f, -22.f};
    camera.view           = MakeLookAtView(camera.cameraPosition, {0.f, 0.f, 10.f}, {0.f, 1.f, 0.f});
    camera.projection     = MakePerspective(kWidth, kHeight, 0.2f, 2000.f, 1.7320508f);

    ViewportDesc viewport;
    viewport.extent = {kWidth, kHeight};
    viewport.format = PixelFormat::RGBA8_UNORM;
    auto oceanFeature = std::make_shared<WaterRenderFeature>(resources);

    RenderLightDesc sunLight;
    sunLight.kind      = RenderLightKind::DIRECTIONAL;
    sunLight.direction = NormalizeVec({-0.4f, -0.7f, 0.5f});
    sunLight.color     = {1.f, 0.95f, 0.86f};
    sunLight.intensity = 3.2f;

    OceanBodyParams oceanParams;
    oceanParams.seaLevel                     = 0.f;
    oceanParams.bedElevation                 = -30.f;
    oceanParams.wavelet.enabled              = true;
    oceanParams.procedural.breakingWave      = {true, 0.5f, 0.25f, 0.7f};
    oceanParams.procedural.whirlpool         = {true, {4.f, 10.f}, 9.f, 1.5f, 5.f, 1.8f};
    GerstnerWaveConfig gerstner;
    gerstner.waveCount = 2;
    gerstner.waves[0]  = {18.f, 0.42f, 0.45f, 0.4f, 1.f, 0.f};
    gerstner.waves[1]  = {8.f, 0.18f, 0.35f, -0.7f, 1.15f, 0.6f};
    auto oceanSim = std::make_unique<CompositeWaveSimulator>();
    oceanSim->AddSimulator(std::make_unique<GerstnerWaveSimulator>(gerstner));
    oceanSim->AddSimulator(std::make_unique<WaveParticleSimulator>());
    OceanWaterBody ocean(Uuid::Create(), oceanParams, std::move(oceanSim),
                         std::make_unique<InfiniteOceanGeometry>(InfiniteOceanMeshSettings{1024.f, 6u, 16u, 2.5f, true}));

    std::vector<uint8_t> previousBytes;
    uint32_t             sequence = 1u;
    for (int f = 0; f < 5; ++f) {
        host.events.clear();
        if (f == 2) {
            WaveDisturbance imp;
            imp.originXZ        = {0.f, 6.f};
            imp.amplitude       = 0.6f;
            imp.radius          = 6.f;
            imp.dispersionSpeed = 3.f;
            ocean.ApplyDisturbance(imp);
        }
        const double t = static_cast<double>(f) * 0.4;
        ocean.Step(0.4, t);

        WaterSnapshot snapshot;
        snapshot.wavePhaseSeconds = t;
        snapshot.bodies           = {ocean.CaptureSurface()};
        WaterRenderFrame waterFrame;
        ASSERT_FALSE(snapshot.BuildRenderFrame(nullptr, waterFrame));
        auto waterPayloadRes = EncodeWaterFrame(waterFrame, {0, 1});
        ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(waterPayloadRes));

        auto packet          = std::make_unique<FramePacket>();
        packet->sequence     = sequence++;
        packet->timeSeconds  = t;
        packet->deltaSeconds = 0.4f;
        if (f == 0) {
            packet->commands = {
                CreateScene{{0, 1}, {}},
                CreateViewport{{0, 1}, viewport},
                CreateView{{0, 1}, camera},
                CreateRenderEntity{{{0, 1}, {0, 1}}, RenderIdentityMatrix(), {}, std::nullopt, nullptr, sunLight},
            };
            ASSERT_FALSE(RegisterScenePass(*packet, {63, 1}, resources));
            packet->featureCommands.push_back(RegisterSceneExtension{{13, 1}, {63, 1}, oceanFeature});
        }
        packet->extensions.push_back(
            SceneViewInput(Name("aurora.scene"), {0, 1}, {.hdr = 1u, .toneMap = RenderToneMapMode::ACES_FITTED, .environmentEnabled = 0u}));
        packet->extensions.push_back(std::get<FrameExtensionPayload>(std::move(waterPayloadRes)));
        packet->readbacks.push_back({0, 1});

        ASSERT_EQ(host.renderer->TrySubmit(packet).status, PacketSubmitStatus::ACCEPTED);
        ASSERT_TRUE(host.PumpUntil([&] { return host.FindFailure() != nullptr || host.FindReadback({0, 1}) != nullptr; }));
        if (const auto *failure = host.FindFailure())
            FAIL() << failure->error.message;
        const auto *rb = host.FindReadback({0, 1});
        ASSERT_NE(rb, nullptr);
        const auto metrics = AnalyzeFrame(*rb);
        EXPECT_GT(metrics.nonZero, (kWidth * kHeight) / 4u);
        if (!previousBytes.empty()) {
            const double diff = MeanAbsRgbDiff(previousBytes, rb->bytes);
            EXPECT_GT(diff, 0.3) << "Animated frame " << f << " stayed too static vs frame " << (f - 1);
        }
        previousBytes = rb->bytes;
    }

    // Orbit camera in QUADTREE_LOD view and assert LOD distribution changes visibly.
    std::vector<uint8_t> closeLodBytes;
    const std::array<Vector3, 2> orbitPositions{{{0.f, 5.f, -16.f}, {0.f, 26.f, -52.f}}};
    for (size_t c = 0; c < orbitPositions.size(); ++c) {
        host.events.clear();
        camera.cameraPosition = orbitPositions[c];
        camera.view           = MakeLookAtView(camera.cameraPosition, {0.f, 0.f, 6.f}, {0.f, 1.f, 0.f});
        WaterSnapshot snapshot;
        snapshot.wavePhaseSeconds = 1.6;
        snapshot.bodies           = {ocean.CaptureSurface()};
        WaterRenderFrame waterFrame;
        ASSERT_FALSE(snapshot.BuildRenderFrame(nullptr, waterFrame));
        waterFrame.compositeShading.debugView = WaterDebugView::QUADTREE_LOD;
        auto waterPayloadRes                  = EncodeWaterFrame(waterFrame, {0, 1});
        ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(waterPayloadRes));

        auto packet          = std::make_unique<FramePacket>();
        packet->sequence     = sequence++;
        packet->timeSeconds  = 2.0 + static_cast<double>(c);
        packet->deltaSeconds = 0.1f;
        packet->commands     = {UpdateView{{0, 1}, camera, static_cast<uint64_t>(c + 1u)}};
        packet->extensions.push_back(
            SceneViewInput(Name("aurora.scene"), {0, 1}, {.hdr = 1u, .toneMap = RenderToneMapMode::ACES_FITTED, .environmentEnabled = 0u}));
        packet->extensions.push_back(std::get<FrameExtensionPayload>(std::move(waterPayloadRes)));
        packet->readbacks.push_back({0, 1});

        ASSERT_EQ(host.renderer->TrySubmit(packet).status, PacketSubmitStatus::ACCEPTED);
        ASSERT_TRUE(host.PumpUntil([&] { return host.FindFailure() != nullptr || host.FindReadback({0, 1}) != nullptr; }));
        if (const auto *failure = host.FindFailure())
            FAIL() << failure->error.message;
        const auto *rb = host.FindReadback({0, 1});
        ASSERT_NE(rb, nullptr);
        if (c == 0u) {
            closeLodBytes = rb->bytes;
        } else {
            EXPECT_GT(MeanAbsRgbDiff(closeLodBytes, rb->bytes), 2.0);
        }
    }

    host.Shutdown();
}

TEST(WaterNative, PerScenarioIsolatedWaterBodiesOnGpu)
{
    ASSERT_NE(WaterNativeTestEnvironment::Instance(), nullptr);
    GpuTestHost host;
    ASSERT_TRUE(InitGpuTestHost(host));

    const auto          info      = host.renderer->GetInfo();
    const auto         &resources = WaterNativeTestEnvironment::Instance()->Resources(info.backend);
    constexpr uint32_t  kWidth    = 512u;
    constexpr uint32_t  kHeight   = 320u;

    ViewDesc camera;
    camera.scene          = {0, 1};
    camera.output         = {0, 1};
    camera.depthMode      = RenderDepthMode::FORWARD;
    camera.cameraPosition = {0.f, 10.f, -24.f};
    camera.view           = MakeLookAtView(camera.cameraPosition, {0.f, 0.f, 8.f}, {0.f, 1.f, 0.f});
    camera.projection     = MakePerspective(kWidth, kHeight, 0.2f, 2000.f, 1.7320508f);
    ViewportDesc viewport;
    viewport.extent = {kWidth, kHeight};
    viewport.format = PixelFormat::RGBA8_UNORM;
    auto oceanFeature = std::make_shared<WaterRenderFeature>(resources);

    RenderLightDesc sunLight;
    sunLight.kind      = RenderLightKind::DIRECTIONAL;
    sunLight.direction = NormalizeVec({-0.4f, -0.7f, 0.5f});
    sunLight.color     = {1.f, 0.95f, 0.86f};
    sunLight.intensity = 3.2f;

    const auto              customRiverMesh = std::make_shared<const WaterMeshPatch>(MakeCustomRiverMesh());
    const RenderResourceKey flowKey         = PublishFlowMapTexture(*host.renderer, host.retain);

    OceanBodyParams oceanParams;
    GerstnerWaveConfig gerstner;
    gerstner.waveCount = 2;
    gerstner.waves[0]  = {18.f, 0.35f, 0.45f, 0.4f, 1.f, 0.f};
    gerstner.waves[1]  = {8.f, 0.14f, 0.35f, -0.7f, 1.15f, 0.6f};
    OceanWaterBody ocean(Uuid::Create(), oceanParams, std::make_unique<GerstnerWaveSimulator>(gerstner),
                         std::make_unique<InfiniteOceanGeometry>(InfiniteOceanMeshSettings{1024.f, 6u, 16u, 2.5f, true}));

    RiverBodyParams riverParams;
    riverParams.flowVelocity    = {0.f, 2.5f};
    riverParams.flowMapStrength = 0.9f;
    riverParams.customMeshAsset = Uuid::CreateWithSeed(9002);
    riverParams.flowMapAsset    = Uuid::CreateWithSeed(9001);
    RiverWaterBody river(Uuid::Create(), riverParams, std::make_unique<WaveParticleSimulator>(), std::make_unique<CustomMeshGeometry>());

    LakeBodyParams lakeParams;
    lakeParams.surfaceElevation = 0.5f;
    lakeParams.boundsMin        = {-12.f, -8.f, -8.f};
    lakeParams.boundsMax        = {12.f, 8.f, 14.f};
    LakeWaterBody lake(Uuid::Create(), lakeParams, std::make_unique<WaveParticleSimulator>(), std::make_unique<SimpleMeshGeometry>());

    Transform wfTrs;
    wfTrs.translation = {0.f, 0.f, 10.f};
    WaterfallBodyParams wfParams;
    wfParams.topElevation = 7.f;
    wfParams.dropHeight   = 7.f;
    wfParams.flowSpeed    = 8.f;
    wfParams.modelMatrix  = wfTrs.ToMatrix();
    WaterfallWaterBody waterfall(Uuid::Create(), wfParams, std::make_unique<WaveParticleSimulator>(), std::make_unique<SimpleMeshGeometry>());

    ocean.Step(0.5, 1.0);
    river.Step(0.5, 1.0);
    lake.Step(0.5, 1.0);
    waterfall.Step(0.5, 1.0);

    std::array<uint64_t, 3> scenarioHashes{};
    for (int s = 0; s < 3; ++s) {
        host.events.clear();
        WaterSnapshot snapshot;
        snapshot.wavePhaseSeconds = 1.0;
        if (s == 0)
            snapshot.bodies = {ocean.CaptureSurface()};
        else if (s == 1)
            snapshot.bodies = {river.CaptureSurface()};
        else
            snapshot.bodies = {lake.CaptureSurface(), waterfall.CaptureSurface()};

        WaterRenderFrame waterFrame;
        ASSERT_FALSE(snapshot.BuildRenderFrame(nullptr, waterFrame));
        std::array<WaterEncodedDrawExtras, 2> extras{};
        if (s == 1) {
            extras[0].flowResourceIndex = 0u;
            extras[0].customMesh        = customRiverMesh;
        }
        auto waterPayloadRes =
            EncodeWaterFrame(waterFrame, {0, 1}, std::span<const WaterEncodedDrawExtras>(extras.data(), waterFrame.drawCount));
        ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(waterPayloadRes));
        auto waterPayload = std::get<FrameExtensionPayload>(std::move(waterPayloadRes));
        if (s == 1)
            waterPayload.resources.push_back(flowKey);

        auto packet          = std::make_unique<FramePacket>();
        packet->sequence     = static_cast<uint32_t>(s + 1);
        packet->timeSeconds  = 1.0 + s * 0.1;
        packet->deltaSeconds = 0.016f;
        if (s == 0) {
            packet->commands = {
                CreateScene{{0, 1}, {}},
                CreateViewport{{0, 1}, viewport},
                CreateView{{0, 1}, camera},
                CreateRenderEntity{{{0, 1}, {0, 1}}, RenderIdentityMatrix(), {}, std::nullopt, nullptr, sunLight},
            };
            ASSERT_FALSE(RegisterScenePass(*packet, {63, 1}, resources));
            packet->featureCommands.push_back(RegisterSceneExtension{{13, 1}, {63, 1}, oceanFeature});
        }
        packet->extensions.push_back(
            SceneViewInput(Name("aurora.scene"), {0, 1}, {.hdr = 1u, .toneMap = RenderToneMapMode::ACES_FITTED, .environmentEnabled = 0u}));
        packet->extensions.push_back(std::move(waterPayload));
        packet->readbacks.push_back({0, 1});

        ASSERT_EQ(host.renderer->TrySubmit(packet).status, PacketSubmitStatus::ACCEPTED);
        ASSERT_TRUE(host.PumpUntil([&] { return host.FindFailure() != nullptr || host.FindReadback({0, 1}) != nullptr; }));
        if (const auto *failure = host.FindFailure())
            FAIL() << failure->error.message;
        const auto *rb = host.FindReadback({0, 1});
        ASSERT_NE(rb, nullptr);
        const auto     metrics = AnalyzeFrame(*rb);
        const uint64_t minLit  = (s == 0) ? (kWidth * kHeight) / 4u : 4000u;
        EXPECT_GT(metrics.nonZero, minLit) << "Scenario " << s << " rendered too dark";
        scenarioHashes[s] = metrics.hash;
    }
    EXPECT_NE(scenarioHashes[0], scenarioHashes[1]);
    EXPECT_NE(scenarioHashes[0], scenarioHashes[2]);
    EXPECT_NE(scenarioHashes[1], scenarioHashes[2]);

    host.Shutdown();
}

TEST(WaterNative, HighDetailOceanGpuBenchmark1440p)
{
    ASSERT_NE(WaterNativeTestEnvironment::Instance(), nullptr);
    GpuTestHost host;
    // Desktop non-TBDR 2560x1440 HDR + 4 water G-buffer targets across 2 inflight frames needs >256 MiB.
    ASSERT_TRUE(InitGpuTestHost(host, 512ull * 1024 * 1024));

    const auto         info      = host.renderer->GetInfo();
    const auto        &resources = WaterNativeTestEnvironment::Instance()->Resources(info.backend);
    constexpr uint32_t kWidth    = 2560u;
    constexpr uint32_t kHeight   = 1440u;

    ViewDesc camera;
    camera.scene          = {0, 1};
    camera.output         = {0, 1};
    camera.depthMode      = RenderDepthMode::FORWARD;
    camera.cameraPosition = {0.f, 12.f, -34.f};
    camera.view           = MakeLookAtView(camera.cameraPosition, {0.f, 0.f, 24.f}, {0.f, 1.f, 0.f});
    camera.projection     = MakePerspective(kWidth, kHeight, 0.2f, 2000.f, 1.7320508f);

    ViewportDesc viewport;
    viewport.extent = {kWidth, kHeight};
    viewport.format = PixelFormat::RGBA8_UNORM;

    auto                 oceanFeature   = std::make_shared<WaterRenderFeature>(resources);
    const auto           flowKey        = PublishFlowMapTexture(*host.renderer, host.retain);
    (void)flowKey;
    const RenderMeshDesc islandMeshDesc = PublishHostQuad(*host.renderer, host.retain, {0.62f, 0.50f, 0.34f, 1.f}, 9401u);

    Transform islandTrs;
    islandTrs.translation = {0.f, -0.4f, 12.f};
    islandTrs.scale       = {6.f, 6.f, 1.f};
    islandTrs.rotation    = Quaternion(0.65f, Vector3{1.f, 0.f, 0.f});

    RenderLightDesc sunLight;
    sunLight.kind      = RenderLightKind::DIRECTIONAL;
    sunLight.direction = NormalizeVec({-0.4f, -0.7f, 0.5f});
    sunLight.color     = {1.f, 0.95f, 0.86f};
    sunLight.intensity = 3.2f;

    OceanBodyParams oceanParams;
    GerstnerWaveConfig gerstner;
    gerstner.waveCount = 4;
    gerstner.waves[0]  = {28.f, 0.55f, 0.45f, 0.35f, 1.0f, 0.0f};
    gerstner.waves[1]  = {14.f, 0.28f, 0.38f, -0.55f, 1.1f, 0.7f};
    gerstner.waves[2]  = {7.5f, 0.14f, 0.32f, 1.15f, 1.25f, 1.4f};
    gerstner.waves[3]  = {4.2f, 0.08f, 0.25f, -1.65f, 1.35f, 2.2f};

    OceanWaterBody ocean(Uuid::Create(), oceanParams, std::make_unique<GerstnerWaveSimulator>(gerstner),
                         std::make_unique<InfiniteOceanGeometry>(InfiniteOceanMeshSettings{2048.f, 7u, 32u, 2.2f, true}));

    const auto hasFrameCompleted = [&](uint64_t seq) -> const FrameCompleted * {
        for (const RendererEvent &ev : host.events) {
            if (const auto *done = std::get_if<FrameCompleted>(&ev); done && done->sequence == seq)
                return done;
        }
        return nullptr;
    };
    const auto pumpYield = [&](const std::function<bool()> &predicate) -> bool {
        const auto deadline = std::chrono::steady_clock::now() + 30s;
        while (std::chrono::steady_clock::now() < deadline) {
            std::array<RendererEvent, 32> batch;
            const size_t                  count = host.renderer->PollEvents(batch);
            for (size_t i = 0; i < count; ++i)
                host.events.push_back(std::move(batch[i]));
            if (predicate())
                return true;
            std::this_thread::yield();
        }
        return false;
    };

    enum class BenchMode { NONE, DEBUG_LOD, DEBUG_NORMAL, OCEAN_NO_SSR, FULL_OCEAN };
    uint64_t            sequence    = 1u;
    bool                initialized = false;
    FrameGraphTelemetry lastWaterTelemetry{};

    auto makePacket = [&](BenchMode mode, uint64_t seq, double t, bool withReadback) {
        auto packet          = std::make_unique<FramePacket>();
        packet->sequence     = seq;
        packet->timeSeconds  = t;
        packet->deltaSeconds = 0.016f;
        if (!initialized) {
            initialized      = true;
            packet->commands = {
                CreateScene{{0, 1}, {}},
                CreateViewport{{0, 1}, viewport},
                CreateView{{0, 1}, camera},
                CreateRenderEntity{{{0, 1}, {0, 1}}, islandTrs.ToMatrix(), {}, islandMeshDesc},
                CreateRenderEntity{{{0, 1}, {0, 2}}, RenderIdentityMatrix(), {}, std::nullopt, nullptr, sunLight},
            };
            EXPECT_FALSE(RegisterScenePass(*packet, {63, 1}, resources).has_value());
            packet->featureCommands.push_back(RegisterSceneExtension{{13, 1}, {63, 1}, oceanFeature});
        }
        packet->extensions.push_back(
            SceneViewInput(Name("aurora.scene"), {0, 1}, {.hdr = 1u, .toneMap = RenderToneMapMode::ACES_FITTED, .environmentEnabled = 0u}));
        if (mode != BenchMode::NONE) {
            ocean.Step(0.016, t);
            WaterSnapshot snapshot;
            snapshot.wavePhaseSeconds = t;
            snapshot.bodies           = {ocean.CaptureSurface()};
            WaterRenderFrame wf;
            EXPECT_FALSE(snapshot.BuildRenderFrame(nullptr, wf).has_value());
            if (mode == BenchMode::DEBUG_LOD) {
                wf.compositeShading.debugView = WaterDebugView::QUADTREE_LOD;
            } else if (mode == BenchMode::DEBUG_NORMAL) {
                wf.compositeShading.debugView = WaterDebugView::SURFACE_NORMAL;
            } else if (mode == BenchMode::OCEAN_NO_SSR) {
                wf.compositeShading.reflection.ssrIntensity = 0.f;
                for (uint32_t i = 0; i < wf.drawCount; ++i)
                    wf.draws[i].shading.reflection.ssrIntensity = 0.f;
            }
            auto encoded = EncodeWaterFrame(wf, {0, 1});
            EXPECT_TRUE(std::holds_alternative<FrameExtensionPayload>(encoded));
            packet->extensions.push_back(std::get<FrameExtensionPayload>(std::move(encoded)));
        }
        if (withReadback)
            packet->readbacks.push_back({0, 1});
        return packet;
    };

    auto runBench = [&](BenchMode mode, int warmupFrames, int measureFrames, bool verifyLastReadback) -> double {
        const uint32_t maxInflight = std::clamp(info.inflightFrames, 1u, 2u);
        for (int i = 0; i < warmupFrames; ++i) {
            host.events.clear();
            const uint64_t seq    = sequence++;
            auto           packet = makePacket(mode, seq, 1.0 + static_cast<double>(seq) * 0.016, false);
            EXPECT_EQ(host.renderer->TrySubmit(packet).status, PacketSubmitStatus::ACCEPTED);
            EXPECT_TRUE(pumpYield([&] { return host.FindFailure() != nullptr || hasFrameCompleted(seq) != nullptr; }));
        }

        host.events.clear();
        std::vector<uint64_t> pending;
        pending.reserve(maxInflight);
        const auto tStart = std::chrono::steady_clock::now();
        for (int i = 0; i < measureFrames; ++i) {
            if (pending.size() >= maxInflight) {
                const uint64_t waitSeq = pending.front();
                EXPECT_TRUE(pumpYield([&] { return host.FindFailure() != nullptr || hasFrameCompleted(waitSeq) != nullptr; }));
                if (const auto *done = hasFrameCompleted(waitSeq)) {
                    if (mode == BenchMode::FULL_OCEAN)
                        lastWaterTelemetry = done->telemetry;
                }
                pending.erase(pending.begin());
            }
            const uint64_t seq          = sequence++;
            const bool     wantReadback = verifyLastReadback && (i + 1 == measureFrames);
            auto           packet       = makePacket(mode, seq, 2.0 + static_cast<double>(seq) * 0.016, wantReadback);
            while (true) {
                const auto submit = host.renderer->TrySubmit(packet);
                if (submit.status == PacketSubmitStatus::ACCEPTED)
                    break;
                EXPECT_TRUE(submit.status == PacketSubmitStatus::BUSY) << submit.error.message;
                if (submit.status != PacketSubmitStatus::BUSY)
                    break;
                pumpYield([&] { return !pending.empty() && hasFrameCompleted(pending.front()) != nullptr; });
            }
            pending.push_back(seq);
            if (const auto *failure = host.FindFailure()) {
                ADD_FAILURE() << failure->error.message;
                break;
            }
        }
        for (const uint64_t waitSeq : pending) {
            EXPECT_TRUE(pumpYield([&] { return host.FindFailure() != nullptr || hasFrameCompleted(waitSeq) != nullptr; }));
            if (const auto *done = hasFrameCompleted(waitSeq)) {
                if (mode == BenchMode::FULL_OCEAN)
                    lastWaterTelemetry = done->telemetry;
            }
        }
        const double totalMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tStart).count();
        if (verifyLastReadback) {
            EXPECT_TRUE(pumpYield([&] { return host.FindFailure() != nullptr || host.FindReadback({0, 1}) != nullptr; }));
            const auto *rb = host.FindReadback({0, 1});
            EXPECT_NE(rb, nullptr);
            if (rb)
                EXPECT_GT(AnalyzeFrame(*rb).nonZero, (kWidth * kHeight) / 4u);
        }
        return totalMs / static_cast<double>(measureFrames);
    };

    const double baseMs        = runBench(BenchMode::NONE, 8, 40, false);
    const double debugLodMs    = runBench(BenchMode::DEBUG_LOD, 8, 40, false);
    const double debugNormalMs = runBench(BenchMode::DEBUG_NORMAL, 8, 40, false);
    const double noSsrMs       = runBench(BenchMode::OCEAN_NO_SSR, 8, 40, false);
    const double waterMs       = runBench(BenchMode::FULL_OCEAN, 8, 40, true);
    const double deltaMs       = waterMs - baseMs;
    std::fprintf(stderr,
                 "[WaterNativeGpuBench 2560x1440 Metal] no_water=%.3f debug_lod=%.3f (+%.3f) debug_norm=%.3f (+%.3f) "
                 "no_ssr=%.3f (+%.3f) full_ocean=%.3f water_delta=%.3f ms "
                 "(mergedRP=%u mergedSub=%u memoryless=%u savedKB=%.0f elidedStores=%u transientMB=%.1f)\n",
                 baseMs, debugLodMs, debugLodMs - baseMs, debugNormalMs, debugNormalMs - debugLodMs, noSsrMs,
                 noSsrMs - debugNormalMs, waterMs, deltaMs, lastWaterTelemetry.mergedRenderPasses,
                 lastWaterTelemetry.mergedSubpasses, lastWaterTelemetry.memorylessImages,
                 static_cast<double>(lastWaterTelemetry.memorylessSavedBytes) / 1024.0, lastWaterTelemetry.elidedStoreOps,
                 static_cast<double>(lastWaterTelemetry.transientPhysicalBytes) / (1024.0 * 1024.0));
    EXPECT_GT(waterMs, 0.0);
    if (info.backend == API::METAL) {
        EXPECT_GE(lastWaterTelemetry.mergedRenderPasses, 1u);
        EXPECT_GE(lastWaterTelemetry.memorylessImages, 4u);
        EXPECT_GE(lastWaterTelemetry.elidedStoreOps, 3u);
    }

    host.Shutdown();
}

TEST(WaterNative, FftOceanNonPeriodicAndAnimatedOnGpu)
{
    ASSERT_NE(WaterNativeTestEnvironment::Instance(), nullptr);
    GpuTestHost host;
    ASSERT_TRUE(InitGpuTestHost(host));
    const auto info      = host.renderer->GetInfo();
    const auto &resources = WaterNativeTestEnvironment::Instance()->Resources(info.backend);

    constexpr uint32_t kWidth  = 512u;
    constexpr uint32_t kHeight = 512u;
    ViewportDesc viewport;
    viewport.extent = {kWidth, kHeight};
    viewport.format = PixelFormat::RGBA8_UNORM;

    const Vector3 eyePos{0.f, 85.f, -120.f};
    ViewDesc camera;
    camera.scene          = {0, 1};
    camera.output         = {0, 1};
    camera.depthMode      = RenderDepthMode::FORWARD;
    camera.cameraPosition = eyePos;
    camera.view           = MakeLookAtView(eyePos, {0.f, 0.f, 120.f}, {0.f, 1.f, 0.f});
    camera.projection     = MakePerspective(kWidth, kHeight, 0.5f, 2500.f, 1.7320508f);

    RenderLightDesc sunLight;
    sunLight.kind      = RenderLightKind::DIRECTIONAL;
    sunLight.direction = NormalizeVec({-0.45f, -0.62f, 0.64f});
    sunLight.color     = {1.f, 0.96f, 0.88f};
    sunLight.intensity = 3.2f;

    auto oceanFeature = std::make_shared<WaterRenderFeature>(resources);
    auto makeOceanFrame = [](double phaseSec, WaterDebugView debugView) {
        WaterRenderFrame frame;
        frame.enabled          = true;
        frame.drawCount        = 1u;
        frame.wavePhaseSeconds = phaseSec;
        frame.wind             = {8.5f, 0.f, 3.2f};
        frame.compositeShading.debugView = debugView;
        auto &draw                       = frame.draws[0];
        draw.bodyType                    = WaterBodyType::OCEAN;
        draw.baseElevation               = 0.f;
        draw.bedElevation                = -60.f;
        draw.geometry.type               = WaterGeometryType::INFINITE_OCEAN_MESH;
        draw.geometry.extentX            = 2048.f;
        draw.geometry.extentZ            = 2048.f;
        draw.geometry.lodLevels          = 5u;
        draw.geometry.subdivX            = 16u;
        draw.geometry.subdivZ            = 16u;
        draw.geometry.lodSplitRatio      = 2.2f;
        draw.geometry.followCamera       = true;
        draw.shading                     = frame.compositeShading;
        draw.gerstner.waveCount          = 4u;
        draw.gerstner.waves[0]           = {48.f, 0.55f, 0.42f, 0.25f, 1.0f, 0.0f};
        draw.gerstner.waves[1]           = {24.f, 0.30f, 0.36f, -0.75f, 1.0f, 0.7f};
        draw.gerstner.waves[2]           = {11.f, 0.16f, 0.30f, 1.40f, 1.0f, 1.9f};
        draw.gerstner.waves[3]           = {5.f, 0.08f, 0.26f, -2.10f, 1.0f, 3.1f};
        return frame;
    };

    const std::array<std::pair<double, WaterDebugView>, 4> stages = {{
        {1.0, WaterDebugView::NONE},
        {2.6, WaterDebugView::NONE},
        {2.6, WaterDebugView::SURFACE_NORMAL},
        {2.6, WaterDebugView::FOAM_MASK},
    }};
    std::array<std::vector<uint8_t>, 4> captures;

    for (size_t i = 0; i < stages.size(); ++i) {
        host.events.clear();
        auto encoded = EncodeWaterFrame(makeOceanFrame(stages[i].first, stages[i].second), {0, 1});
        ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(encoded));
        auto packet         = std::make_unique<FramePacket>();
        packet->sequence    = i + 1u;
        packet->timeSeconds = stages[i].first;
        packet->deltaSeconds = 0.016f;
        if (i == 0u) {
            packet->commands = {
                CreateScene{{0, 1}, {}},
                CreateViewport{{0, 1}, viewport},
                CreateView{{0, 1}, camera},
                CreateRenderEntity{{{0, 1}, {0, 2}}, RenderIdentityMatrix(), {}, std::nullopt, nullptr, sunLight},
            };
            ASSERT_FALSE(RegisterScenePass(*packet, {63, 1}, resources));
            packet->featureCommands.push_back(RegisterSceneExtension{{13, 1}, {63, 1}, oceanFeature});
        }
        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), {0, 1},
                                                    {.hdr                = 1u,
                                                     .toneMap            = RenderToneMapMode::ACES_FITTED,
                                                     .environmentEnabled = 0u}));
        packet->extensions.push_back(std::get<FrameExtensionPayload>(std::move(encoded)));
        packet->readbacks.push_back({0, 1});
        ASSERT_EQ(host.renderer->TrySubmit(packet).status, PacketSubmitStatus::ACCEPTED);
        ASSERT_TRUE(host.PumpUntil([&] { return host.FindFailure() != nullptr || host.FindReadback({0, 1}) != nullptr; }));
        if (const auto *failure = host.FindFailure())
            FAIL() << failure->error.message;
        const auto *rb = host.FindReadback({0, 1});
        ASSERT_NE(rb, nullptr);
        captures[i] = rb->bytes;
    }

    const double animDiff = MeanAbsRgbDiff(captures[0], captures[1]);
    EXPECT_GT(animDiff, 2.0) << "FFT ocean should animate cleanly between t=1.0 and t=2.6";

    uint64_t normVar = 0;
    uint64_t foamLit = 0;
    uint64_t rMin = 255, rMax = 0, bMin = 255, bMax = 0;
    for (uint32_t y = kHeight / 3u; y < kHeight; ++y) {
        for (uint32_t x = 0u; x < kWidth; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kWidth + x) * 4u;
            const uint32_t r = captures[2][idx];
            const uint32_t b = captures[2][idx + 2];
            rMin = std::min<uint64_t>(rMin, r);
            rMax = std::max<uint64_t>(rMax, r);
            bMin = std::min<uint64_t>(bMin, b);
            bMax = std::max<uint64_t>(bMax, b);
            if (x > 0u) {
                const size_t prev = idx - 4u;
                normVar += std::abs(static_cast<int>(captures[2][idx]) - static_cast<int>(captures[2][prev]));
            }
            if (captures[3][idx] + captures[3][idx + 1] + captures[3][idx + 2] > 60u)
                ++foamLit;
        }
    }
    EXPECT_GT(rMax - rMin, 15u);
    EXPECT_GT(bMax - bMin, 15u);
    EXPECT_GT(normVar, 10000u);
    EXPECT_GT(foamLit, 100u) << "FFT Jacobian folding should produce crest foam pixels";
    EXPECT_LT(foamLit, (kWidth * kHeight) / 3u) << "FFT whitecaps should stay confined to wave crests";

    // Check elevated ocean normal strip for absence of sharp periodic tiling spikes.
    double maxCorr = 0.0;
    const uint32_t rowStart = kHeight / 2u;
    const uint32_t rowEnd   = (kHeight * 3u) / 4u;
    std::vector<double> lum(static_cast<size_t>(rowEnd - rowStart) * kWidth, 0.0);
    double mean = 0.0;
    for (uint32_t y = rowStart; y < rowEnd; ++y) {
        for (uint32_t x = 0u; x < kWidth; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kWidth + x) * 4u;
            const double val = static_cast<double>(captures[2][idx]) * 0.5 + static_cast<double>(captures[2][idx + 2]) * 0.5;
            lum[static_cast<size_t>(y - rowStart) * kWidth + x] = val;
            mean += val;
        }
    }
    mean /= static_cast<double>(lum.size());
    double denom = 0.0;
    for (double &v : lum) {
        v -= mean;
        denom += v * v;
    }
    if (denom > 1e-6) {
        for (uint32_t shift = 64u; shift <= 256u; shift += 16u) {
            double num = 0.0;
            for (uint32_t y = 0u; y < rowEnd - rowStart; ++y) {
                for (uint32_t x = 0u; x + shift < kWidth; ++x)
                    num += lum[static_cast<size_t>(y) * kWidth + x] * lum[static_cast<size_t>(y) * kWidth + x + shift];
            }
            const double corr = num / denom;
            maxCorr = std::max(maxCorr, corr);
        }
    }
    std::fprintf(stderr, "[WaterNativeFft] animDiff=%.3f normSpan=(R:%llu..%llu B:%llu..%llu) foamLit=%llu maxHorizCorr=%.3f\n",
                 animDiff, static_cast<unsigned long long>(rMin), static_cast<unsigned long long>(rMax),
                 static_cast<unsigned long long>(bMin), static_cast<unsigned long long>(bMax),
                 static_cast<unsigned long long>(foamLit), maxCorr);
    EXPECT_LT(maxCorr, 0.55);

    host.Shutdown();
}

TEST(WaterNative, OceanSyncFftOnlyMultiClientHeightmapMatchesPixelByPixel)
{
    ASSERT_NE(WaterNativeTestEnvironment::Instance(), nullptr);
    OceanHeightmapRig rig;
    ASSERT_TRUE(rig.Init());

    const Uuid worldId = Uuid::Create();
    const Uuid oceanId = Uuid::Create();
    WaterConfig cfg;
    cfg.stepSeconds        = 0.05;
    cfg.maxSteps           = 16;
    cfg.enableDefaultOcean = false;

    OceanBodyParams oceanParams;
    oceanParams.seaLevel     = 0.f;
    oceanParams.bedElevation = -3.f;

    GerstnerWaveConfig srvGerstner;
    srvGerstner.waveCount = 4u;
    srvGerstner.waves[0]  = {42.f, 0.65f, 0.45f, 0.25f, 1.0f, 0.0f};
    srvGerstner.waves[1]  = {21.f, 0.35f, 0.38f, -0.75f, 1.1f, 0.8f};
    srvGerstner.waves[2]  = {10.5f, 0.18f, 0.30f, 1.35f, 1.2f, 1.7f};
    srvGerstner.waves[3]  = {5.2f, 0.08f, 0.25f, -2.1f, 1.3f, 2.5f};

    GerstnerWaveConfig cliAGerstner;
    cliAGerstner.waveCount = 1u;
    cliAGerstner.waves[0]  = {12.f, 0.05f, 0.15f, 0.0f, 1.0f, 0.0f};

    GerstnerWaveConfig cliBGerstner;
    cliBGerstner.waveCount = 2u;
    cliBGerstner.waves[0]  = {30.f, 0.40f, 0.30f, -2.6f, 0.9f, 1.1f};
    cliBGerstner.waves[1]  = {14.f, 0.20f, 0.25f, 1.8f, 1.2f, 0.3f};

    WaterSession server, clientA, clientB;
    ASSERT_FALSE(server.Init(cfg, worldId, 1));
    ASSERT_FALSE(clientA.Init(cfg, worldId, 2));
    ASSERT_FALSE(clientB.Init(cfg, worldId, 3));

    AttachOceanBody(server, oceanId, std::make_unique<GerstnerWaveSimulator>(srvGerstner), oceanParams);
    AttachOceanBody(clientA, oceanId, std::make_unique<GerstnerWaveSimulator>(cliAGerstner), oceanParams);
    AttachOceanBody(clientB, oceanId, std::make_unique<GerstnerWaveSimulator>(cliBGerstner), oceanParams);

    server.SetExternalWind(Vector3{9.0f, 0.f, 3.5f});
    clientB.SetExternalWind(Vector3{-5.0f, 0.f, 7.0f});

    WaterCommand transition;
    transition.type                    = WaterCommandType::TRANSITION;
    transition.value                   = 3.0;
    transition.target.waterLevelOffset = 0.6f;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(server.Enqueue(transition)));
    for (int i = 0; i < 32; ++i)
        ASSERT_FALSE(server.Advance(0.05));
    ASSERT_FALSE(clientA.Advance(0.0));
    for (int i = 0; i < 56; ++i)
        ASSERT_FALSE(clientB.Advance(0.05));

    // Negative control before sync.
    WaterRenderFrame srvFrame, cliAFrame, cliBFrame;
    ASSERT_TRUE(BuildFrameFromSession(server, srvFrame));
    ASSERT_TRUE(BuildFrameFromSession(clientA, cliAFrame));
    ASSERT_TRUE(BuildFrameFromSession(clientB, cliBFrame));
    std::vector<uint8_t> srvT0, cliAPre, cliBPre;
    ASSERT_TRUE(rig.RenderHeightmap(srvFrame, srvT0));
    ASSERT_TRUE(rig.RenderHeightmap(cliAFrame, cliAPre));
    ASSERT_TRUE(rig.RenderHeightmap(cliBFrame, cliBPre));

    const auto stats = ComputeHeightmapStats(srvT0);
    EXPECT_GE(stats.maxR - stats.minR, 16u);
    const auto preDiffA = CompareHeightmaps(srvT0, cliAPre);
    const auto preDiffB = CompareHeightmaps(srvT0, cliBPre);
    EXPECT_GT(preDiffA.mismatchedPixels, 5000u);
    EXPECT_GT(preDiffA.meanAbsDiff, 2.0);
    EXPECT_GT(preDiffB.mismatchedPixels, 5000u);
    EXPECT_GT(preDiffB.meanAbsDiff, 2.0);

    // Sync both clients from the single server.
    WaterSessionSyncState sync;
    ASSERT_FALSE(server.ExportSyncState(sync));
    EXPECT_TRUE(sync.capability.syncable);
    EXPECT_FALSE(sync.capability.hasTimeIntegration);
    ASSERT_FALSE(clientA.ApplySyncState(sync));
    ASSERT_FALSE(clientB.ApplySyncState(sync));

    ASSERT_TRUE(BuildFrameFromSession(clientA, cliAFrame));
    ASSERT_TRUE(BuildFrameFromSession(clientB, cliBFrame));
    std::vector<uint8_t> cliAT0, cliBT0;
    ASSERT_TRUE(rig.RenderHeightmap(cliAFrame, cliAT0));
    ASSERT_TRUE(rig.RenderHeightmap(cliBFrame, cliBT0));
    ExpectExactHeightmapMatch(srvT0, cliAT0, "FFT t0 server vs clientA");
    ExpectExactHeightmapMatch(srvT0, cliBT0, "FFT t0 server vs clientB");
    ExpectExactHeightmapMatch(cliAT0, cliBT0, "FFT t0 clientA vs clientB");

    // Advance by +0.60s with 3 different dt chunkings.
    for (int i = 0; i < 12; ++i)
        ASSERT_FALSE(server.Advance(0.05));
    for (int i = 0; i < 6; ++i)
        ASSERT_FALSE(clientA.Advance(0.10));
    for (int i = 0; i < 2; ++i)
        ASSERT_FALSE(clientB.Advance(0.30));

    ASSERT_TRUE(BuildFrameFromSession(server, srvFrame));
    ASSERT_TRUE(BuildFrameFromSession(clientA, cliAFrame));
    ASSERT_TRUE(BuildFrameFromSession(clientB, cliBFrame));
    std::vector<uint8_t> srvT1, cliAT1, cliBT1;
    ASSERT_TRUE(rig.RenderHeightmap(srvFrame, srvT1));
    ASSERT_TRUE(rig.RenderHeightmap(cliAFrame, cliAT1));
    ASSERT_TRUE(rig.RenderHeightmap(cliBFrame, cliBT1));

    const auto temporal = CompareHeightmaps(srvT0, srvT1);
    EXPECT_GT(temporal.meanAbsDiff, 2.0);
    ExpectExactHeightmapMatch(srvT1, cliAT1, "FFT t1 server vs clientA");
    ExpectExactHeightmapMatch(srvT1, cliBT1, "FFT t1 server vs clientB");
    ExpectExactHeightmapMatch(cliAT1, cliBT1, "FFT t1 clientA vs clientB");

    std::fprintf(stderr,
                 "[WaterNativeSync FFT] spanR=%u..%u preMismatch=(A:%zu B:%zu) temporalMean=%.3f postMismatch=0/65536\n",
                 stats.minR, stats.maxR, preDiffA.mismatchedPixels, preDiffB.mismatchedPixels, temporal.meanAbsDiff);

    if (GetSyncDumpDir() != nullptr) {
        WaterConfig dumpCfg        = cfg;
        dumpCfg.stepSeconds        = 0.0625;
        WaterSession dSrv, dCliA, dCliB;
        ASSERT_FALSE(dSrv.Init(dumpCfg, worldId, 11));
        ASSERT_FALSE(dCliA.Init(dumpCfg, worldId, 12));
        ASSERT_FALSE(dCliB.Init(dumpCfg, worldId, 13));
        AttachOceanBody(dSrv, oceanId, std::make_unique<GerstnerWaveSimulator>(srvGerstner), oceanParams);
        AttachOceanBody(dCliA, oceanId, std::make_unique<GerstnerWaveSimulator>(cliAGerstner), oceanParams);
        AttachOceanBody(dCliB, oceanId, std::make_unique<GerstnerWaveSimulator>(cliBGerstner), oceanParams);
        dSrv.SetExternalWind(Vector3{9.0f, 0.f, 3.5f});
        dCliB.SetExternalWind(Vector3{-5.0f, 0.f, 7.0f});
        ASSERT_TRUE(std::holds_alternative<uint64_t>(dSrv.Enqueue(transition)));
        for (int i = 0; i < 24; ++i)
            ASSERT_FALSE(dSrv.Advance(0.0625));
        ASSERT_FALSE(dCliA.Advance(0.0));
        for (int i = 0; i < 40; ++i)
            ASSERT_FALSE(dCliB.Advance(0.0625));
        RecordSyncDiffTimeline(rig, "fft", dSrv, dCliA, dCliB, oceanId, false);
    }
    rig.Shutdown();
}

TEST(WaterNative, OceanSyncWaveParticleOnlyMultiClientHeightmapMatchesPixelByPixel)
{
    ASSERT_NE(WaterNativeTestEnvironment::Instance(), nullptr);
    OceanHeightmapRig rig;
    ASSERT_TRUE(rig.Init());

    const Uuid worldId = Uuid::Create();
    const Uuid oceanId = Uuid::Create();
    WaterConfig cfg;
    cfg.stepSeconds        = 0.05;
    cfg.maxSteps           = 16;
    cfg.enableDefaultOcean = false;

    OceanBodyParams oceanParams;
    oceanParams.seaLevel     = 0.f;
    oceanParams.bedElevation = -3.f;

    WaterSession server, clientA, clientB;
    ASSERT_FALSE(server.Init(cfg, worldId, 1));
    ASSERT_FALSE(clientA.Init(cfg, worldId, 2));
    ASSERT_FALSE(clientB.Init(cfg, worldId, 3));

    AttachOceanBody(server, oceanId, std::make_unique<WaveParticleSimulator>(), oceanParams);
    AttachOceanBody(clientA, oceanId, std::make_unique<WaveParticleSimulator>(), oceanParams);
    AttachOceanBody(clientB, oceanId, std::make_unique<WaveParticleSimulator>(), oceanParams);

    const auto makeDisturb = [&](Vector2 origin, float amp, float radius, float speed, float life, std::optional<double> spawn = std::nullopt) {
        WaterCommand cmd;
        cmd.type                        = WaterCommandType::APPLY_WAVE_DISTURBANCE;
        cmd.targetBodyId                = oceanId;
        cmd.disturbance.originXZ        = origin;
        cmd.disturbance.amplitude       = amp;
        cmd.disturbance.radius          = radius;
        cmd.disturbance.dispersionSpeed = speed;
        cmd.disturbance.lifetimeSeconds = life;
        cmd.disturbance.spawnWavePhaseSeconds = spawn;
        return cmd;
    };

    // Spawn 3 staggered impulses on server at t=0.0, 0.4, 0.8s -> advance to t=1.2s.
    ASSERT_TRUE(std::holds_alternative<uint64_t>(server.Enqueue(makeDisturb({-6.f, -4.f}, 1.2f, 6.f, 4.0f, 5.0f))));
    for (int i = 0; i < 8; ++i)
        ASSERT_FALSE(server.Advance(0.05));
    ASSERT_TRUE(std::holds_alternative<uint64_t>(server.Enqueue(makeDisturb({8.f, 5.f}, -0.95f, 5.f, 3.5f, 5.0f))));
    for (int i = 0; i < 8; ++i)
        ASSERT_FALSE(server.Advance(0.05));
    ASSERT_TRUE(std::holds_alternative<uint64_t>(server.Enqueue(makeDisturb({0.f, -8.f}, 1.05f, 7.f, 4.5f, 5.0f))));
    for (int i = 0; i < 8; ++i)
        ASSERT_FALSE(server.Advance(0.05));

    // Unsynced clientA has 0 particles; clientB is at t=1.6s with a wrong stale impulse.
    ASSERT_FALSE(clientA.Advance(0.0));
    ASSERT_TRUE(std::holds_alternative<uint64_t>(clientB.Enqueue(makeDisturb({4.f, 4.f}, -1.5f, 8.f, 3.0f, 5.0f))));
    for (int i = 0; i < 32; ++i)
        ASSERT_FALSE(clientB.Advance(0.05));

    WaterRenderFrame srvFrame, cliAFrame, cliBFrame;
    ASSERT_TRUE(BuildFrameFromSession(server, srvFrame));
    ASSERT_TRUE(BuildFrameFromSession(clientA, cliAFrame));
    ASSERT_TRUE(BuildFrameFromSession(clientB, cliBFrame));
    EXPECT_EQ(srvFrame.draws[0].gerstner.waveCount, 0u);
    std::vector<uint8_t> srvT0, cliAPre, cliBPre;
    ASSERT_TRUE(rig.RenderHeightmap(srvFrame, srvT0));
    ASSERT_TRUE(rig.RenderHeightmap(cliAFrame, cliAPre));
    ASSERT_TRUE(rig.RenderHeightmap(cliBFrame, cliBPre));

    const auto stats = ComputeHeightmapStats(srvT0);
    EXPECT_GE(stats.maxR - stats.minR, 16u);
    const auto preDiffA = CompareHeightmaps(srvT0, cliAPre);
    const auto preDiffB = CompareHeightmaps(srvT0, cliBPre);
    EXPECT_GT(preDiffA.mismatchedPixels, 2000u);
    EXPECT_GT(preDiffB.mismatchedPixels, 2000u);

    // Sync both clients.
    WaterSessionSyncState sync;
    ASSERT_FALSE(server.ExportSyncState(sync));
    ASSERT_FALSE(clientA.ApplySyncState(sync));
    ASSERT_FALSE(clientB.ApplySyncState(sync));

    ASSERT_TRUE(BuildFrameFromSession(clientA, cliAFrame));
    ASSERT_TRUE(BuildFrameFromSession(clientB, cliBFrame));
    std::vector<uint8_t> cliAT0, cliBT0;
    ASSERT_TRUE(rig.RenderHeightmap(cliAFrame, cliAT0));
    ASSERT_TRUE(rig.RenderHeightmap(cliBFrame, cliBT0));
    ExpectExactHeightmapMatch(srvT0, cliAT0, "WaveParticle t0 server vs clientA");
    ExpectExactHeightmapMatch(srvT0, cliBT0, "WaveParticle t0 server vs clientB");
    ExpectExactHeightmapMatch(cliAT0, cliBT0, "WaveParticle t0 clientA vs clientB");

    // 4th impulse delivered on time to server & clientA at t=1.2s, LATE to clientB at t=1.8s.
    const double spawnT = server.AcquireSnapshot()->wavePhaseSeconds;
    const auto   imp4   = makeDisturb({-2.f, 6.f}, 1.3f, 6.f, 4.0f, 5.0f, spawnT);
    ASSERT_TRUE(std::holds_alternative<uint64_t>(server.Enqueue(imp4)));
    ASSERT_TRUE(std::holds_alternative<uint64_t>(clientA.Enqueue(imp4)));

    for (int i = 0; i < 12; ++i)
        ASSERT_FALSE(server.Advance(0.05));
    for (int i = 0; i < 6; ++i)
        ASSERT_FALSE(clientA.Advance(0.10));
    for (int i = 0; i < 2; ++i)
        ASSERT_FALSE(clientB.Advance(0.30));

    ASSERT_TRUE(std::holds_alternative<uint64_t>(clientB.Enqueue(imp4)));
    ASSERT_FALSE(clientB.Advance(0.0, false));

    ASSERT_TRUE(BuildFrameFromSession(server, srvFrame));
    ASSERT_TRUE(BuildFrameFromSession(clientA, cliAFrame));
    ASSERT_TRUE(BuildFrameFromSession(clientB, cliBFrame));
    std::vector<uint8_t> srvT1, cliAT1, cliBT1;
    ASSERT_TRUE(rig.RenderHeightmap(srvFrame, srvT1));
    ASSERT_TRUE(rig.RenderHeightmap(cliAFrame, cliAT1));
    ASSERT_TRUE(rig.RenderHeightmap(cliBFrame, cliBT1));

    const auto temporal = CompareHeightmaps(srvT0, srvT1);
    EXPECT_GT(temporal.meanAbsDiff, 1.0);
    ExpectExactHeightmapMatch(srvT1, cliAT1, "WaveParticle t1 server vs clientA");
    ExpectExactHeightmapMatch(srvT1, cliBT1, "WaveParticle t1 server vs clientB (late impulse)");
    ExpectExactHeightmapMatch(cliAT1, cliBT1, "WaveParticle t1 clientA vs clientB");

    std::fprintf(stderr,
                 "[WaterNativeSync WaveParticle] spanR=%u..%u preMismatch=(A:%zu B:%zu) temporalMean=%.3f postMismatch=0/65536\n",
                 stats.minR, stats.maxR, preDiffA.mismatchedPixels, preDiffB.mismatchedPixels, temporal.meanAbsDiff);

    if (GetSyncDumpDir() != nullptr) {
        WaterConfig dumpCfg        = cfg;
        dumpCfg.stepSeconds        = 0.0625;
        WaterSession dSrv, dCliA, dCliB;
        ASSERT_FALSE(dSrv.Init(dumpCfg, worldId, 21));
        ASSERT_FALSE(dCliA.Init(dumpCfg, worldId, 22));
        ASSERT_FALSE(dCliB.Init(dumpCfg, worldId, 23));
        AttachOceanBody(dSrv, oceanId, std::make_unique<WaveParticleSimulator>(), oceanParams);
        AttachOceanBody(dCliA, oceanId, std::make_unique<WaveParticleSimulator>(), oceanParams);
        AttachOceanBody(dCliB, oceanId, std::make_unique<WaveParticleSimulator>(), oceanParams);
        ASSERT_TRUE(std::holds_alternative<uint64_t>(dSrv.Enqueue(makeDisturb({-6.f, -4.f}, 1.2f, 6.f, 4.0f, 6.0f))));
        for (int i = 0; i < 6; ++i)
            ASSERT_FALSE(dSrv.Advance(0.0625));
        ASSERT_TRUE(std::holds_alternative<uint64_t>(dSrv.Enqueue(makeDisturb({8.f, 5.f}, -0.95f, 5.f, 3.5f, 6.0f))));
        for (int i = 0; i < 6; ++i)
            ASSERT_FALSE(dSrv.Advance(0.0625));
        ASSERT_TRUE(std::holds_alternative<uint64_t>(dSrv.Enqueue(makeDisturb({0.f, -8.f}, 1.05f, 7.f, 4.5f, 6.0f))));
        for (int i = 0; i < 6; ++i)
            ASSERT_FALSE(dSrv.Advance(0.0625));
        ASSERT_FALSE(dCliA.Advance(0.0));
        ASSERT_TRUE(std::holds_alternative<uint64_t>(dCliB.Enqueue(makeDisturb({4.f, 4.f}, -1.5f, 8.f, 3.0f, 6.0f))));
        for (int i = 0; i < 16; ++i)
            ASSERT_FALSE(dCliB.Advance(0.0625));
        RecordSyncDiffTimeline(rig, "waveparticle", dSrv, dCliA, dCliB, oceanId, true);
    }
    rig.Shutdown();
}

TEST(WaterNative, OceanSyncIntegratedFftAndWaveParticleMultiClientHeightmapMatchesPixelByPixel)
{
    ASSERT_NE(WaterNativeTestEnvironment::Instance(), nullptr);
    OceanHeightmapRig rig;
    ASSERT_TRUE(rig.Init());

    const Uuid worldId = Uuid::Create();
    const Uuid oceanId = Uuid::Create();
    WaterConfig cfg;
    cfg.stepSeconds        = 0.05;
    cfg.maxSteps           = 16;
    cfg.enableDefaultOcean = false;

    OceanBodyParams oceanParams;
    oceanParams.seaLevel     = 0.f;
    oceanParams.bedElevation = -3.f;

    auto makeComposite = [](const GerstnerWaveConfig &gCfg) {
        auto comp = std::make_unique<CompositeWaveSimulator>();
        comp->AddSimulator(std::make_unique<GerstnerWaveSimulator>(gCfg));
        comp->AddSimulator(std::make_unique<WaveParticleSimulator>());
        return comp;
    };

    GerstnerWaveConfig srvGerstner;
    srvGerstner.waveCount = 4u;
    srvGerstner.waves[0]  = {42.f, 0.55f, 0.42f, 0.30f, 1.0f, 0.0f};
    srvGerstner.waves[1]  = {20.f, 0.30f, 0.36f, -0.80f, 1.1f, 0.7f};
    srvGerstner.waves[2]  = {11.f, 0.16f, 0.30f, 1.40f, 1.2f, 1.9f};
    srvGerstner.waves[3]  = {5.0f, 0.08f, 0.25f, -2.0f, 1.3f, 2.8f};

    GerstnerWaveConfig cliAGerstner;
    cliAGerstner.waveCount = 1u;
    cliAGerstner.waves[0]  = {15.f, 0.08f, 0.15f, 0.0f, 1.0f, 0.0f};

    GerstnerWaveConfig cliBGerstner;
    cliBGerstner.waveCount = 2u;
    cliBGerstner.waves[0]  = {28.f, 0.35f, 0.28f, 2.4f, 0.95f, 0.9f};
    cliBGerstner.waves[1]  = {12.f, 0.18f, 0.22f, -1.6f, 1.15f, 0.2f};

    WaterSession server, clientA, clientB;
    ASSERT_FALSE(server.Init(cfg, worldId, 1));
    ASSERT_FALSE(clientA.Init(cfg, worldId, 2));
    ASSERT_FALSE(clientB.Init(cfg, worldId, 3));

    AttachOceanBody(server, oceanId, makeComposite(srvGerstner), oceanParams);
    AttachOceanBody(clientA, oceanId, makeComposite(cliAGerstner), oceanParams);
    AttachOceanBody(clientB, oceanId, makeComposite(cliBGerstner), oceanParams);

    server.SetExternalWind(Vector3{8.5f, 0.f, -3.0f});
    clientB.SetExternalWind(Vector3{-4.0f, 0.f, 6.5f});

    WaterCommand transition;
    transition.type                    = WaterCommandType::TRANSITION;
    transition.value                   = 3.0;
    transition.target.waterLevelOffset = 0.5f;
    ASSERT_TRUE(std::holds_alternative<uint64_t>(server.Enqueue(transition)));

    const auto makeDisturb = [&](Vector2 origin, float amp, float radius, float speed, float life, std::optional<double> spawn = std::nullopt) {
        WaterCommand cmd;
        cmd.type                        = WaterCommandType::APPLY_WAVE_DISTURBANCE;
        cmd.targetBodyId                = oceanId;
        cmd.disturbance.originXZ        = origin;
        cmd.disturbance.amplitude       = amp;
        cmd.disturbance.radius          = radius;
        cmd.disturbance.dispersionSpeed = speed;
        cmd.disturbance.lifetimeSeconds = life;
        cmd.disturbance.spawnWavePhaseSeconds = spawn;
        return cmd;
    };

    ASSERT_TRUE(std::holds_alternative<uint64_t>(server.Enqueue(makeDisturb({-5.f, -3.f}, 1.15f, 6.f, 4.0f, 5.0f))));
    for (int i = 0; i < 10; ++i)
        ASSERT_FALSE(server.Advance(0.05));
    ASSERT_TRUE(std::holds_alternative<uint64_t>(server.Enqueue(makeDisturb({7.f, 6.f}, -0.9f, 5.5f, 3.5f, 5.0f))));
    for (int i = 0; i < 10; ++i)
        ASSERT_FALSE(server.Advance(0.05));
    ASSERT_TRUE(std::holds_alternative<uint64_t>(server.Enqueue(makeDisturb({2.f, -7.f}, 1.0f, 6.5f, 4.5f, 5.0f))));
    for (int i = 0; i < 8; ++i)
        ASSERT_FALSE(server.Advance(0.05));

    ASSERT_FALSE(clientA.Advance(0.0));
    ASSERT_TRUE(std::holds_alternative<uint64_t>(clientB.Enqueue(makeDisturb({0.f, 0.f}, -1.2f, 7.f, 3.0f, 5.0f))));
    for (int i = 0; i < 40; ++i)
        ASSERT_FALSE(clientB.Advance(0.05));

    // Verify both FFT and WaveParticle contribute to the integrated heightmap.
    WaterRenderFrame srvFrame, srvFftOnlyFrame, cliAFrame, cliBFrame;
    ASSERT_TRUE(BuildFrameFromSession(server, srvFrame));
    srvFftOnlyFrame                          = srvFrame;
    srvFftOnlyFrame.draws[0].gpuImpulseCount = 0u;
    std::vector<uint8_t> srvT0, srvFftOnly, cliAPre, cliBPre;
    ASSERT_TRUE(rig.RenderHeightmap(srvFrame, srvT0));
    ASSERT_TRUE(rig.RenderHeightmap(srvFftOnlyFrame, srvFftOnly));
    const auto wpContribution = CompareHeightmaps(srvT0, srvFftOnly);
    EXPECT_GE(wpContribution.maxChannelDiff, 8u);

    // Negative control before sync.
    ASSERT_TRUE(BuildFrameFromSession(clientA, cliAFrame));
    ASSERT_TRUE(BuildFrameFromSession(clientB, cliBFrame));
    ASSERT_TRUE(rig.RenderHeightmap(cliAFrame, cliAPre));
    ASSERT_TRUE(rig.RenderHeightmap(cliBFrame, cliBPre));
    const auto preDiffA = CompareHeightmaps(srvT0, cliAPre);
    const auto preDiffB = CompareHeightmaps(srvT0, cliBPre);
    EXPECT_GT(preDiffA.mismatchedPixels, 5000u);
    EXPECT_GT(preDiffA.meanAbsDiff, 2.0);
    EXPECT_GT(preDiffB.mismatchedPixels, 5000u);
    EXPECT_GT(preDiffB.meanAbsDiff, 2.0);

    // Sync both clients.
    WaterSessionSyncState sync;
    ASSERT_FALSE(server.ExportSyncState(sync));
    EXPECT_TRUE(sync.capability.syncable);
    EXPECT_FALSE(sync.capability.hasTimeIntegration);
    ASSERT_FALSE(clientA.ApplySyncState(sync));
    ASSERT_FALSE(clientB.ApplySyncState(sync));

    ASSERT_TRUE(BuildFrameFromSession(clientA, cliAFrame));
    ASSERT_TRUE(BuildFrameFromSession(clientB, cliBFrame));
    std::vector<uint8_t> cliAT0, cliBT0;
    ASSERT_TRUE(rig.RenderHeightmap(cliAFrame, cliAT0));
    ASSERT_TRUE(rig.RenderHeightmap(cliBFrame, cliBT0));
    ExpectExactHeightmapMatch(srvT0, cliAT0, "Integrated t0 server vs clientA");
    ExpectExactHeightmapMatch(srvT0, cliBT0, "Integrated t0 server vs clientB");
    ExpectExactHeightmapMatch(cliAT0, cliBT0, "Integrated t0 clientA vs clientB");

    // Advance by +0.60s with 3 different dt chunkings + late impulse on clientB.
    const double spawnT = server.AcquireSnapshot()->wavePhaseSeconds;
    const auto   imp4   = makeDisturb({-4.f, 5.f}, 1.25f, 6.f, 4.0f, 5.0f, spawnT);
    ASSERT_TRUE(std::holds_alternative<uint64_t>(server.Enqueue(imp4)));
    ASSERT_TRUE(std::holds_alternative<uint64_t>(clientA.Enqueue(imp4)));

    for (int i = 0; i < 12; ++i)
        ASSERT_FALSE(server.Advance(0.05));
    for (int i = 0; i < 6; ++i)
        ASSERT_FALSE(clientA.Advance(0.10));
    for (int i = 0; i < 2; ++i)
        ASSERT_FALSE(clientB.Advance(0.30));

    ASSERT_TRUE(std::holds_alternative<uint64_t>(clientB.Enqueue(imp4)));
    ASSERT_FALSE(clientB.Advance(0.0, false));

    ASSERT_TRUE(BuildFrameFromSession(server, srvFrame));
    ASSERT_TRUE(BuildFrameFromSession(clientA, cliAFrame));
    ASSERT_TRUE(BuildFrameFromSession(clientB, cliBFrame));
    std::vector<uint8_t> srvT1, cliAT1, cliBT1;
    ASSERT_TRUE(rig.RenderHeightmap(srvFrame, srvT1));
    ASSERT_TRUE(rig.RenderHeightmap(cliAFrame, cliAT1));
    ASSERT_TRUE(rig.RenderHeightmap(cliBFrame, cliBT1));

    const auto temporal = CompareHeightmaps(srvT0, srvT1);
    EXPECT_GT(temporal.meanAbsDiff, 2.0);
    ExpectExactHeightmapMatch(srvT1, cliAT1, "Integrated t1 server vs clientA");
    ExpectExactHeightmapMatch(srvT1, cliBT1, "Integrated t1 server vs clientB (late impulse)");
    ExpectExactHeightmapMatch(cliAT1, cliBT1, "Integrated t1 clientA vs clientB");

    // Also verify exact CPU SampleSurface agreement across a 3x3 world grid.
    const auto snapS = server.AcquireSnapshot();
    const auto snapA = clientA.AcquireSnapshot();
    const auto snapB = clientB.AcquireSnapshot();
    for (int gz = -1; gz <= 1; ++gz) {
        for (int gx = -1; gx <= 1; ++gx) {
            const Vector3 pt{static_cast<float>(gx) * 8.f, 0.f, static_cast<float>(gz) * 8.f};
            WaterSurfaceSample s, a, b;
            ASSERT_FALSE(snapS->SampleSurface(pt, s));
            ASSERT_FALSE(snapA->SampleSurface(pt, a));
            ASSERT_FALSE(snapB->SampleSurface(pt, b));
            EXPECT_NEAR(s.surfaceHeight, a.surfaceHeight, 1e-4f);
            EXPECT_NEAR(s.surfaceHeight, b.surfaceHeight, 1e-4f);
            EXPECT_NEAR(s.normal.x, a.normal.x, 1e-4f);
            EXPECT_NEAR(s.normal.x, b.normal.x, 1e-4f);
        }
    }

    std::fprintf(stderr,
                 "[WaterNativeSync Integrated] wpMaxDiff=%u preMismatch=(A:%zu B:%zu) temporalMean=%.3f postMismatch=0/65536\n",
                 wpContribution.maxChannelDiff, preDiffA.mismatchedPixels, preDiffB.mismatchedPixels, temporal.meanAbsDiff);

    if (GetSyncDumpDir() != nullptr) {
        WaterConfig dumpCfg        = cfg;
        dumpCfg.stepSeconds        = 0.0625;
        WaterSession dSrv, dCliA, dCliB;
        ASSERT_FALSE(dSrv.Init(dumpCfg, worldId, 31));
        ASSERT_FALSE(dCliA.Init(dumpCfg, worldId, 32));
        ASSERT_FALSE(dCliB.Init(dumpCfg, worldId, 33));
        AttachOceanBody(dSrv, oceanId, makeComposite(srvGerstner), oceanParams);
        AttachOceanBody(dCliA, oceanId, makeComposite(cliAGerstner), oceanParams);
        AttachOceanBody(dCliB, oceanId, makeComposite(cliBGerstner), oceanParams);
        dSrv.SetExternalWind(Vector3{8.5f, 0.f, -3.0f});
        dCliB.SetExternalWind(Vector3{-4.0f, 0.f, 6.5f});
        ASSERT_TRUE(std::holds_alternative<uint64_t>(dSrv.Enqueue(transition)));
        ASSERT_TRUE(std::holds_alternative<uint64_t>(dSrv.Enqueue(makeDisturb({-5.f, -3.f}, 1.15f, 6.f, 4.0f, 6.0f))));
        for (int i = 0; i < 8; ++i)
            ASSERT_FALSE(dSrv.Advance(0.0625));
        ASSERT_TRUE(std::holds_alternative<uint64_t>(dSrv.Enqueue(makeDisturb({7.f, 6.f}, -0.9f, 5.5f, 3.5f, 6.0f))));
        for (int i = 0; i < 8; ++i)
            ASSERT_FALSE(dSrv.Advance(0.0625));
        ASSERT_TRUE(std::holds_alternative<uint64_t>(dSrv.Enqueue(makeDisturb({2.f, -7.f}, 1.0f, 6.5f, 4.5f, 6.0f))));
        for (int i = 0; i < 6; ++i)
            ASSERT_FALSE(dSrv.Advance(0.0625));
        ASSERT_FALSE(dCliA.Advance(0.0));
        ASSERT_TRUE(std::holds_alternative<uint64_t>(dCliB.Enqueue(makeDisturb({0.f, 0.f}, -1.2f, 7.f, 3.0f, 6.0f))));
        for (int i = 0; i < 20; ++i)
            ASSERT_FALSE(dCliB.Advance(0.0625));
        RecordSyncDiffTimeline(rig, "integrated", dSrv, dCliA, dCliB, oceanId, true);
    }
    rig.Shutdown();
}

TEST(WaterNative, ComputeSoftMeshletUltraNearDetailAndOcclusionOnGpu)
{
    ASSERT_NE(WaterNativeTestEnvironment::Instance(), nullptr);
    GpuTestHost host;
    ASSERT_TRUE(InitGpuTestHost(host));

    const auto         info      = host.renderer->GetInfo();
    const auto        &resources = WaterNativeTestEnvironment::Instance()->Resources(info.backend);
    constexpr uint32_t kWidth    = 512u;
    constexpr uint32_t kHeight   = 320u;

    auto feature = std::make_shared<WaterRenderFeature>(resources);

    OceanBodyParams oceanParams;
    oceanParams.seaLevel = 0.f;
    WaterShadingSettings beautyShading;
    beautyShading.debugView = WaterDebugView::NONE;

    OceanWaterBody ocean(Uuid::Create(), oceanParams, std::make_unique<GerstnerWaveSimulator>(),
                         std::make_unique<InfiniteOceanGeometry>(InfiniteOceanMeshSettings{2048.f, 7u, 32u, 2.2f, true}),
                         beautyShading);
    ocean.Step(0.05, 1.8);

    WaterSnapshot snapshot;
    snapshot.wavePhaseSeconds = 1.8;
    snapshot.state.wind       = {7.5f, 0.f, 3.0f};
    snapshot.bodies           = {ocean.CaptureSurface()};

    WaterRenderFrame waterFrame;
    ASSERT_FALSE(snapshot.BuildRenderFrame(nullptr, waterFrame));
    auto encoded = EncodeWaterFrame(waterFrame, {0, 1});
    ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(encoded));

    const RenderMeshDesc wallDesc = PublishHostQuad(*host.renderer, host.retain, {0.35f, 0.35f, 0.38f, 1.f}, 9501u);
    Transform            wallTrs;
    wallTrs.translation = {0.f, 2.f, 250.f}; // far away for shot 0 (ultra-near ocean)
    wallTrs.scale       = {60.f, 60.f, 1.f};

    RenderLightDesc sunLight;
    sunLight.kind      = RenderLightKind::DIRECTIONAL;
    sunLight.direction = NormalizeVec({-0.4f, -0.7f, 0.5f});
    sunLight.color     = {1.f, 0.95f, 0.86f};
    sunLight.intensity = 3.2f;

    auto renderShot = [&](uint64_t seq, const Vector3 &eye, const Vector3 &wallPos, bool initScene,
                          std::vector<uint8_t> &outRgba) {
        host.events.clear();
        auto packet          = std::make_unique<FramePacket>();
        packet->sequence     = seq;
        packet->timeSeconds  = 1.8;
        packet->deltaSeconds = 0.016f;
        if (initScene) {
            ViewportDesc viewport;
            viewport.extent = {kWidth, kHeight};
            viewport.format = PixelFormat::RGBA8_UNORM;

            ViewDesc camera;
            camera.scene          = {0, 1};
            camera.output         = {0, 1};
            camera.depthMode      = RenderDepthMode::FORWARD;
            camera.cameraPosition = eye;
            camera.view           = MakeLookAtView(eye, {eye.x, 0.f, eye.z + 24.f}, {0.f, 1.f, 0.f});
            camera.projection     = MakePerspective(kWidth, kHeight, 0.25f, 2000.f, 1.7320508f);

            wallTrs.translation = wallPos;
            packet->commands = {
                CreateScene{{0, 1}, {}},
                CreateViewport{{0, 1}, viewport},
                CreateView{{0, 1}, camera},
                CreateRenderEntity{{{0, 1}, {0, 1}}, wallTrs.ToMatrix(), {}, wallDesc},
                CreateRenderEntity{{{0, 1}, {0, 2}}, RenderIdentityMatrix(), {}, std::nullopt, nullptr, sunLight},
            };
            ASSERT_FALSE(RegisterScenePass(*packet, {63, 1}, resources));
            packet->featureCommands.push_back(RegisterSceneExtension{{13, 1}, {63, 1}, feature});
        } else {
            wallTrs.translation = wallPos;
            packet->commands.push_back(SetRenderTransform{{{0, 1}, {0, 1}}, wallTrs.ToMatrix(), 1u});
        }
        auto encCopy = std::get<FrameExtensionPayload>(encoded);
        packet->extensions.push_back(SceneViewInput(Name("aurora.scene"), {0, 1},
                                                    {.hdr                = 1u,
                                                     .toneMap            = RenderToneMapMode::ACES_FITTED,
                                                     .environmentEnabled = 0u}));
        packet->extensions.push_back(std::move(encCopy));
        packet->readbacks.push_back({0, 1});

        const auto submit = host.renderer->TrySubmit(packet);
        ASSERT_EQ(submit.status, PacketSubmitStatus::ACCEPTED) << submit.error.message;
        ASSERT_TRUE(host.PumpUntil([&] { return host.FindFailure() != nullptr || host.FindReadback({0, 1}) != nullptr; }));
        if (const auto *failure = host.FindFailure())
            FAIL() << failure->error.message;
        const auto *rb = host.FindReadback({0, 1});
        ASSERT_NE(rb, nullptr);
        ASSERT_EQ(rb->bytes.size(), static_cast<size_t>(kWidth) * kHeight * 4u);
        outRgba = rb->bytes;
    };

    std::vector<uint8_t> nearOcean;
    std::vector<uint8_t> occludedOcean;
    renderShot(1u, {0.f, 2.0f, 0.f}, {0.f, 2.f, 350.f}, true, nearOcean);
    renderShot(2u, {0.f, 2.0f, 0.f}, {0.f, 2.f, 6.f}, false, occludedOcean);

    uint64_t nearLit = 0u;
    for (size_t p = 0; p < nearOcean.size(); p += 4u) {
        if (nearOcean[p] + nearOcean[p + 1] + nearOcean[p + 2] > 15u)
            ++nearLit;
    }
    EXPECT_GT(nearLit, (kWidth * kHeight) / 3u);
    const auto occDiff = CompareHeightmaps(nearOcean, occludedOcean);
    EXPECT_GT(occDiff.mismatchedPixels, (kWidth * kHeight) / 3u);
    host.Shutdown();
}

TEST(WaterNative, FftCpuSamplingMatchesGpuHeightmapAndCustomParamsWork)
{
    ASSERT_NE(WaterNativeTestEnvironment::Instance(), nullptr);
    OceanHeightmapRig rig;
    ASSERT_TRUE(rig.Init());

    OceanBodyParams defaultParams;
    defaultParams.seaLevel                     = 0.f;
    defaultParams.bedElevation                 = -3.f;
    defaultParams.procedural.shoreline.enabled = false;

    GerstnerWaveConfig gerstner;
    gerstner.waveCount = 2;
    gerstner.waves[0]  = {30.f, 0.45f, 0.35f, 0.25f, 1.f, 0.f};
    gerstner.waves[1]  = {14.f, 0.20f, 0.30f, -0.7f, 1.1f, 0.5f};

    const Uuid     oceanId = Uuid::Create();
    OceanWaterBody ocean(oceanId, defaultParams, std::make_unique<GerstnerWaveSimulator>(gerstner),
                         std::make_unique<InfiniteOceanGeometry>(InfiniteOceanMeshSettings{512.f, 4u, 16u, 2.0f, false}));

    double maxErr = 0.0;
    std::vector<uint8_t> defaultT0;
    for (const double t : {0.0, 0.75, 1.5, 2.25}) {
        ocean.Step(0.0, t);
        const auto         surf = ocean.CaptureSurface();
        WaterSurfaceSample cpuSample;
        ASSERT_FALSE(surf->SampleSurface({0.f, 0.f, 0.f}, WaterGlobalState{}, cpuSample));

        WaterRenderFrame frame;
        frame.enabled          = true;
        frame.drawCount        = 1u;
        frame.wavePhaseSeconds = t;
        frame.draws[0]         = surf->BuildRenderDraw(WaterGlobalState{});

        std::vector<uint8_t> hm;
        ASSERT_TRUE(rig.RenderHeightmap(frame, hm));
        if (t == 0.0)
            defaultT0 = hm;
        const size_t centerIdx = (static_cast<size_t>(OceanHeightmapRig::kHeight / 2u) * OceanHeightmapRig::kWidth +
                                  (OceanHeightmapRig::kWidth / 2u)) *
                                 4u;
        const double gpuH = (static_cast<double>(hm[centerIdx]) / 255.0) * 6.0 - 3.0;
        const double err  = std::abs(static_cast<double>(cpuSample.surfaceHeight) - gpuH);
        maxErr            = std::max(maxErr, err);
        std::fprintf(stderr, "[WaterNativeFftParity] t=%.2f cpu=%.4f gpu=%.4f err=%.4f\n", t, cpuSample.surfaceHeight, gpuH, err);
    }
    EXPECT_LE(maxErr, 0.25);

    // Custom FFT settings visibly change the GPU heightmap.
    OceanBodyParams customParams          = defaultParams;
    customParams.fft.amplitudeScale       = 1.8f;
    customParams.fft.cascadeLengths       = {280.f, 64.f, 11.f};
    OceanWaterBody customOcean(oceanId, customParams, std::make_unique<GerstnerWaveSimulator>(gerstner),
                               std::make_unique<InfiniteOceanGeometry>(InfiniteOceanMeshSettings{512.f, 4u, 16u, 2.0f, false}));
    customOcean.Step(0.0, 0.0);
    WaterRenderFrame customFrame;
    customFrame.enabled          = true;
    customFrame.drawCount        = 1u;
    customFrame.wavePhaseSeconds = 0.0;
    customFrame.draws[0]         = customOcean.CaptureSurface()->BuildRenderDraw(WaterGlobalState{});
    std::vector<uint8_t> customHm;
    ASSERT_TRUE(rig.RenderHeightmap(customFrame, customHm));
    const auto customDiff = CompareHeightmaps(defaultT0, customHm);
    EXPECT_GT(customDiff.mismatchedPixels, 1000u);

    // fft.enabled = false renders pure Gerstner on GPU cleanly.
    OceanBodyParams noFftParams = defaultParams;
    noFftParams.fft.enabled     = false;
    OceanWaterBody gerstOcean(oceanId, noFftParams, std::make_unique<GerstnerWaveSimulator>(gerstner),
                              std::make_unique<InfiniteOceanGeometry>(InfiniteOceanMeshSettings{512.f, 4u, 16u, 2.0f, false}));
    gerstOcean.Step(0.0, 0.0);
    WaterRenderFrame gerstFrame;
    gerstFrame.enabled          = true;
    gerstFrame.drawCount        = 1u;
    gerstFrame.wavePhaseSeconds = 0.0;
    gerstFrame.draws[0]         = gerstOcean.CaptureSurface()->BuildRenderDraw(WaterGlobalState{});
    std::vector<uint8_t> gerstHm;
    ASSERT_TRUE(rig.RenderHeightmap(gerstFrame, gerstHm));
    EXPECT_GT(ComputeHeightmapStats(gerstHm).nonZero, 1000u);

    rig.Shutdown();
}

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    ::testing::AddGlobalTestEnvironment(new WaterNativeTestEnvironment());
    return RUN_ALL_TESTS();
}
