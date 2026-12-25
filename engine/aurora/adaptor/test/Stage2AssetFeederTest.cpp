#include <aurora/adaptor/assets/ImageAsset.h>
#include <aurora/adaptor/assets/MaterialAsset.h>
#include <aurora/adaptor/assets/MaterialInstanceAsset.h>
#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/adaptor/renderer/AssetResourceFeeder.h>
#include <aurora/adaptor/renderer/RenderSceneBridge.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/rhi/VertexSemantic.h>
#include <core/file/FileSystem.h>
#include <core/math/GeometryGenerator.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    template <class T>
    struct TestLoadedAsset final : Asset<T> {
        TestLoadedAsset(const Uuid &id, uint64_t rev, AssetBase::Status st = AssetBase::Status::LOADED)
        {
            this->SetUuid(id);
            this->SetType(Name(AssetTraits<T>::ASSET_TYPE.data()));
            this->revision = rev;
            this->status.store(st, std::memory_order_release);
        }
    };

    std::shared_ptr<TestLoadedAsset<Mesh>> MakeMeshAsset(const Uuid &id, uint64_t rev, float cubeSize = 1.0f)
    {
        auto            asset   = std::make_shared<TestLoadedAsset<Mesh>>(id, rev);
        GeometryStreams streams = GenerateCube(cubeSize);

        MeshAssetData &data = asset->Data();
        data.vertexCount    = static_cast<uint32_t>(streams.positions.size());
        data.vertexStride   = sizeof(Vector3);
        data.vertexSize     = static_cast<uint64_t>(streams.positions.size()) * sizeof(Vector3);
        data.vertexOffset   = 0u;
        data.vertexData.resize(static_cast<size_t>(data.vertexSize));
        std::memcpy(data.vertexData.data(), streams.positions.data(), static_cast<size_t>(data.vertexSize));

        std::vector<uint16_t> idx16;
        idx16.reserve(streams.indices.size());
        for (uint32_t idx : streams.indices) {
            idx16.push_back(static_cast<uint16_t>(idx));
        }
        data.indexCount  = static_cast<uint32_t>(idx16.size());
        data.indexType   = static_cast<uint32_t>(IndexType::U16);
        data.indexSize   = static_cast<uint64_t>(idx16.size()) * sizeof(uint16_t);
        data.indexOffset = data.vertexSize;
        data.indexData.resize(static_cast<size_t>(data.indexSize));
        std::memcpy(data.indexData.data(), idx16.data(), static_cast<size_t>(data.indexSize));

        data.attributes.push_back({.semantic      = static_cast<uint8_t>(VertexSemantic::POSITION),
                                   .semanticIndex = 0u,
                                   .reserved      = 0u,
                                   .format        = static_cast<uint32_t>(Format::F_RGB32),
                                   .offset        = 0u});
        data.subMeshes.push_back({.indexOffset = 0u, .indexCount = data.indexCount, .materialIndex = 0u});
        const float half = cubeSize * 0.5f;
        data.bounds      = BoundingBoxSphere{{0.f, 0.f, 0.f}, {half, half, half}};

        // Populate product bulk matching vertexOffset/indexOffset for bulk-backed readers as well.
        std::vector<uint8_t> bulk(static_cast<size_t>(data.vertexSize + data.indexSize));
        std::memcpy(bulk.data(), data.vertexData.data(), static_cast<size_t>(data.vertexSize));
        std::memcpy(bulk.data() + data.indexOffset, data.indexData.data(), static_cast<size_t>(data.indexSize));
        asset->AddBulk(bulk.data(), bulk.size());
        return asset;
    }

    std::shared_ptr<TestLoadedAsset<Texture>> MakeTextureAsset(const Uuid &id, uint64_t rev, uint8_t fillByte)
    {
        auto            asset = std::make_shared<TestLoadedAsset<Texture>>(id, rev);
        ImageAssetData &data  = asset->Data();
        data.version          = ImageAssetData::CURRENT_VERSION;
        data.format           = PixelFormat::RGBA8_UNORM;
        data.type             = ImageAssetType::TEXTURE_2D;
        data.width            = 4u;
        data.height           = 4u;
        data.depth            = 1u;
        data.mipLevels        = 1u;
        data.arrayLayers      = 1u;
        data.dataSize         = 4u * 4u * 4u;
        data.slices.push_back({.offset = 0u, .size = 64u, .mipLevel = 0u, .layer = 0u, .depth = 0u});
        data.rawData.assign(64u, fillByte);
        asset->AddBulk(data.rawData.data(), data.rawData.size());
        return asset;
    }

    std::shared_ptr<TestLoadedAsset<Material>> MakeMaterialAsset(const Uuid &id, uint64_t rev, const Uuid &defaultTexId, const Vector4 &tint)
    {
        auto               asset = std::make_shared<TestLoadedAsset<Material>>(id, rev);
        MaterialAssetData &data  = asset->Data();
        data.version             = MaterialAssetData::CURRENT_VERSION;

        MaterialTechniqueData tech;
        tech.tag                                   = "opaque";
        tech.program.vertex                        = {.relativePath = "aurora/materials/Unlit.slang", .entry = "VSMain"};
        tech.program.fragment                      = {.relativePath = "aurora/materials/Unlit.slang", .entry = "FSMain"};
        tech.renderState.depthStencil.depthTest    = true;
        tech.renderState.depthStencil.depthWrite   = true;
        tech.renderState.depthStencil.compareOp    = CompareOp::LESS_OR_EQUAL;
        data.techniques.push_back(std::move(tech));

        data.properties.push_back({"tint", MaterialPropertyType::FLOAT4, tint});
        if (defaultTexId) {
            data.properties.push_back({"albedoTex", MaterialPropertyType::TEXTURE2D, defaultTexId});
        }
        return asset;
    }

    std::shared_ptr<TestLoadedAsset<MaterialInstance>>
    MakeMaterialInstanceAsset(const Uuid &id, uint64_t rev, const Uuid &parentMatId, const Uuid &overrideTexId, const Vector4 &tint)
    {
        auto                       asset = std::make_shared<TestLoadedAsset<MaterialInstance>>(id, rev);
        MaterialInstanceAssetData &data  = asset->Data();
        data.version                     = MaterialInstanceAssetData::CURRENT_VERSION;
        data.material                    = parentMatId;
        data.valueOverrides.push_back({"tint", MaterialPropertyType::FLOAT4, tint});
        if (overrideTexId) {
            data.textureOverrides.push_back({"albedoTex", overrideTexId});
        }
        return asset;
    }

    class InMemoryAssetStore final {
    public:
        void Put(const AssetPtr &asset)
        {
            std::lock_guard lock(mutex);
            table[asset->GetUuid()] = asset;
        }

        std::function<AssetPtr(const Uuid &)> Loader()
        {
            return [this](const Uuid &id) -> AssetPtr {
                std::lock_guard lock(mutex);
                const auto      it = table.find(id);
                return it != table.end() ? it->second : AssetPtr{};
            };
        }

    private:
        std::mutex                         mutex;
        std::unordered_map<Uuid, AssetPtr> table;
    };

    RendererInfo MakeTestRendererInfo()
    {
        RendererInfo info;
        info.backend     = API::VULKAN;
        info.deviceEpoch = 11u;
        return info;
    }

    size_t CountOpsForAsset(std::span<const ResourceOp> ops, ResourceOpKind kind, const Uuid &assetKey)
    {
        size_t n = 0u;
        for (const auto &op : ops) {
            if (op.kind == kind && op.assetKey == assetKey) {
                ++n;
            }
        }
        return n;
    }

    size_t CountOpsForKind(std::span<const ResourceOp> ops, ResourceOpKind kind)
    {
        size_t n = 0u;
        for (const auto &op : ops) {
            if (op.kind == kind) {
                ++n;
            }
        }
        return n;
    }

} // namespace

