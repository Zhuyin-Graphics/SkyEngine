//
// Created on 2026/12/17.
//

#include <aurora/adaptor/assets/AuroraAssetReflection.h>
#include <aurora/adaptor/assets/ImageAsset.h>
#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/adaptor/renderer/AssetResourceFeeder.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RenderContributorRegistry.h>
#include <aurora/renderer/SceneExtensionRetirementQueue.h>
#include <aurora/rhi/VertexSemantic.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <chrono>
#include <content/assets/ContentReflection.h>
#include <cstddef>
#include <core/file/FileSystem.h>
#include <core/math/Transform.h>
#include <cstring>
#include <filesystem>
#include <framework/asset/AssetBuilder.h>
#include <framework/asset/AssetBuilderManager.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/asset/ISourceCatalog.h>
#include <future>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/Actor.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>
#include <framework/world/WorldDesc.h>
#include <gtest/gtest.h>
#include <unordered_map>
#include <water/adaptor/WaterRenderSource.h>
#include <water/assets/WaterArchive.h>
#include <water/render/WaterRenderFeature.h>
#include <water/world/WaterBodyComponents.h>
#include <water/world/WaterSystem.h>

using namespace sky;
using namespace sky::water;

namespace {
    class FakeFlowImageSource final : public aurora::ISceneResourceSource {
    public:
        enum class Mode { LOADING, READY, FAILED };

        struct Entry {
            Mode     mode     = Mode::LOADING;
            uint64_t revision = 1;
        };

        std::unordered_map<Uuid, Entry> entries;

        aurora::SceneResourceResult ResolveMesh(const Uuid &, const Uuid &, aurora::RendererInfo) override
        {
            return aurora::RendererError{aurora::RendererErrorCode::UNSUPPORTED, "Not used"};
        }

        aurora::SceneImageResult ResolveImage(const Uuid &id, aurora::RendererInfo, aurora::SceneImageUsage) override
        {
            const auto it = entries.find(id);
            if (it == entries.end() || it->second.mode == Mode::LOADING)
                return std::monostate{};
            if (it->second.mode == Mode::FAILED)
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Injected flow map failure"};

            aurora::SceneImageResources imageRes;
            imageRes.resource = {id, it->second.revision, 0u};
            imageRes.layout   = aurora::RenderImageLayout{2u, 2u, 1u, 1u, aurora::PixelFormat::RGBA8_UNORM};
            return std::make_shared<const aurora::SceneImageResources>(std::move(imageRes));
        }
    };

    class DeferredFailingMeshBuilder final : public AssetBuilder {
    public:
        const std::vector<std::string> &GetExtensions() const override
        {
            static const std::vector<std::string> exts{".wmesh"};
            return exts;
        }

        std::string_view QueryType(const std::string &) const override
        {
            return AssetTraits<aurora::Mesh>::ASSET_TYPE;
        }

        void Request(const AssetBuildRequest &, AssetBuildResult &result) override
        {
            started.set_value();
            gate.wait();
            result.retCode = AssetBuildRetCode::FAILED;
        }

        std::promise<void>       started;
        std::promise<void>       release;
        std::shared_future<void> gate{release.get_future()};
    };

    struct TempBundleScope {
        std::filesystem::path root;
        std::string           bundleName;

        TempBundleScope()
        {
            std::error_code err;
            root       = std::filesystem::temp_directory_path(err) / ("sky-water-ra-" + Uuid::Create().ToString());
            bundleName = "water-ra-" + Uuid::Create().ToString();
            std::filesystem::create_directories(root, err);
            NativeFileSystemPtr fs = new NativeFileSystem(FilePath(root));
            AssetManager::Get()->AddAssetProductBundle(new AssetProductBundle(fs, bundleName));
        }

        ~TempBundleScope()
        {
            AssetManager::Get()->ResetRuntimeState();
            std::error_code err;
            std::filesystem::remove_all(root, err);
        }
    };

    bool SaveTextureAsset(const Uuid &id, const std::string &bundleName, uint8_t fill = 127u)
    {
        auto asset = std::static_pointer_cast<Asset<aurora::Texture>>(
            AssetManager::Get()->CreateBuildAsset(id, Name(AssetTraits<aurora::Texture>::ASSET_TYPE.data())));
        if (!asset)
            return false;
        const std::vector<uint8_t> pixels(16u, fill);
        auto                      &data = asset->Data();
        data.format                     = aurora::PixelFormat::RGBA8_UNORM;
        data.type                       = aurora::ImageAssetType::TEXTURE_2D;
        data.width                      = 2u;
        data.height                     = 2u;
        data.mipLevels                  = 1u;
        data.arrayLayers                = 1u;
        data.dataSize                   = pixels.size();
        data.slices.push_back(aurora::ImageSliceHeader{0u, static_cast<uint32_t>(pixels.size()), 0u, 0u, 0u});
        asset->AddBulk(pixels.data(), pixels.size());
        return static_cast<bool>(AssetManager::Get()->SaveAsset(asset, bundleName));
    }

