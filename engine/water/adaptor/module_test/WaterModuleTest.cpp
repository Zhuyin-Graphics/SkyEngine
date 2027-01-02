//
// Created on 2026/12/17.
//

#include <aurora/adaptor/assets/ImageAsset.h>
#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/adaptor/renderer/AssetResourceFeeder.h>
#include <aurora/adaptor/renderer/SceneRenderExtensionSourceRegistry.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/SceneExtensionRetirementQueue.h>
#include <aurora/rhi/VertexSemantic.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/file/FileSystem.h>
#include <core/math/Transform.h>
#include <filesystem>
#include <framework/application/ModuleManager.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/asset/AssetRef.h>
#include <framework/interface/Interface.h>
#include <framework/platform/PlatformBase.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/Actor.h>
#include <framework/world/Component.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <gtest/gtest.h>
#include <water/IWaterSession.h>
#include <water/body/RiverWaterBody.h>
#include <water/body/WaterfallWaterBody.h>

#if WATER_TEST_WEATHER
    #include <weather/IWeatherSession.h>
#endif

using namespace sky;
using namespace sky::water;

namespace {
    struct ModuleTempBundleScope {
        std::filesystem::path root;
        std::string           bundleName;

        ModuleTempBundleScope()
        {
            std::error_code err;
            root       = std::filesystem::temp_directory_path(err) / ("sky-water-mod-" + Uuid::Create().ToString());
            bundleName = "water-mod-" + Uuid::Create().ToString();
            std::filesystem::create_directories(root, err);
            NativeFileSystemPtr fs = new NativeFileSystem(FilePath(root));
            AssetManager::Get()->AddAssetProductBundle(new AssetProductBundle(fs, bundleName));
        }

        ~ModuleTempBundleScope()
        {
            AssetManager::Get()->ResetRuntimeState();
            std::error_code err;
            std::filesystem::remove_all(root, err);
        }
    };