TEST(Stage2AssetFeederTest, CrossConsumerDeduplicationSharesHandleAndPreventsDuplicateUploads)
{
    auto               host = RenderResourceHost::Create();
    InMemoryAssetStore store;

    const Uuid meshId = Uuid::Create();
    const Uuid texId  = Uuid::Create();
    const Uuid matId  = Uuid::Create();
    const Uuid instId = Uuid::Create();

    store.Put(MakeMeshAsset(meshId, 1u));
    store.Put(MakeTextureAsset(texId, 1u, 0x99u));
    store.Put(MakeMaterialAsset(matId, 1u, texId, Vector4{1.f, 0.2f, 0.3f, 1.f}));
    store.Put(MakeMaterialInstanceAsset(instId, 1u, matId, texId, Vector4{0.1f, 0.9f, 0.2f, 1.f}));

    AssetResourceFeeder feeder(host, {}, store.Loader());
    const RendererInfo  info = MakeTestRendererInfo();

    // Main viewport + two preview sessions acquire the exact same assets through one shared feeder.
    auto mMain = feeder.AcquireMesh(meshId, info);
    auto mPre1 = feeder.AcquireMesh(meshId, info);
    auto mPre2 = feeder.AcquireMesh(meshId, info);
    ASSERT_TRUE(std::holds_alternative<RenderMesh>(mMain));
    ASSERT_TRUE(std::holds_alternative<RenderMesh>(mPre1));
    ASSERT_TRUE(std::holds_alternative<RenderMesh>(mPre2));

    const MeshResHandle sharedMeshHandle = std::get<RenderMesh>(mMain).GetHandle();
    EXPECT_TRUE(sharedMeshHandle.IsValid());
    EXPECT_EQ(std::get<RenderMesh>(mPre1).GetHandle(), sharedMeshHandle);
    EXPECT_EQ(std::get<RenderMesh>(mPre2).GetHandle(), sharedMeshHandle);

    auto tMain = feeder.AcquireTexture(texId, info, SceneImageUsage::MATERIAL);
    auto tPre1 = feeder.AcquireTexture(texId, info, SceneImageUsage::MATERIAL);
    ASSERT_TRUE(std::holds_alternative<RenderTexture>(tMain));
    ASSERT_TRUE(std::holds_alternative<RenderTexture>(tPre1));
    const TextureResHandle sharedTexHandle = std::get<RenderTexture>(tMain).GetHandle();
    EXPECT_EQ(std::get<RenderTexture>(tPre1).GetHandle(), sharedTexHandle);

    auto matMain = feeder.AcquireMaterial(matId, info);
    auto matPre1 = feeder.AcquireMaterial(matId, info);
    ASSERT_TRUE(std::holds_alternative<RenderMaterial>(matMain));
    ASSERT_TRUE(std::holds_alternative<RenderMaterial>(matPre1));
    const MaterialTemplateResHandle sharedMatHandle = std::get<RenderMaterial>(matMain).GetHandle();
    EXPECT_EQ(std::get<RenderMaterial>(matPre1).GetHandle(), sharedMatHandle);

    auto instMain = feeder.AcquireMaterialInstance(instId, info);
    auto instPre1 = feeder.AcquireMaterialInstance(instId, info);
    ASSERT_TRUE(std::holds_alternative<RenderMaterialInstance>(instMain));
    ASSERT_TRUE(std::holds_alternative<RenderMaterialInstance>(instPre1));
    const MaterialInstanceResHandle sharedInstHandle = std::get<RenderMaterialInstance>(instMain).GetHandle();
    EXPECT_EQ(std::get<RenderMaterialInstance>(instPre1).GetHandle(), sharedInstHandle);
    EXPECT_EQ(std::get<RenderMaterialInstance>(instMain).GetTemplateHandle(), sharedMatHandle);

    EXPECT_EQ(feeder.GetCachedMeshCount(), 1u);
    EXPECT_EQ(feeder.GetCachedTextureCount(), 1u);
    EXPECT_EQ(feeder.GetCachedMaterialCount(), 1u);
    EXPECT_EQ(feeder.GetCachedMaterialInstanceCount(), 1u);

    // Exactly one GPU create op per unique asset: zero duplicate uploads.
    auto ops = host->DrainPendingOps();
    EXPECT_EQ(CountOpsForKind(ops, ResourceOpKind::CREATE_MESH), 1u);
    EXPECT_EQ(CountOpsForKind(ops, ResourceOpKind::CREATE_TEXTURE), 1u);
    EXPECT_EQ(CountOpsForKind(ops, ResourceOpKind::CREATE_MATERIAL_TEMPLATE), 1u);
    EXPECT_GE(CountOpsForKind(ops, ResourceOpKind::CREATE_MATERIAL_INSTANCE), 1u);

    // Dropping preview consumer proxies must NOT prematurely release handles retained by main + feeder.
    mPre1    = RenderMesh{};
    mPre2    = RenderMesh{};
    tPre1    = RenderTexture{};
    matPre1  = RenderMaterial{};
    instPre1 = RenderMaterialInstance{};

    EXPECT_GE(host->GetHostRefCount(sharedMeshHandle), 1u);
    EXPECT_GE(host->GetHostRefCount(sharedTexHandle), 1u);
    EXPECT_GE(host->GetHostRefCount(sharedMatHandle), 1u);
    EXPECT_GE(host->GetHostRefCount(sharedInstHandle), 1u);
    auto afterDrop = host->DrainPendingOps();
    EXPECT_EQ(CountOpsForKind(afterDrop, ResourceOpKind::RELEASE_MESH), 0u);
    EXPECT_EQ(CountOpsForKind(afterDrop, ResourceOpKind::RELEASE_TEXTURE), 0u);
    EXPECT_EQ(CountOpsForKind(afterDrop, ResourceOpKind::RELEASE_MATERIAL_TEMPLATE), 0u);
    EXPECT_EQ(CountOpsForKind(afterDrop, ResourceOpKind::RELEASE_MATERIAL_INSTANCE), 0u);
}