    bool SaveMeshAssetU16PosOnly(const Uuid &id, const std::string &bundleName)
    {
        auto asset = std::static_pointer_cast<Asset<aurora::Mesh>>(
            AssetManager::Get()->CreateBuildAsset(id, Name(AssetTraits<aurora::Mesh>::ASSET_TYPE.data())));
        if (!asset)
            return false;
        const float                 verts[9] = {0.f, 0.f, 0.f, 4.f, 0.f, 0.f, 0.f, 0.f, 4.f};
        const uint16_t              indices[3] = {0u, 1u, 2u};
        const std::vector<uint8_t>  vBytes(reinterpret_cast<const uint8_t *>(verts),
                                           reinterpret_cast<const uint8_t *>(verts) + sizeof(verts));
        const std::vector<uint8_t>  iBytes(reinterpret_cast<const uint8_t *>(indices),
                                           reinterpret_cast<const uint8_t *>(indices) + sizeof(indices));
        auto &data        = asset->Data();
        data.vertexStride = 12u;
        data.vertexCount  = 3u;
        data.vertexOffset = 0u;
        data.vertexSize   = vBytes.size();
        data.indexOffset  = vBytes.size();
        data.indexSize    = iBytes.size();
        data.indexCount   = 3u;
        data.indexType    = static_cast<uint32_t>(aurora::IndexType::U16);
        data.attributes.push_back({static_cast<uint8_t>(aurora::VertexSemantic::POSITION), 0u, 0u,
                                   static_cast<uint32_t>(aurora::Format::F_RGB32), 0u});
        data.subMeshes.push_back({0u, 3u, 0u});
        asset->AddBulk(vBytes.data(), vBytes.size());
        asset->AddBulk(iBytes.data(), iBytes.size());
        return static_cast<bool>(AssetManager::Get()->SaveAsset(asset, bundleName));
    }