    bool SaveModuleTestMesh(const Uuid &id, const std::string &bundleName)
    {
        auto asset = std::static_pointer_cast<Asset<aurora::Mesh>>(
            AssetManager::Get()->CreateBuildAsset(id, Name(AssetTraits<aurora::Mesh>::ASSET_TYPE.data())));
        if (!asset)
            return false;
        const float                 verts[9]   = {0.f, 0.f, 0.f, 5.f, 0.f, 0.f, 0.f, 0.f, 5.f};
        const uint16_t              indices[3] = {0u, 1u, 2u};
        const std::vector<uint8_t>  vBytes(reinterpret_cast<const uint8_t *>(verts),
                                           reinterpret_cast<const uint8_t *>(verts) + sizeof(verts));
        const std::vector<uint8_t>  iBytes(reinterpret_cast<const uint8_t *>(indices),
                                           reinterpret_cast<const uint8_t *>(indices) + sizeof(indices));
        auto &data        = asset->Data();
        data.vertexStride = 12u;
        data.vertexCount  = 3u;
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

    bool SaveModuleTestTexture(const Uuid &id, const std::string &bundleName)
    {
        auto asset = std::static_pointer_cast<Asset<aurora::Texture>>(
            AssetManager::Get()->CreateBuildAsset(id, Name(AssetTraits<aurora::Texture>::ASSET_TYPE.data())));
        if (!asset)
            return false;
        const std::vector<uint8_t> pixels(16u, 127u);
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
} // namespace

TEST(WaterModules, ProcessMetadataSurvivesManagerReplacementAndLiveSessionShutdown)
{
    struct PlatformScope {
        ~PlatformScope()
        {
            Platform::Get()->Shutdown();
        }
    } platform;
    ASSERT_TRUE(Platform::Get()->Init({}));
    EXPECT_EQ(ModuleManager::GetBuildOption("SKY_BUILD_WATER"), std::optional<bool>(true));

    for (uint32_t attempt = 0; attempt < 2; ++attempt) {
        ModuleManager manager;
        ASSERT_TRUE(manager.RegisterModule({"Water.Metadata", {}}));
        ASSERT_TRUE(manager.RegisterModule({"Water.World", {"Water.Metadata"}}));
        ASSERT_TRUE(manager.RegisterModule({"Aurora.Metadata", {"Animation.GraphAssets"}}));
        ASSERT_TRUE(manager.RegisterModule({"Aurora.Render", {"Aurora.Metadata"}}));
        ASSERT_TRUE(manager.RegisterModule({"Water.Render", {"Water.Metadata", "Water.World", "Aurora.Render"}}));
#if WATER_TEST_WEATHER
        ASSERT_TRUE(manager.RegisterModule({"Weather.Metadata", {}}));
        ASSERT_TRUE(manager.RegisterModule({"Weather.World", {"Weather.Metadata"}}));
#endif
        ASSERT_TRUE(manager.TopoSort());
        StartArguments arguments;
        arguments.args = {"Water.ModuleTest", "--aurora-provider-only"};
        ASSERT_TRUE(manager.LoadModules(arguments));
        ASSERT_TRUE(manager.IsModuleInitialized("Water.World"));
        ASSERT_TRUE(manager.IsModuleInitialized("Water.Render"));
        EXPECT_FALSE(aurora::SceneRenderExtensionSourceRegistry::Get()->Empty());
        ASSERT_TRUE(manager.StartModules());
        ASSERT_TRUE(WorldSubSystemRegistry::Get().IsRegistered(Name("Water")));

        auto *serCtx = SerializationContext::Get();
        EXPECT_NE(serCtx->FindType("CustomMeshSettings"), nullptr);
        EXPECT_NE(serCtx->FindType("InfiniteOceanMeshSettings"), nullptr);
        EXPECT_NE(serCtx->FindType("WaterDebugView"), nullptr);
        EXPECT_NE(serCtx->FindType("RiverWaterComponent"), nullptr);
        EXPECT_NE(serCtx->FindType("WaterfallWaterComponent"), nullptr);

        auto *provider = Interface<IWaterWorldProvider>::Get()->GetApi();
        ASSERT_NE(provider, nullptr);

        ModuleTempBundleScope bundle;
        const Uuid            meshId = Uuid::Create();
        const Uuid            flowId = Uuid::Create();
        ASSERT_TRUE(SaveModuleTestMesh(meshId, bundle.bundleName));
        ASSERT_TRUE(SaveModuleTestTexture(flowId, bundle.bundleName));
        auto meshHold = AssetManager::Get()->LoadAsset(meshId);
        auto flowHold = AssetManager::Get()->LoadAsset(flowId);
        ASSERT_NE(meshHold, nullptr);
        ASSERT_NE(flowHold, nullptr);
        meshHold->BlockUntilLoaded();
        flowHold->BlockUntilLoaded();
        ASSERT_TRUE(meshHold->IsLoaded());
        ASSERT_TRUE(flowHold->IsLoaded());

        WorldPtr  world(World::CreateWorld());
        WorldDesc desc;
        desc.subSystems.push_back({Name("Water"), {}, true});
#if WATER_TEST_WEATHER
        desc.subSystems.push_back({Name("Weather"), {}, true});
#endif
        ASSERT_TRUE(world->Build(desc)) << world->GetLastError();

        // Author Ocean, River (custom mesh + flow map + transform), and Waterfall through reflected components.
        auto *oceanActor = world->CreateActor("ModuleOcean");
        ASSERT_NE(oceanActor->AddComponent(MakeComponentTypeId("OceanWaterComponent")), nullptr);

        auto *riverActor = world->CreateActor("ModuleRiver");
        auto *riverXform = riverActor->GetComponent<TransformComponent>();
        ASSERT_NE(riverXform, nullptr);
        riverXform->SetWorldTranslation({80.f, 2.f, -20.f});
        auto *riverComp = riverActor->AddComponent(MakeComponentTypeId("RiverWaterComponent"));
        ASSERT_NE(riverComp, nullptr);
        RiverBodyParams riverParams;
        riverParams.surfaceElevation = 3.f;
        riverParams.flowMapStrength  = 0.8f;
        ASSERT_TRUE(riverComp->SetPersistentField("params", Any(riverParams)));
        ASSERT_TRUE(riverComp->SetPersistentField("customMeshAsset", Any(TaggedAssetRef<"AuroraMesh">(meshId))));
        ASSERT_TRUE(riverComp->SetPersistentField("flowMapAsset", Any(TaggedAssetRef<"AuroraTexture">(flowId))));

        auto *wfActor = world->CreateActor("ModuleWaterfall");
        auto *wfXform = wfActor->GetComponent<TransformComponent>();
        ASSERT_NE(wfXform, nullptr);
        wfXform->SetWorldTranslation({-50.f, 1.f, 40.f});
        auto *wfComp = wfActor->AddComponent(MakeComponentTypeId("WaterfallWaterComponent"));
        ASSERT_NE(wfComp, nullptr);
        WaterfallBodyParams wfParams;
        wfParams.topElevation = 14.f;
        wfParams.dropHeight   = 10.f;
        ASSERT_TRUE(wfComp->SetPersistentField("params", Any(wfParams)));
        ASSERT_TRUE(wfComp->SetPersistentField("customMeshAsset", Any(TaggedAssetRef<"AuroraMesh">(meshId))));
        ASSERT_TRUE(wfComp->SetPersistentField("flowMapAsset", Any(TaggedAssetRef<"AuroraTexture">(flowId))));

        const auto result = provider->Resolve(world->GetRuntimeId());
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<IWaterSession>>(result));
        const auto session = std::get<std::shared_ptr<IWaterSession>>(result);

        world->StartSimulation();
        world->Tick(0.05f);
        EXPECT_EQ(session->AcquireSnapshot()->stamp.tick, 1u);

        WaterRenderFrame authoredFrame;
        ASSERT_FALSE(provider->BuildAuthoredRenderFrame(world->GetRuntimeId(), 0.2, nullptr, authoredFrame));
        EXPECT_EQ(authoredFrame.drawCount, 3u);

        auto                                resourceHost = aurora::RenderResourceHost::Create();
        auto                                feeder       = std::make_shared<aurora::AssetResourceFeeder>(resourceHost);
        aurora::SceneExtensionSourceView    views[]      = {{world->GetRuntimeId(), {0, 1}}};
        aurora::SceneExtensionSourceContext extCtx;
        extCtx.scene           = {aurora::BuiltinRenderFeatureIndex::EDITOR_SCENE, 1};
        extCtx.hostEpoch       = 1u;
        extCtx.renderer        = {.backend = aurora::API::VULKAN};
        extCtx.resources       = feeder;
        extCtx.shaders.sources = std::make_shared<aurora::ShaderFileSystem>();
        extCtx.views           = views;

        aurora::FramePacket packet;
        const auto          appendErr = aurora::SceneRenderExtensionSourceRegistry::Get()->Append(packet, extCtx);
        ASSERT_FALSE(appendErr.has_value()) << appendErr->message;
        ASSERT_EQ(packet.featureCommands.size(), 1u);
        ASSERT_EQ(packet.extensions.size(), 1u);
        EXPECT_EQ(packet.extensions.front().resources.size(), 1u);
        EXPECT_EQ(packet.extensions.front().resources.front().product, flowId);

        const auto *regCmd = std::get_if<aurora::RegisterSceneExtension>(&packet.featureCommands.front());
        ASSERT_NE(regCmd, nullptr);
        const auto &regFeature = regCmd->extension;
        ASSERT_NE(regFeature, nullptr);
        EXPECT_EQ(regFeature->GetName(), Name("water.surface"));
        EXPECT_EQ(regFeature->GetOrder(), 75u);
        EXPECT_FALSE(regFeature->Validate(packet.extensions.front()).has_value());

        WaterCheckpoint checkpoint;
        ASSERT_FALSE(session->Save(checkpoint));
        ASSERT_FALSE(session->Restore(checkpoint));
        EXPECT_EQ(session->AcquireSnapshot()->stamp.clockRevision, 1u);

        std::vector<aurora::SceneExtensionRetirement> retired;
        aurora::SceneExtensionRetirementQueue::Get()->Drain(retired);
        meshHold.reset();
        flowHold.reset();
        AssetManager::Get()->ResetRuntimeState();
        world.Reset(nullptr);
        ASSERT_TRUE(manager.UnLoadModules());
        EXPECT_TRUE(aurora::SceneRenderExtensionSourceRegistry::Get()->Empty());
        EXPECT_FALSE(Interface<IWaterWorldProvider>::Get()->GetApi());
        EXPECT_TRUE(session->AcquireSnapshot()->stopped);
        EXPECT_TRUE(std::holds_alternative<WaterError>(session->Enqueue({WaterCommandType::PAUSE})));
    }
}