TEST(Stage2AssetFeederTest, TracksTruePerAssetRevisionIndependentlyAcrossSiblings)
{
    auto               host = RenderResourceHost::Create();
    InMemoryAssetStore store;

    const Uuid meshA = Uuid::Create();
    const Uuid meshB = Uuid::Create();
    const Uuid texA  = Uuid::Create();
    const Uuid texB  = Uuid::Create();

    store.Put(MakeMeshAsset(meshA, 3u, 1.0f));
    store.Put(MakeMeshAsset(meshB, 7u, 2.0f));
    store.Put(MakeTextureAsset(texA, 2u, 0x11u));
    store.Put(MakeTextureAsset(texB, 9u, 0x22u));

    AssetResourceFeeder feeder(host, {}, store.Loader());
    const RendererInfo  info = MakeTestRendererInfo();

    EXPECT_EQ(feeder.GetTrackedRevision(Uuid::Create()), 0u);
    ASSERT_TRUE(std::holds_alternative<RenderMesh>(feeder.AcquireMesh(meshA, info)));
    ASSERT_TRUE(std::holds_alternative<RenderMesh>(feeder.AcquireMesh(meshB, info)));
    ASSERT_TRUE(std::holds_alternative<RenderTexture>(feeder.AcquireTexture(texA, info)));
    ASSERT_TRUE(std::holds_alternative<RenderTexture>(feeder.AcquireTexture(texB, info)));

    EXPECT_EQ(feeder.GetTrackedRevision(meshA), 3u);
    EXPECT_EQ(feeder.GetTrackedRevision(meshB), 7u);
    EXPECT_EQ(feeder.GetTrackedRevision(texA), 2u);
    EXPECT_EQ(feeder.GetTrackedRevision(texB), 9u);

    // Reload ONLY meshA to revision 4; sibling revisions must stay completely untouched.
    store.Put(MakeMeshAsset(meshA, 4u, 1.5f));
    feeder.Invalidate(meshA);
    ASSERT_TRUE(std::holds_alternative<RenderMesh>(feeder.AcquireMesh(meshA, info)));
    ASSERT_TRUE(std::holds_alternative<RenderMesh>(feeder.AcquireMesh(meshB, info)));

    EXPECT_EQ(feeder.GetTrackedRevision(meshA), 4u);
    EXPECT_EQ(feeder.GetTrackedRevision(meshB), 7u);
    EXPECT_EQ(feeder.GetTrackedRevision(texA), 2u);
    EXPECT_EQ(feeder.GetTrackedRevision(texB), 9u);
}