    bool SaveMeshAssetU32Full(const Uuid &id, const std::string &bundleName)
    {
        auto asset = std::static_pointer_cast<Asset<aurora::Mesh>>(
            AssetManager::Get()->CreateBuildAsset(id, Name(AssetTraits<aurora::Mesh>::ASSET_TYPE.data())));
        if (!asset)
            return false;
        struct FullVert {
            float pos[3];
            float norm[3];
            float uv[2];
        };
        const FullVert verts[4] = {
            {{0.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, {0.f, 0.f}},
            {{4.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, {1.f, 0.f}},
            {{0.f, 0.f, 4.f}, {0.f, 1.f, 0.f}, {0.f, 1.f}},
            {{4.f, 0.f, 4.f}, {0.f, 1.f, 0.f}, {1.f, 1.f}},
        };
        const uint32_t             indices[6] = {0u, 2u, 1u, 1u, 2u, 3u};
        const std::vector<uint8_t> vBytes(reinterpret_cast<const uint8_t *>(verts),
                                          reinterpret_cast<const uint8_t *>(verts) + sizeof(verts));
        const std::vector<uint8_t> iBytes(reinterpret_cast<const uint8_t *>(indices),
                                          reinterpret_cast<const uint8_t *>(indices) + sizeof(indices));
        auto &data        = asset->Data();
        data.vertexStride = sizeof(FullVert);
        data.vertexCount  = 4u;
        data.vertexOffset = 0u;
        data.vertexSize   = vBytes.size();
        data.indexOffset  = vBytes.size();
        data.indexSize    = iBytes.size();
        data.indexCount   = 6u;
        data.indexType    = static_cast<uint32_t>(aurora::IndexType::U32);
        data.attributes.push_back({static_cast<uint8_t>(aurora::VertexSemantic::POSITION), 0u, 0u,
                                   static_cast<uint32_t>(aurora::Format::F_RGB32), 0u});
        data.attributes.push_back({static_cast<uint8_t>(aurora::VertexSemantic::NORMAL), 0u, 0u,
                                   static_cast<uint32_t>(aurora::Format::F_RGB32), 12u});
        data.attributes.push_back({static_cast<uint8_t>(aurora::VertexSemantic::UV1), 0u, 0u,
                                   static_cast<uint32_t>(aurora::Format::F_RG32), 24u});
        data.subMeshes.push_back({0u, 6u, 0u});
        asset->AddBulk(vBytes.data(), vBytes.size());
        asset->AddBulk(iBytes.data(), iBytes.size());
        return static_cast<bool>(AssetManager::Get()->SaveAsset(asset, bundleName));
    }
    struct SourceWireHeaderView {
        uint32_t             version           = 0;
        uint32_t             enabled           = 0;
        uint32_t             drawCount         = 0;
        uint32_t             hasSource         = 0;
        uint32_t             synchronizedClock = 0;
        WaterShadingSettings compositeShading;
        Vector3              wind{};
        double               wavePhaseSeconds = 0.0;
        WaterStamp           source;
    };

    struct SourceWireDrawRecordView {
        WaterRenderBodyDraw draw;
        uint32_t            flowResourceIndex = 0;
        uint32_t            vertexCount       = 0;
        uint32_t            indexCount        = 0;
        uint64_t            customMeshKey     = 0;
    };

    WaterRenderFeature *ExtractRegisteredFeature(const aurora::FramePacket &packet)
    {
        for (const auto &cmd : packet.featureCommands) {
            if (const auto *reg = std::get_if<aurora::RegisterSceneExtension>(&cmd)) {
                return static_cast<WaterRenderFeature *>(reg->extension.get());
            }
        }
        return nullptr;
    }

    bool ReadFirstDrawMeshInfo(const aurora::FrameExtensionPayload &payload, uint32_t &outIndexCount, uint64_t &outMeshKey)
    {
        constexpr size_t kRecordOffset = sizeof(SourceWireHeaderView);
        if (payload.bytes.size() < kRecordOffset + sizeof(SourceWireDrawRecordView))
            return false;
        std::memcpy(&outIndexCount, payload.bytes.data() + kRecordOffset + offsetof(SourceWireDrawRecordView, indexCount), sizeof(uint32_t));
        std::memcpy(&outMeshKey, payload.bytes.data() + kRecordOffset + offsetof(SourceWireDrawRecordView, customMeshKey), sizeof(uint64_t));
        return true;
    }
} // namespace

TEST(WaterRenderSource, AppendsMultiBodyPayloadsAndRetiresOnShutdown)
{
    std::string error;
    ASSERT_TRUE(RegisterWaterWorld(error)) << error;

    WorldPtr  world(World::CreateWorld());
    WorldDesc desc;
    desc.subSystems.push_back({Name("Water"), {}, true});
    ASSERT_TRUE(world->Build(desc)) << world->GetLastError();

    const auto oceanActor = world->CreateActor("Ocean");
    auto      *ocean      = oceanActor->AddComponent<OceanWaterComponent>();
    ASSERT_TRUE(ocean->TryAttachToWorld(error)) << error;

    const auto riverActor = world->CreateActor("River");
    auto      *river      = riverActor->AddComponent<RiverWaterComponent>();
    ASSERT_TRUE(river->TryAttachToWorld(error)) << error;

    world->StartSimulation();
    world->Tick(0.1f);

    const auto                          waterFeatureId = aurora::RenderContributorRegistry::Get()->AcquireFeatureId("aurora.water.test");
    WaterRenderSource                   source(waterFeatureId);
    aurora::SceneExtensionSourceView    views[] = {{world->GetRuntimeId(), {0, 1}}};
    aurora::SceneExtensionSourceContext context;
    context.scene           = {aurora::BuiltinRenderFeatureIndex::EDITOR_SCENE, 1};
    context.hostEpoch       = 1;
    context.shaders.sources = std::make_shared<aurora::ShaderFileSystem>();
    context.views           = views;

    aurora::FramePacket packet;
    ASSERT_FALSE(source.Append(packet, context));
    EXPECT_EQ(packet.featureCommands.size(), 1u);
    ASSERT_EQ(packet.extensions.size(), 1u);

    const auto decoded = DecodeWaterRenderFrame(packet.extensions.front());
    ASSERT_TRUE(std::holds_alternative<WaterRenderFrame>(decoded));
    const auto &frame = std::get<WaterRenderFrame>(decoded);
    EXPECT_TRUE(frame.source.has_value());
    EXPECT_EQ(frame.drawCount, 2u);
    EXPECT_EQ(frame.draws[0].bodyType, WaterBodyType::RIVER);
    EXPECT_EQ(frame.draws[1].bodyType, WaterBodyType::OCEAN);

    views[0].world = {};
    aurora::FramePacket failed;
    EXPECT_TRUE(source.Append(failed, context).has_value());
    EXPECT_TRUE(failed.extensions.empty());

    source.RequestRetire();
    std::vector<aurora::SceneExtensionRetirement> retired;
    aurora::SceneExtensionRetirementQueue::Get()->Drain(retired);
    ASSERT_EQ(retired.size(), 1u);
    EXPECT_EQ(retired.front().extension, waterFeatureId);

    world.Reset(nullptr);
    UnregisterWaterWorld();
}

TEST(WaterRenderSource, ResolvesFlowMapsHandlesLoadingAndCrossEpochReleasedResources)
{
    std::string error;
    ASSERT_TRUE(RegisterWaterWorld(error)) << error;

    WorldPtr  world(World::CreateWorld());
    WorldDesc desc;
    desc.subSystems.push_back({Name("Water"), {}, true});
    ASSERT_TRUE(world->Build(desc)) << world->GetLastError();

    const Uuid flowA = Uuid::Create();
    const Uuid flowB = Uuid::Create();
    const Uuid flowC = Uuid::Create();

    const auto riverActor = world->CreateActor("River");
    auto      *river      = riverActor->AddComponent<RiverWaterComponent>();
    RiverWaterComponentData riverData;
    riverData.flowMapAsset = TaggedAssetRef<"AuroraTexture">(flowA);
    ASSERT_TRUE(river->SetSettings(riverData));
    ASSERT_TRUE(river->TryAttachToWorld(error)) << error;

    world->StartSimulation();
    world->Tick(0.05f);

    auto imageSource             = std::make_shared<FakeFlowImageSource>();
    imageSource->entries[flowA]  = {FakeFlowImageSource::Mode::LOADING, 1u};

    const auto                          waterFeatureId = aurora::RenderContributorRegistry::Get()->AcquireFeatureId("aurora.water.test");
    WaterRenderSource                   source(waterFeatureId);
    aurora::SceneExtensionSourceView    views[] = {{world->GetRuntimeId(), {0, 1}}};
    aurora::SceneExtensionSourceContext ctx;
    ctx.scene           = {aurora::BuiltinRenderFeatureIndex::EDITOR_SCENE, 1};
    ctx.hostEpoch       = 1u;
    ctx.resources       = imageSource;
    ctx.shaders.sources = std::make_shared<aurora::ShaderFileSystem>();
    ctx.views           = views;

    WaterRenderFeature validator;

    // 1. LOADING state: succeeds with no resources and flowResourceIndex == UINT32_MAX.
    {
        aurora::FramePacket packet;
        ASSERT_FALSE(source.Append(packet, ctx));
        EXPECT_TRUE(packet.commands.empty());
        ASSERT_EQ(packet.extensions.size(), 1u);
        EXPECT_TRUE(packet.extensions.front().resources.empty());
        EXPECT_FALSE(validator.Validate(packet.extensions.front()).has_value());
    }

    // 2. READY state: attaches flowA key via L2 SceneImageResources.
    imageSource->entries[flowA] = {FakeFlowImageSource::Mode::READY, 1u};
    {
        aurora::FramePacket packet;
        ASSERT_FALSE(source.Append(packet, ctx));
        EXPECT_TRUE(packet.commands.empty());
        ASSERT_EQ(packet.extensions.size(), 1u);
        ASSERT_EQ(packet.extensions.front().resources.size(), 1u);
        EXPECT_EQ(packet.extensions.front().resources.front().product, flowA);
        EXPECT_EQ(packet.extensions.front().resources.front().revision, 1u);
        EXPECT_FALSE(validator.Validate(packet.extensions.front()).has_value());
    }

    // 3. Same host epoch & same flowA: still attaches flowA cleanly.
    {
        aurora::FramePacket packet;
        ASSERT_FALSE(source.Append(packet, ctx));
        EXPECT_TRUE(packet.commands.empty());
        ASSERT_EQ(packet.extensions.front().resources.size(), 1u);
        EXPECT_EQ(packet.extensions.front().resources.front().product, flowA);
    }

    // 4. Replace flowA with flowB in SAME host epoch: payload switches to flowB.
    imageSource->entries[flowB] = {FakeFlowImageSource::Mode::READY, 2u};
    riverData.flowMapAsset      = TaggedAssetRef<"AuroraTexture">(flowB);
    ASSERT_TRUE(river->SetSettings(riverData));
    world->Tick(0.05f);
    {
        aurora::FramePacket packet;
        ASSERT_FALSE(source.Append(packet, ctx));
        ASSERT_EQ(packet.extensions.front().resources.size(), 1u);
        EXPECT_EQ(packet.extensions.front().resources.front().product, flowB);
        EXPECT_EQ(packet.extensions.front().resources.front().revision, 2u);
    }

    // 5. Host epoch change (1 -> 2, newSession): re-registers extension with flowC.
    ctx.hostEpoch               = 2u;
    imageSource->entries[flowC] = {FakeFlowImageSource::Mode::READY, 3u};
    riverData.flowMapAsset      = TaggedAssetRef<"AuroraTexture">(flowC);
    ASSERT_TRUE(river->SetSettings(riverData));
    world->Tick(0.05f);
    {
        aurora::FramePacket packet;
        ASSERT_FALSE(source.Append(packet, ctx));
        EXPECT_EQ(packet.featureCommands.size(), 1u);
        ASSERT_EQ(packet.extensions.size(), 1u);
        ASSERT_EQ(packet.extensions.front().resources.size(), 1u);
        EXPECT_EQ(packet.extensions.front().resources.front().product, flowC);
        EXPECT_EQ(packet.extensions.front().resources.front().revision, 3u);
    }

    // 6. Host epoch change with cleared flow map: re-registers extension with no resources.
    ctx.hostEpoch          = 3u;
    riverData.flowMapAsset = {};
    ASSERT_TRUE(river->SetSettings(riverData));
    world->Tick(0.05f);
    {
        aurora::FramePacket packet;
        ASSERT_FALSE(source.Append(packet, ctx));
        EXPECT_TRUE(packet.extensions.front().resources.empty());
        EXPECT_EQ(packet.featureCommands.size(), 1u);
    }

    // 7. FAILED flow map returns RendererError.
    imageSource->entries[flowA] = {FakeFlowImageSource::Mode::FAILED, 1u};
    riverData.flowMapAsset      = TaggedAssetRef<"AuroraTexture">(flowA);
    ASSERT_TRUE(river->SetSettings(riverData));
    world->Tick(0.05f);
    {
        aurora::FramePacket packet;
        EXPECT_TRUE(source.Append(packet, ctx).has_value());
    }

    source.RequestRetire();
    std::vector<aurora::SceneExtensionRetirement> retired;
    aurora::SceneExtensionRetirementQueue::Get()->Drain(retired);
    world.Reset(nullptr);
    UnregisterWaterWorld();
}

TEST(WaterRenderSource, ResolvesConvertSceneImageFallbackAndCustomMeshesU16U32AndFailures)
{
    TempBundleScope bundle;
    std::string     error;
    ASSERT_TRUE(RegisterWaterWorld(error)) << error;

    WorldPtr  world(World::CreateWorld());
    WorldDesc desc;
    desc.subSystems.push_back({Name("Water"), {}, true});
    ASSERT_TRUE(world->Build(desc)) << world->GetLastError();

    const Uuid texId       = Uuid::Create();
    const Uuid u16Id       = Uuid::Create();
    const Uuid u32Id       = Uuid::Create();
    const Uuid missingMesh = Uuid::Create();
    ASSERT_TRUE(SaveTextureAsset(texId, bundle.bundleName));
    ASSERT_TRUE(SaveMeshAssetU16PosOnly(u16Id, bundle.bundleName));
    ASSERT_TRUE(SaveMeshAssetU32Full(u32Id, bundle.bundleName));
    const auto texHold = AssetManager::Get()->LoadAsset(texId);
    const auto u16Hold = AssetManager::Get()->LoadAsset(u16Id);
    const auto u32Hold = AssetManager::Get()->LoadAsset(u32Id);
    ASSERT_NE(texHold, nullptr);
    ASSERT_NE(u16Hold, nullptr);
    ASSERT_NE(u32Hold, nullptr);
    texHold->BlockUntilLoaded();
    u16Hold->BlockUntilLoaded();
    u32Hold->BlockUntilLoaded();
    ASSERT_TRUE(texHold->IsLoaded());
    ASSERT_TRUE(u16Hold->IsLoaded());
    ASSERT_TRUE(u32Hold->IsLoaded());

    const auto riverActor = world->CreateActor("CustomRiver");
    auto      *river      = riverActor->AddComponent<RiverWaterComponent>();
    RiverWaterComponentData riverData;
    ASSERT_TRUE(river->SetSettings(riverData));
    ASSERT_TRUE(river->TryAttachToWorld(error)) << error;

    world->StartSimulation();
    world->Tick(0.05f);

    const auto                          waterFeatureId = aurora::RenderContributorRegistry::Get()->AcquireFeatureId("aurora.water.test");
    WaterRenderSource                   source(waterFeatureId);
    aurora::SceneExtensionSourceView    views[] = {{world->GetRuntimeId(), {0, 1}}};
    aurora::SceneExtensionSourceContext ctx;
    ctx.scene           = {aurora::BuiltinRenderFeatureIndex::EDITOR_SCENE, 1};
    ctx.hostEpoch       = 1u;
    ctx.resources       = nullptr; // exercise ConvertSceneTextureData fallback
    ctx.shaders.sources = std::make_shared<aurora::ShaderFileSystem>();
    ctx.views           = views;

    WaterRenderFeature validator;

    // Baseline payload size with no custom mesh or flow map.
    size_t baselineBytes = 0;
    {
        aurora::FramePacket packet;
        ASSERT_FALSE(source.Append(packet, ctx));
        ASSERT_EQ(packet.extensions.size(), 1u);
        baselineBytes = packet.extensions.front().bytes.size();
    }

    // 1. ConvertSceneTextureData fallback + U16 mesh (POSITION only -> default NORMAL & UV1).
    riverData.flowMapAsset    = TaggedAssetRef<"AuroraTexture">(texId);
    riverData.customMeshAsset = TaggedAssetRef<"AuroraMesh">(u16Id);
    ASSERT_TRUE(river->SetSettings(riverData));
    world->Tick(0.05f);
    {
        aurora::FramePacket packet;
        ASSERT_FALSE(source.Append(packet, ctx));
        ASSERT_EQ(packet.extensions.size(), 1u);
        ASSERT_EQ(packet.extensions.front().resources.size(), 1u);
        EXPECT_EQ(packet.extensions.front().resources.front().product, texId);
        EXPECT_EQ(packet.extensions.front().bytes.size(), baselineBytes);
        EXPECT_FALSE(validator.Validate(packet.extensions.front()).has_value());
    }

    // 2. U32 mesh with POSITION + NORMAL + UV1, plus cache hit on repeated Append.
    riverData.customMeshAsset = TaggedAssetRef<"AuroraMesh">(u32Id);
    ASSERT_TRUE(river->SetSettings(riverData));
    world->Tick(0.05f);
    for (int pass = 0; pass < 2; ++pass) {
        aurora::FramePacket packet;
        ASSERT_FALSE(source.Append(packet, ctx));
        ASSERT_EQ(packet.extensions.size(), 1u);
        EXPECT_EQ(packet.extensions.front().bytes.size(), baselineBytes);
        EXPECT_FALSE(validator.Validate(packet.extensions.front()).has_value());
    }

    // 3. LOADING mesh falls back to procedural geometry without error; FAILED transitions to RendererError.
    auto *builder = new DeferredFailingMeshBuilder();
    auto  startedFuture = builder->started.get_future();
    AssetBuilderManager::Get()->RegisterBuilder(builder);
    std::error_code srcEc;
    const auto      srcRoot = bundle.root / "src";
    std::filesystem::create_directories(srcRoot, srcEc);
    NativeFileSystemPtr srcFs = new NativeFileSystem(FilePath(srcRoot));
    auto               *db    = AssetDataBase::Get();
    db->Reset();
    db->SetWorkSpaceFs(srcFs);
    ASSERT_TRUE(AssetBuilderManager::Get()->SetWorkSpaceFs(srcFs));
    {
        auto f = db->CreateOrOpenFile(FilePath("deferred.wmesh"));
        ASSERT_NE(f, nullptr);
        auto ar = f->WriteAsArchive();
        ASSERT_NE(ar, nullptr);
        const char bytes[] = "{}";
        ar->SaveRaw(bytes, 2);
        ar->Flush();
    }
    const auto registered = db->RegisterAsset("deferred.wmesh", false);
    ASSERT_NE(registered, nullptr);
    const Uuid loadingMeshId = registered->uuid;
    AssetManager::Get()->SetSourceCatalog(db);
    const auto loadingHandle = AssetManager::Get()->LoadAsset(loadingMeshId);
    ASSERT_NE(loadingHandle, nullptr);
    ASSERT_EQ(startedFuture.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    ASSERT_EQ(loadingHandle->GetStatus(), AssetBase::Status::LOADING);

    riverData.customMeshAsset = TaggedAssetRef<"AuroraMesh">(loadingMeshId);
    ASSERT_TRUE(river->SetSettings(riverData));
    world->Tick(0.05f);
    {
        aurora::FramePacket packet;
        ASSERT_FALSE(source.Append(packet, ctx));
        ASSERT_EQ(packet.extensions.size(), 1u);
        EXPECT_EQ(packet.extensions.front().bytes.size(), baselineBytes);
    }

    builder->release.set_value();
    ASSERT_EQ(loadingHandle->GetWaitHandle().wait_for(std::chrono::seconds(5)), std::future_status::ready);
    ASSERT_EQ(loadingHandle->GetStatus(), AssetBase::Status::FAILED);
    AssetManager::Get()->SetSourceCatalog(nullptr);
    AssetExecutor::Get()->WaitForAll();
    AssetBuilderManager::Get()->UnRegisterBuilder(builder);
    db->Reset();
    {
        aurora::FramePacket packet;
        EXPECT_TRUE(source.Append(packet, ctx).has_value());
    }

    // 4. Missing mesh and wrong asset type for customMeshAsset -> RendererError.
    riverData.customMeshAsset = TaggedAssetRef<"AuroraMesh">(missingMesh);
    ASSERT_TRUE(river->SetSettings(riverData));
    world->Tick(0.05f);
    {
        aurora::FramePacket packet;
        EXPECT_TRUE(source.Append(packet, ctx).has_value());
    }
    riverData.customMeshAsset = TaggedAssetRef<"AuroraMesh">(texId);
    ASSERT_TRUE(river->SetSettings(riverData));
    world->Tick(0.05f);
    {
        aurora::FramePacket packet;
        EXPECT_TRUE(source.Append(packet, ctx).has_value());
    }

    // 5. Wrong asset type for flowMapAsset (Mesh UUID used as Texture) -> RendererError.
    riverData.customMeshAsset = {};
    riverData.flowMapAsset    = TaggedAssetRef<"AuroraTexture">(u16Id);
    ASSERT_TRUE(river->SetSettings(riverData));
    world->Tick(0.05f);
    {
        aurora::FramePacket packet;
        EXPECT_TRUE(source.Append(packet, ctx).has_value());
    }

    source.RequestRetire();
    std::vector<aurora::SceneExtensionRetirement> retired;
    aurora::SceneExtensionRetirementQueue::Get()->Drain(retired);
    world.Reset(nullptr);
    UnregisterWaterWorld();
}

TEST(WaterRenderSource, ReloadsReplacedFlowMapAndCustomMeshAssets)
{
    TempBundleScope bundle;
    std::string     error;
    ASSERT_TRUE(RegisterWaterWorld(error)) << error;
    struct WorldGuard {
        WorldPtr &world;
        ~WorldGuard()
        {
            std::vector<aurora::SceneExtensionRetirement> retired;
            aurora::SceneExtensionRetirementQueue::Get()->Drain(retired);
            world.Reset(nullptr);
            UnregisterWaterWorld();
        }
    };

    WorldPtr   world(World::CreateWorld());
    WorldGuard guard{world};
    WorldDesc  desc;
    desc.subSystems.push_back({Name("Water"), {}, true});
    ASSERT_TRUE(world->Build(desc)) << world->GetLastError();

    const Uuid flowId = Uuid::Create();
    const Uuid meshId = Uuid::Create();
    ASSERT_TRUE(SaveTextureAsset(flowId, bundle.bundleName, 127u));
    ASSERT_TRUE(SaveMeshAssetU16PosOnly(meshId, bundle.bundleName));
    const auto oldTex  = AssetManager::Get()->LoadAsset(flowId);
    const auto oldMesh = AssetManager::Get()->LoadAsset(meshId);
    ASSERT_NE(oldTex, nullptr);
    ASSERT_NE(oldMesh, nullptr);
    oldTex->BlockUntilLoaded();
    oldMesh->BlockUntilLoaded();
    ASSERT_TRUE(oldTex->IsLoaded());
    ASSERT_TRUE(oldMesh->IsLoaded());

    const auto riverActor = world->CreateActor("ReloadRiver");
    auto      *river      = riverActor->AddComponent<RiverWaterComponent>();
    RiverWaterComponentData riverData;
    riverData.flowMapAsset    = TaggedAssetRef<"AuroraTexture">(flowId);
    riverData.customMeshAsset = TaggedAssetRef<"AuroraMesh">(meshId);
    ASSERT_TRUE(river->SetSettings(riverData));
    ASSERT_TRUE(river->TryAttachToWorld(error)) << error;

    world->StartSimulation();
    world->Tick(0.05f);

    const auto                          waterFeatureId = aurora::RenderContributorRegistry::Get()->AcquireFeatureId("aurora.water.test");
    WaterRenderSource                   source(waterFeatureId);
    aurora::SceneExtensionSourceView    views[] = {{world->GetRuntimeId(), {0, 1}}};
    aurora::SceneExtensionSourceContext ctx;
    ctx.scene           = {aurora::BuiltinRenderFeatureIndex::EDITOR_SCENE, 1};
    ctx.hostEpoch       = 1u;
    ctx.resources       = nullptr;
    ctx.shaders.sources = std::make_shared<aurora::ShaderFileSystem>();
    ctx.views           = views;

    aurora::FramePacket packet1;
    ASSERT_FALSE(source.Append(packet1, ctx).has_value());
    WaterRenderFeature *feature = ExtractRegisteredFeature(packet1);
    ASSERT_NE(feature, nullptr);
    ASSERT_EQ(packet1.extensions.size(), 1u);
    ASSERT_EQ(packet1.extensions.front().resources.size(), 1u);
    EXPECT_EQ(packet1.extensions.front().resources.front().product, flowId);
    const uint64_t flowRev1 = packet1.extensions.front().resources.front().revision;

    uint32_t idxCount1 = 0u;
    uint64_t meshKey1  = 0u;
    ASSERT_TRUE(ReadFirstDrawMeshInfo(packet1.extensions.front(), idxCount1, meshKey1));
    EXPECT_NE(meshKey1, 0u);
    EXPECT_TRUE(feature->HasCustomMesh(meshKey1));

    // Replace both assets in the bundle under the same UUIDs so AssetManager serves fresh instances.
    ASSERT_TRUE(SaveTextureAsset(flowId, bundle.bundleName, 200u));
    ASSERT_TRUE(SaveMeshAssetU32Full(meshId, bundle.bundleName));
    const auto newTex  = AssetManager::Get()->LoadAsset(flowId);
    const auto newMesh = AssetManager::Get()->LoadAsset(meshId);
    ASSERT_NE(newTex, nullptr);
    ASSERT_NE(newMesh, nullptr);
    newTex->BlockUntilLoaded();
    newMesh->BlockUntilLoaded();
    ASSERT_TRUE(newTex->IsLoaded());
    ASSERT_TRUE(newMesh->IsLoaded());
    ASSERT_NE(newTex->GetInstanceId(), oldTex->GetInstanceId());
    ASSERT_NE(newMesh->GetInstanceId(), oldMesh->GetInstanceId());

    aurora::FramePacket packet2;
    ASSERT_FALSE(source.Append(packet2, ctx).has_value());

    ASSERT_EQ(packet2.extensions.size(), 1u);
    ASSERT_EQ(packet2.extensions.front().resources.size(), 1u);
    EXPECT_EQ(packet2.extensions.front().resources.front().product, flowId);
    EXPECT_NE(packet2.extensions.front().resources.front().revision, flowRev1);

    uint32_t idxCount2 = 0u;
    uint64_t meshKey2  = 0u;
    ASSERT_TRUE(ReadFirstDrawMeshInfo(packet2.extensions.front(), idxCount2, meshKey2));
    EXPECT_NE(meshKey2, meshKey1);
    EXPECT_TRUE(feature->HasCustomMesh(meshKey2));

    source.RequestRetire();
}

TEST(WaterRenderSource, PrunesUnusedCustomMeshesFromRenderFeature)
{
    TempBundleScope bundle;
    std::string     error;
    ASSERT_TRUE(RegisterWaterWorld(error)) << error;
    struct WorldGuard {
        WorldPtr &world;
        ~WorldGuard()
        {
            std::vector<aurora::SceneExtensionRetirement> retired;
            aurora::SceneExtensionRetirementQueue::Get()->Drain(retired);
            world.Reset(nullptr);
            UnregisterWaterWorld();
        }
    };

    WorldPtr   world(World::CreateWorld());
    WorldGuard guard{world};
    WorldDesc  desc;
    desc.subSystems.push_back({Name("Water"), {}, true});
    ASSERT_TRUE(world->Build(desc)) << world->GetLastError();

    const Uuid meshId = Uuid::Create();
    ASSERT_TRUE(SaveMeshAssetU16PosOnly(meshId, bundle.bundleName));
    const auto meshHold = AssetManager::Get()->LoadAsset(meshId);
    ASSERT_NE(meshHold, nullptr);
    meshHold->BlockUntilLoaded();
    ASSERT_TRUE(meshHold->IsLoaded());

    const auto riverActor = world->CreateActor("PruneRiver");
    auto      *river      = riverActor->AddComponent<RiverWaterComponent>();
    RiverWaterComponentData riverData;
    riverData.customMeshAsset = TaggedAssetRef<"AuroraMesh">(meshId);
    ASSERT_TRUE(river->SetSettings(riverData));
    ASSERT_TRUE(river->TryAttachToWorld(error)) << error;

    world->StartSimulation();
    world->Tick(0.05f);

    const auto                          waterFeatureId = aurora::RenderContributorRegistry::Get()->AcquireFeatureId("aurora.water.test");
    WaterRenderSource                   source(waterFeatureId);
    aurora::SceneExtensionSourceView    views[] = {{world->GetRuntimeId(), {0, 1}}};
    aurora::SceneExtensionSourceContext ctx;
    ctx.scene           = {aurora::BuiltinRenderFeatureIndex::EDITOR_SCENE, 1};
    ctx.hostEpoch       = 1u;
    ctx.resources       = nullptr;
    ctx.shaders.sources = std::make_shared<aurora::ShaderFileSystem>();
    ctx.views           = views;

    aurora::FramePacket packet1;
    ASSERT_FALSE(source.Append(packet1, ctx).has_value());
    WaterRenderFeature *feature = ExtractRegisteredFeature(packet1);
    ASSERT_NE(feature, nullptr);
    uint32_t idxCount1 = 0u;
    uint64_t oldKey    = 0u;
    ASSERT_TRUE(ReadFirstDrawMeshInfo(packet1.extensions.front(), idxCount1, oldKey));
    ASSERT_NE(oldKey, 0u);
    EXPECT_TRUE(feature->HasCustomMesh(oldKey));

    // Stop referencing custom mesh; next Append must prune oldKey from WaterRenderFeature.
    riverData.customMeshAsset = {};
    ASSERT_TRUE(river->SetSettings(riverData));
    world->Tick(0.05f);

    aurora::FramePacket packet2;
    ASSERT_FALSE(source.Append(packet2, ctx).has_value());
    EXPECT_FALSE(feature->HasCustomMesh(oldKey));

    source.RequestRetire();
}

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    auto *ctx = SerializationContext::Get();
    sky::content::RegisterContentAssets(ctx);
    aurora::RegisterAuroraAssetTypes(ctx);
    RegisterWaterMetadata(ctx);
    ReflectWaterBodyComponents(ctx);
    return RUN_ALL_TESTS();
}