TEST(Stage2AssetFeederTest, TargetedInvalidateHotReloadsChangedUuidAndDependentInstancesPreservingHandles)
{
    auto               host = RenderResourceHost::Create();
    InMemoryAssetStore store;

    const Uuid meshA = Uuid::Create();
    const Uuid meshB = Uuid::Create();
    const Uuid texA  = Uuid::Create();
    const Uuid texB  = Uuid::Create();
    const Uuid matA  = Uuid::Create();
    const Uuid matB  = Uuid::Create();
    const Uuid instA = Uuid::Create();
    const Uuid instB = Uuid::Create();

    store.Put(MakeMeshAsset(meshA, 1u, 1.0f));
    store.Put(MakeMeshAsset(meshB, 1u, 2.0f));
    store.Put(MakeTextureAsset(texA, 1u, 0x33u));
    store.Put(MakeTextureAsset(texB, 1u, 0x44u));
    store.Put(MakeMaterialAsset(matA, 1u, texA, Vector4{1.f, 0.f, 0.f, 1.f}));
    store.Put(MakeMaterialAsset(matB, 1u, texB, Vector4{0.f, 0.f, 1.f, 1.f}));
    store.Put(MakeMaterialInstanceAsset(instA, 1u, matA, texA, Vector4{1.f, 1.f, 0.f, 1.f}));
    store.Put(MakeMaterialInstanceAsset(instB, 1u, matB, texB, Vector4{0.f, 1.f, 1.f, 1.f}));

    AssetResourceFeeder feeder(host, {}, store.Loader());
    const RendererInfo  info = MakeTestRendererInfo();

    const MeshResHandle             hMeshA = std::get<RenderMesh>(feeder.AcquireMesh(meshA, info)).GetHandle();
    const MeshResHandle             hMeshB = std::get<RenderMesh>(feeder.AcquireMesh(meshB, info)).GetHandle();
    const TextureResHandle          hTexA  = std::get<RenderTexture>(feeder.AcquireTexture(texA, info)).GetHandle();
    const TextureResHandle          hTexB  = std::get<RenderTexture>(feeder.AcquireTexture(texB, info)).GetHandle();
    const MaterialTemplateResHandle hMatA  = std::get<RenderMaterial>(feeder.AcquireMaterial(matA, info)).GetHandle();
    const MaterialTemplateResHandle hMatB  = std::get<RenderMaterial>(feeder.AcquireMaterial(matB, info)).GetHandle();
    const MaterialInstanceResHandle hInstA = std::get<RenderMaterialInstance>(feeder.AcquireMaterialInstance(instA, info)).GetHandle();
    const MaterialInstanceResHandle hInstB = std::get<RenderMaterialInstance>(feeder.AcquireMaterialInstance(instB, info)).GetHandle();
    (void)host->DrainPendingOps();

    // 1. Targeted mesh invalidation hot-reloads ONLY meshA on its existing logical handle.
    store.Put(MakeMeshAsset(meshA, 2u, 3.0f));
    feeder.Invalidate(meshA);
    auto mA2 = feeder.AcquireMesh(meshA, info);
    auto mB2 = feeder.AcquireMesh(meshB, info);
    ASSERT_TRUE(std::holds_alternative<RenderMesh>(mA2));
    ASSERT_TRUE(std::holds_alternative<RenderMesh>(mB2));
    EXPECT_EQ(std::get<RenderMesh>(mA2).GetHandle(), hMeshA);
    EXPECT_EQ(std::get<RenderMesh>(mB2).GetHandle(), hMeshB);
    EXPECT_EQ(feeder.GetCachedMeshCount(), 2u);
    {
        auto ops = host->DrainPendingOps();
        EXPECT_GE(CountOpsForAsset(ops, ResourceOpKind::HOT_RELOAD_MESH, meshA), 1u);
        EXPECT_EQ(CountOpsForAsset(ops, ResourceOpKind::HOT_RELOAD_MESH, meshB), 0u);
        EXPECT_EQ(CountOpsForKind(ops, ResourceOpKind::HOT_RELOAD_TEXTURE), 0u);
        EXPECT_EQ(CountOpsForKind(ops, ResourceOpKind::RELEASE_MESH), 0u);
    }

    // 2. Targeted texture invalidation hot-reloads ONLY texA on its existing logical handle.
    store.Put(MakeTextureAsset(texA, 2u, 0x77u));
    feeder.Invalidate(texA);
    auto tA2 = feeder.AcquireTexture(texA, info);
    auto tB2 = feeder.AcquireTexture(texB, info);
    ASSERT_TRUE(std::holds_alternative<RenderTexture>(tA2));
    ASSERT_TRUE(std::holds_alternative<RenderTexture>(tB2));
    EXPECT_EQ(std::get<RenderTexture>(tA2).GetHandle(), hTexA);
    EXPECT_EQ(std::get<RenderTexture>(tB2).GetHandle(), hTexB);
    EXPECT_EQ(feeder.GetCachedTextureCount(), 2u);
    {
        auto ops = host->DrainPendingOps();
        EXPECT_GE(CountOpsForAsset(ops, ResourceOpKind::HOT_RELOAD_TEXTURE, texA), 1u);
        EXPECT_EQ(CountOpsForAsset(ops, ResourceOpKind::HOT_RELOAD_TEXTURE, texB), 0u);
        EXPECT_EQ(CountOpsForKind(ops, ResourceOpKind::RELEASE_TEXTURE), 0u);
    }

    // 3. Parent Material invalidation hot-reloads matA AND dependent instA, leaving matB and instB untouched.
    store.Put(MakeMaterialAsset(matA, 2u, texA, Vector4{0.2f, 0.8f, 0.4f, 1.f}));
    feeder.Invalidate(matA);
    auto matA2  = feeder.AcquireMaterial(matA, info);
    auto instA2 = feeder.AcquireMaterialInstance(instA, info);
    auto matB2  = feeder.AcquireMaterial(matB, info);
    auto instB2 = feeder.AcquireMaterialInstance(instB, info);
    ASSERT_TRUE(std::holds_alternative<RenderMaterial>(matA2));
    ASSERT_TRUE(std::holds_alternative<RenderMaterialInstance>(instA2));
    ASSERT_TRUE(std::holds_alternative<RenderMaterial>(matB2));
    ASSERT_TRUE(std::holds_alternative<RenderMaterialInstance>(instB2));
    EXPECT_EQ(std::get<RenderMaterial>(matA2).GetHandle(), hMatA);
    EXPECT_EQ(std::get<RenderMaterialInstance>(instA2).GetHandle(), hInstA);
    EXPECT_EQ(std::get<RenderMaterial>(matB2).GetHandle(), hMatB);
    EXPECT_EQ(std::get<RenderMaterialInstance>(instB2).GetHandle(), hInstB);
    EXPECT_EQ(feeder.GetTrackedRevision(matA), 2u);
    EXPECT_EQ(feeder.GetTrackedRevision(matB), 1u);
    EXPECT_EQ(feeder.GetCachedMaterialCount(), 2u);
    EXPECT_EQ(feeder.GetCachedMaterialInstanceCount(), 2u);
    {
        auto ops = host->DrainPendingOps();
        EXPECT_GE(CountOpsForAsset(ops, ResourceOpKind::HOT_RELOAD_MATERIAL_TEMPLATE, matA), 1u);
        EXPECT_GE(CountOpsForAsset(ops, ResourceOpKind::HOT_RELOAD_MATERIAL_INSTANCE, instA), 1u);
        EXPECT_EQ(CountOpsForAsset(ops, ResourceOpKind::HOT_RELOAD_MATERIAL_TEMPLATE, matB), 0u);
        EXPECT_EQ(CountOpsForAsset(ops, ResourceOpKind::HOT_RELOAD_MATERIAL_INSTANCE, instB), 0u);
    }
}

TEST(Stage2AssetFeederTest, RefreshConsumesAssetManagerProductChangesSelectively)
{
    std::error_code ec;
    const auto      root = std::filesystem::temp_directory_path(ec) / ("sky-stage2-feeder-" + Uuid::Create().ToString());
    ASSERT_FALSE(ec);
    struct TempDirGuard {
        std::filesystem::path dir;
        ~TempDirGuard()
        {
            AssetExecutor::Get()->WaitForAll();
            EXPECT_TRUE(AssetManager::Get()->ResetRuntimeState());
            std::error_code ignored;
            std::filesystem::remove_all(dir, ignored);
        }
    } cleanup{root};

    auto              *manager = AssetManager::Get();
    ASSERT_TRUE(manager->ResetRuntimeState());
    const std::string  bundle  = "stage2-feeder-" + Uuid::Create().ToString();
    NativeFileSystemPtr fs     = new NativeFileSystem(FilePath(root));
    manager->AddAssetProductBundle(new HashedAssetBundle(fs, bundle));

    const Uuid texUuidA = Uuid::Create();
    const Uuid texUuidB = Uuid::Create();

    auto saveTexProduct = [&](const Uuid &id, uint8_t fill) -> bool {
        auto built = std::static_pointer_cast<Asset<Texture>>(
            manager->CreateBuildAsset(id, Name(AssetTraits<Texture>::ASSET_TYPE.data())));
        if (!built) {
            return false;
        }
        ImageAssetData &d = built->Data();
        d.version         = ImageAssetData::CURRENT_VERSION;
        d.format          = PixelFormat::RGBA8_UNORM;
        d.type            = ImageAssetType::TEXTURE_2D;
        d.width           = 4u;
        d.height          = 4u;
        d.depth           = 1u;
        d.mipLevels       = 1u;
        d.arrayLayers     = 1u;
        d.dataSize        = 64u;
        d.slices          = {{.offset = 0u, .size = 64u, .mipLevel = 0u, .layer = 0u, .depth = 0u}};
        std::vector<uint8_t> pixels(64u, fill);
        built->AddBulk(pixels.data(), pixels.size());
        return static_cast<bool>(manager->SaveAsset(built, bundle));
    };

    ASSERT_TRUE(saveTexProduct(texUuidA, 0x10u));
    ASSERT_TRUE(saveTexProduct(texUuidB, 0x20u));

    auto loadedA = manager->LoadAsset<Texture>(texUuidA, AssetLoadPolicy::ProductsOnly);
    auto loadedB = manager->LoadAsset<Texture>(texUuidB, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(loadedA, nullptr);
    ASSERT_NE(loadedB, nullptr);
    loadedA->BlockUntilLoaded();
    loadedB->BlockUntilLoaded();
    ASSERT_TRUE(loadedA->IsLoaded());
    ASSERT_TRUE(loadedB->IsLoaded());

    auto                host = RenderResourceHost::Create();
    AssetResourceFeeder feeder(host);
    const RendererInfo  info = MakeTestRendererInfo();

    auto tA1 = feeder.AcquireTexture(texUuidA, info);
    auto tB1 = feeder.AcquireTexture(texUuidB, info);
    ASSERT_TRUE(std::holds_alternative<RenderTexture>(tA1));
    ASSERT_TRUE(std::holds_alternative<RenderTexture>(tB1));
    const TextureResHandle handleA = std::get<RenderTexture>(tA1).GetHandle();
    const TextureResHandle handleB = std::get<RenderTexture>(tB1).GetHandle();
    const uint64_t         revA1   = feeder.GetTrackedRevision(texUuidA);
    const uint64_t         revB1   = feeder.GetTrackedRevision(texUuidB);
    (void)host->DrainPendingOps();

    // Republish ONLY texUuidA through AssetManager and invoke Refresh().
    ASSERT_TRUE(saveTexProduct(texUuidA, 0xF0u));
    feeder.Refresh();

    auto reloadedAssetA = manager->LoadAsset<Texture>(texUuidA, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(reloadedAssetA, nullptr);
    reloadedAssetA->BlockUntilLoaded();

    auto tA2 = feeder.AcquireTexture(texUuidA, info);
    auto tB2 = feeder.AcquireTexture(texUuidB, info);
    ASSERT_TRUE(std::holds_alternative<RenderTexture>(tA2));
    ASSERT_TRUE(std::holds_alternative<RenderTexture>(tB2));

    EXPECT_EQ(std::get<RenderTexture>(tA2).GetHandle(), handleA);
    EXPECT_EQ(std::get<RenderTexture>(tB2).GetHandle(), handleB);
    EXPECT_GT(feeder.GetTrackedRevision(texUuidA), revA1);
    EXPECT_EQ(feeder.GetTrackedRevision(texUuidB), revB1);
    EXPECT_EQ(feeder.GetCachedTextureCount(), 2u);

    auto ops = host->DrainPendingOps();
    EXPECT_GE(CountOpsForAsset(ops, ResourceOpKind::HOT_RELOAD_TEXTURE, texUuidA), 1u);
    EXPECT_EQ(CountOpsForAsset(ops, ResourceOpKind::HOT_RELOAD_TEXTURE, texUuidB), 0u);
}

TEST(Stage2AssetFeederTest, RejectsInvalidMissingWrongTypeFailedAssetsAndClosedHostCleanly)
{
    auto               host = RenderResourceHost::Create();
    InMemoryAssetStore store;

    const Uuid validMeshId   = Uuid::Create();
    const Uuid validTexId    = Uuid::Create();
    const Uuid failedMeshId  = Uuid::Create();
    const Uuid loadingMeshId = Uuid::Create();
    const Uuid missingId     = Uuid::Create();

    store.Put(MakeMeshAsset(validMeshId, 1u));
    store.Put(MakeTextureAsset(validTexId, 1u, 0x55u));
    store.Put(std::make_shared<TestLoadedAsset<Mesh>>(failedMeshId, 1u, AssetBase::Status::FAILED));
    store.Put(std::make_shared<TestLoadedAsset<Mesh>>(loadingMeshId, 1u, AssetBase::Status::LOADING));

    AssetResourceFeeder feeder(host, {}, store.Loader());
    const RendererInfo  info = MakeTestRendererInfo();

    // Null UUID and missing UUID fail cleanly for all 4 acquisition methods.
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.AcquireMesh(Uuid{}, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.AcquireTexture(Uuid{}, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.AcquireMaterial(Uuid{}, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.AcquireMaterialInstance(Uuid{}, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.AcquireMesh(missingId, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.AcquireTexture(missingId, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.AcquireMaterial(missingId, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.AcquireMaterialInstance(missingId, info)));

    // Type mismatch fails cleanly without polluting caches.
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.AcquireMesh(validTexId, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.AcquireTexture(validMeshId, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.AcquireMaterial(validMeshId, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.AcquireMaterialInstance(validMeshId, info)));

    // Failed and still-loading assets fail cleanly without committing invalid handles.
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.AcquireMesh(failedMeshId, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.AcquireMesh(loadingMeshId, info)));
    EXPECT_EQ(feeder.GetCachedMeshCount(), 0u);

    // Invalidating an unknown UUID is a safe no-op.
    feeder.Invalidate(missingId);
    feeder.Invalidate(Uuid{});

    // Closing the RenderResourceHost rejects subsequent new acquisitions cleanly.
    host->Close();
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.AcquireMesh(validMeshId, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.AcquireTexture(validTexId, info)));
}
