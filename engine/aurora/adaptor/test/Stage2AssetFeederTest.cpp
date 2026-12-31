#include <aurora/adaptor/assets/ImageAsset.h>
#include <aurora/adaptor/assets/MaterialAsset.h>
#include <aurora/adaptor/assets/MaterialInstanceAsset.h>
#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/adaptor/renderer/AssetResourceFeeder.h>
#include <aurora/adaptor/renderer/RenderSceneBridge.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/rhi/VertexSemantic.h>
#include <aurora/shader/IShaderCompiler.h>
#include <aurora/shader/ShaderCacheService.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/file/FileSystem.h>
#include <core/math/GeometryGenerator.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/asset/BulkIoService.h>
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

    class Stage2TestMaterialCompiler final : public IShaderCompiler {
    public:
        ShaderProducerIdentity GetProducerIdentity() const override
        {
            return {"stage2-feeder-fixture", "1", 1, ShaderReflection::kProtocolVersion, 0};
        }

        bool Compile(const ShaderCompileDesc &desc, ShaderCompileResult &out) override
        {
            out          = {};
            out.identity = {.sourcePath  = desc.sourcePath,
                            .sourceEntry = desc.entry,
                            .nativeEntry = desc.entry,
                            .stage       = desc.stage,
                            .sourceHash  = desc.sourceHash,
                            .variantHash = desc.variantHash,
                            .layoutFp    = desc.layoutFp,
                            .schemaFp    = desc.schemaFp,
                            .environment = desc.environment,
                            .producer    = GetProducerIdentity()};
            auto &refl         = out.reflection;
            refl.kind          = ShaderReflectionKind::STAGE;
            refl.complete      = true;
            refl.stages        = ShaderStageFlags(desc.stage);
            refl.bindingModel  = ShaderBindingModel::VULKAN_DESCRIPTORS;
            refl.declarations  = {{.name             = "gMat",
                                   .type             = ShaderResourceType::UNIFORM_BUFFER,
                                   .set              = 2,
                                   .binding          = 1,
                                   .stages           = ShaderStageFlags(desc.stage),
                                   .declarationOwner = "fixture/stage2"},
                                  {.name             = "albedoTex",
                                   .type             = ShaderResourceType::SAMPLED_IMAGE,
                                   .set              = 2,
                                   .binding          = 2,
                                   .texture          = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, 4},
                                   .stages           = ShaderStageFlags(desc.stage),
                                   .declarationOwner = "fixture/stage2"}};
            refl.declaredBlocks = {
                {"gMat",
                 "MatParams",
                 2,
                 1,
                 16,
                 {{.name = "tint", .size = 16, .scalarType = ShaderScalarType::FLOAT, .kind = ShaderTypeKind::VECTOR, .cols = 4, .alignment = 16}},
                 16}};
            refl.blocks         = refl.declaredBlocks;
            refl.resources      = refl.declarations;
            refl.nativeBindings = {
                {.set = 2, .binding = 1, .stage = desc.stage, .index = 1, .category = ShaderNativeCategory::DESCRIPTOR, .space = 2},
                {.set = 2, .binding = 2, .stage = desc.stage, .index = 2, .category = ShaderNativeCategory::DESCRIPTOR, .space = 2}};
            out.data = {3, 2, 35, 7, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0};
            return SealShaderArtifact(out, out.errorInfo);
        }
    };

    struct ScopedStage2Compiler {
        Stage2TestMaterialCompiler compiler;
        IShaderCompiler           *previous     = nullptr;
        bool                       prevMemCache = false;

        ScopedStage2Compiler()
            : previous(ShaderCompilerFactory::Get().GetCompiler()),
              prevMemCache(ShaderCacheService::Get().IsMemoryOnlyCacheEnabled())
        {
            ShaderCacheService::Get().ResetForTesting();
            ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(true);
            ShaderCompilerFactory::Get().Register(&compiler);
        }

        ~ScopedStage2Compiler()
        {
            ShaderCompilerFactory::Get().Register(previous);
            ShaderCacheService::Get().ResetForTesting();
            ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(prevMemCache);
        }
    };

    ShaderResources MakeStage2ShaderResources()
    {
        auto files = std::make_shared<ShaderFileSystem>();
        files->AddVirtualFile("fixture/Stage2Mat.slang", "fixture");
        files->AddVirtualFile("aurora/config/pipeline_variants.json", R"({"reservedBits":16,"variants":[]})");
        files->AddVirtualFile("fixture/Stage2Mat.slang.json", R"({"entries":["VSMain","FSMain"],"variants":[]})");
        ShaderResources shaders;
        shaders.mode    = ShaderResourceMode::DEVELOPMENT;
        shaders.sources = std::move(files);
        return shaders;
    }

    VertexSemanticMask MakePositionMask()
    {
        VertexSemanticMask mask;
        mask.Set(VertexSemantic::POSITION);
        return mask;
    }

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
        tech.tag                                 = "opaque";
        tech.program.vertex                      = {.relativePath = "fixture/Stage2Mat.slang", .entry = "VSMain"};
        tech.program.fragment                    = {.relativePath = "fixture/Stage2Mat.slang", .entry = "FSMain"};
        tech.aliases                             = {{"tint", "gMat.tint"}};
        tech.renderState.depthStencil.depthTest  = true;
        tech.renderState.depthStencil.depthWrite = true;
        tech.renderState.depthStencil.compareOp  = CompareOp::LESS_OR_EQUAL;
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
        info.backend = API::VULKAN;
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

    class Stage2AssetFeederTest : public ::testing::Test {
    protected:
        void TearDown() override
        {
            AssetExecutor::Get()->WaitForAll();
        }
    };

} // namespace

TEST_F(Stage2AssetFeederTest, CrossConsumerDeduplicationSharesHandleAndPreventsDuplicateUploads)
{
    ScopedStage2Compiler compilerScope;
    auto                 host = RenderResourceHost::Create();
    InMemoryAssetStore   store;

    const Uuid meshId = Uuid::Create();
    const Uuid texId  = Uuid::Create();
    const Uuid matId  = Uuid::Create();
    const Uuid instId = Uuid::Create();

    store.Put(MakeMeshAsset(meshId, 1u));
    store.Put(MakeTextureAsset(texId, 1u, 0x99u));
    store.Put(MakeMaterialAsset(matId, 1u, texId, Vector4{1.f, 0.2f, 0.3f, 1.f}));
    store.Put(MakeMaterialInstanceAsset(instId, 1u, matId, texId, Vector4{0.1f, 0.9f, 0.2f, 1.f}));

    AssetResourceFeeder      feeder(host, MakeStage2ShaderResources(), store.Loader());
    const RendererInfo       info    = MakeTestRendererInfo();
    const VertexSemanticMask posMask = MakePositionMask();

    // Main viewport + two preview sessions resolve the exact same assets through one shared feeder.
    auto mMain = feeder.ResolveMeshGeometry(meshId, info);
    auto mPre1 = feeder.ResolveMeshGeometry(meshId, info);
    auto mPre2 = feeder.ResolveMeshGeometry(meshId, info);
    ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(mMain));
    ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(mPre1));
    ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(mPre2));

    const MeshResHandle sharedMeshHandle = std::get<SceneMeshGeometryHandle>(mMain).mesh.GetHandle();
    EXPECT_TRUE(sharedMeshHandle.IsValid());
    EXPECT_EQ(std::get<SceneMeshGeometryHandle>(mPre1).mesh.GetHandle(), sharedMeshHandle);
    EXPECT_EQ(std::get<SceneMeshGeometryHandle>(mPre2).mesh.GetHandle(), sharedMeshHandle);

    auto tMain = feeder.ResolveImage(texId, info, SceneImageUsage::MATERIAL);
    auto tPre1 = feeder.ResolveImage(texId, info, SceneImageUsage::MATERIAL);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneImageResources>>(tMain));
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneImageResources>>(tPre1));
    const TextureResHandle sharedTexHandle = std::get<std::shared_ptr<const SceneImageResources>>(tMain)->texture.GetHandle();
    EXPECT_EQ(std::get<std::shared_ptr<const SceneImageResources>>(tPre1)->texture.GetHandle(), sharedTexHandle);

    auto matMain = feeder.ResolveMaterial(matId, info, posMask);
    auto matPre1 = feeder.ResolveMaterial(matId, info, posMask);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(matMain));
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(matPre1));
    const MaterialTemplateResHandle sharedMatHandle = std::get<std::shared_ptr<const SceneMaterialResources>>(matMain)->materialProxy.GetHandle();
    EXPECT_EQ(std::get<std::shared_ptr<const SceneMaterialResources>>(matPre1)->materialProxy.GetHandle(), sharedMatHandle);

    auto instMain = feeder.ResolveMaterial(instId, info, posMask);
    auto instPre1 = feeder.ResolveMaterial(instId, info, posMask);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(instMain));
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(instPre1));
    const auto &instResMain                        = std::get<std::shared_ptr<const SceneMaterialResources>>(instMain);
    const auto &instResPre1                        = std::get<std::shared_ptr<const SceneMaterialResources>>(instPre1);
    const MaterialInstanceResHandle sharedInstHandle = instResMain->instanceProxy.GetHandle();
    EXPECT_EQ(instResPre1->instanceProxy.GetHandle(), sharedInstHandle);
    EXPECT_EQ(instResMain->instanceProxy.GetTemplateHandle(), sharedMatHandle);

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
    mPre1    = SceneMeshGeometryHandle{};
    mPre2    = SceneMeshGeometryHandle{};
    tPre1    = std::shared_ptr<const SceneImageResources>{};
    matPre1  = std::shared_ptr<const SceneMaterialResources>{};
    instPre1 = std::shared_ptr<const SceneMaterialResources>{};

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

TEST_F(Stage2AssetFeederTest, TracksTruePerAssetRevisionIndependentlyAcrossSiblings)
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
    ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(feeder.ResolveMeshGeometry(meshA, info)));
    ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(feeder.ResolveMeshGeometry(meshB, info)));
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneImageResources>>(feeder.ResolveImage(texA, info)));
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneImageResources>>(feeder.ResolveImage(texB, info)));

    EXPECT_EQ(feeder.GetTrackedRevision(meshA), 3u);
    EXPECT_EQ(feeder.GetTrackedRevision(meshB), 7u);
    EXPECT_EQ(feeder.GetTrackedRevision(texA), 2u);
    EXPECT_EQ(feeder.GetTrackedRevision(texB), 9u);

    // Reload ONLY meshA to revision 4; sibling revisions must stay completely untouched.
    store.Put(MakeMeshAsset(meshA, 4u, 1.5f));
    feeder.Invalidate(meshA);
    ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(feeder.ResolveMeshGeometry(meshA, info)));
    ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(feeder.ResolveMeshGeometry(meshB, info)));

    EXPECT_EQ(feeder.GetTrackedRevision(meshA), 4u);
    EXPECT_EQ(feeder.GetTrackedRevision(meshB), 7u);
    EXPECT_EQ(feeder.GetTrackedRevision(texA), 2u);
    EXPECT_EQ(feeder.GetTrackedRevision(texB), 9u);
}

TEST_F(Stage2AssetFeederTest, TargetedInvalidateHotReloadsChangedUuidAndDependentInstancesPreservingHandles)
{
    ScopedStage2Compiler compilerScope;
    auto                 host = RenderResourceHost::Create();
    InMemoryAssetStore   store;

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

    AssetResourceFeeder      feeder(host, MakeStage2ShaderResources(), store.Loader());
    const RendererInfo       info    = MakeTestRendererInfo();
    const VertexSemanticMask posMask = MakePositionMask();

    const MeshResHandle             hMeshA = std::get<SceneMeshGeometryHandle>(feeder.ResolveMeshGeometry(meshA, info)).mesh.GetHandle();
    const MeshResHandle             hMeshB = std::get<SceneMeshGeometryHandle>(feeder.ResolveMeshGeometry(meshB, info)).mesh.GetHandle();
    const TextureResHandle          hTexA  = std::get<std::shared_ptr<const SceneImageResources>>(feeder.ResolveImage(texA, info, SceneImageUsage::MATERIAL))->texture.GetHandle();
    const TextureResHandle          hTexB  = std::get<std::shared_ptr<const SceneImageResources>>(feeder.ResolveImage(texB, info, SceneImageUsage::MATERIAL))->texture.GetHandle();
    const MaterialTemplateResHandle hMatA  = std::get<std::shared_ptr<const SceneMaterialResources>>(feeder.ResolveMaterial(matA, info, posMask))->materialProxy.GetHandle();
    const MaterialTemplateResHandle hMatB  = std::get<std::shared_ptr<const SceneMaterialResources>>(feeder.ResolveMaterial(matB, info, posMask))->materialProxy.GetHandle();
    const MaterialInstanceResHandle hInstA = std::get<std::shared_ptr<const SceneMaterialResources>>(feeder.ResolveMaterial(instA, info, posMask))->instanceProxy.GetHandle();
    const MaterialInstanceResHandle hInstB = std::get<std::shared_ptr<const SceneMaterialResources>>(feeder.ResolveMaterial(instB, info, posMask))->instanceProxy.GetHandle();
    (void)host->DrainPendingOps();

    // 1. Targeted mesh invalidation hot-reloads ONLY meshA on its existing logical handle.
    store.Put(MakeMeshAsset(meshA, 2u, 3.0f));
    feeder.Invalidate(meshA);
    auto mA2 = feeder.ResolveMeshGeometry(meshA, info);
    auto mB2 = feeder.ResolveMeshGeometry(meshB, info);
    ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(mA2));
    ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(mB2));
    EXPECT_EQ(std::get<SceneMeshGeometryHandle>(mA2).mesh.GetHandle(), hMeshA);
    EXPECT_EQ(std::get<SceneMeshGeometryHandle>(mB2).mesh.GetHandle(), hMeshB);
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
    auto tA2 = feeder.ResolveImage(texA, info, SceneImageUsage::MATERIAL);
    auto tB2 = feeder.ResolveImage(texB, info, SceneImageUsage::MATERIAL);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneImageResources>>(tA2));
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneImageResources>>(tB2));
    EXPECT_EQ(std::get<std::shared_ptr<const SceneImageResources>>(tA2)->texture.GetHandle(), hTexA);
    EXPECT_EQ(std::get<std::shared_ptr<const SceneImageResources>>(tB2)->texture.GetHandle(), hTexB);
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
    auto matA2  = feeder.ResolveMaterial(matA, info, posMask);
    auto instA2 = feeder.ResolveMaterial(instA, info, posMask);
    auto matB2  = feeder.ResolveMaterial(matB, info, posMask);
    auto instB2 = feeder.ResolveMaterial(instB, info, posMask);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(matA2));
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(instA2));
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(matB2));
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(instB2));
    EXPECT_EQ(std::get<std::shared_ptr<const SceneMaterialResources>>(matA2)->materialProxy.GetHandle(), hMatA);
    EXPECT_EQ(std::get<std::shared_ptr<const SceneMaterialResources>>(instA2)->instanceProxy.GetHandle(), hInstA);
    EXPECT_EQ(std::get<std::shared_ptr<const SceneMaterialResources>>(matB2)->materialProxy.GetHandle(), hMatB);
    EXPECT_EQ(std::get<std::shared_ptr<const SceneMaterialResources>>(instB2)->instanceProxy.GetHandle(), hInstB);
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

TEST_F(Stage2AssetFeederTest, RefreshConsumesAssetManagerProductChangesSelectively)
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
            AssetExecutor::Get()->WaitForAll();
            BulkIoService::Get()->EvictAllHandles();
            std::error_code ignored;
            std::filesystem::remove_all(dir, ignored);
        }
    } cleanup{root};

    AssetExecutor::Get()->WaitForAll();
    auto              *manager = AssetManager::Get();
    ASSERT_TRUE(manager->ResetRuntimeState());
    BulkIoService::Get()->EvictAllHandles();
    const std::string  bundle = "stage2-feeder-" + Uuid::Create().ToString();
    NativeFileSystemPtr fs    = new NativeFileSystem(FilePath(root));
    manager->AddAssetProductBundle(new AssetProductBundle(fs, bundle));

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

    auto tA1 = feeder.ResolveImage(texUuidA, info);
    auto tB1 = feeder.ResolveImage(texUuidB, info);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneImageResources>>(tA1));
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneImageResources>>(tB1));
    const TextureResHandle handleA = std::get<std::shared_ptr<const SceneImageResources>>(tA1)->texture.GetHandle();
    const TextureResHandle handleB = std::get<std::shared_ptr<const SceneImageResources>>(tB1)->texture.GetHandle();
    const uint64_t         revA1   = feeder.GetTrackedRevision(texUuidA);
    const uint64_t         revB1   = feeder.GetTrackedRevision(texUuidB);
    (void)host->DrainPendingOps();

    // Republish ONLY texUuidA through AssetManager and invoke Refresh().
    ASSERT_TRUE(saveTexProduct(texUuidA, 0xF0u));
    feeder.Refresh();

    auto reloadedAssetA = manager->LoadAsset<Texture>(texUuidA, AssetLoadPolicy::ProductsOnly);
    ASSERT_NE(reloadedAssetA, nullptr);
    reloadedAssetA->BlockUntilLoaded();

    auto tA2 = feeder.ResolveImage(texUuidA, info);
    auto tB2 = feeder.ResolveImage(texUuidB, info);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneImageResources>>(tA2));
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneImageResources>>(tB2));

    EXPECT_EQ(std::get<std::shared_ptr<const SceneImageResources>>(tA2)->texture.GetHandle(), handleA);
    EXPECT_EQ(std::get<std::shared_ptr<const SceneImageResources>>(tB2)->texture.GetHandle(), handleB);
    EXPECT_GT(feeder.GetTrackedRevision(texUuidA), revA1);
    EXPECT_EQ(feeder.GetTrackedRevision(texUuidB), revB1);
    EXPECT_EQ(feeder.GetCachedTextureCount(), 2u);

    auto ops = host->DrainPendingOps();
    EXPECT_GE(CountOpsForAsset(ops, ResourceOpKind::HOT_RELOAD_TEXTURE, texUuidA), 1u);
    EXPECT_EQ(CountOpsForAsset(ops, ResourceOpKind::HOT_RELOAD_TEXTURE, texUuidB), 0u);
}

TEST_F(Stage2AssetFeederTest, RejectsInvalidMissingWrongTypeFailedAssetsAndClosedHostCleanly)
{
    ScopedStage2Compiler compilerScope;
    auto                 host = RenderResourceHost::Create();
    InMemoryAssetStore   store;

    const Uuid validMeshId   = Uuid::Create();
    const Uuid validTexId    = Uuid::Create();
    const Uuid failedMeshId  = Uuid::Create();
    const Uuid loadingMeshId = Uuid::Create();
    const Uuid missingId     = Uuid::Create();

    store.Put(MakeMeshAsset(validMeshId, 1u));
    store.Put(MakeTextureAsset(validTexId, 1u, 0x55u));
    store.Put(std::make_shared<TestLoadedAsset<Mesh>>(failedMeshId, 1u, AssetBase::Status::FAILED));
    store.Put(std::make_shared<TestLoadedAsset<Mesh>>(loadingMeshId, 1u, AssetBase::Status::LOADING));

    AssetResourceFeeder      feeder(host, MakeStage2ShaderResources(), store.Loader());
    const RendererInfo       info    = MakeTestRendererInfo();
    const VertexSemanticMask posMask = MakePositionMask();

    // Null UUID and missing UUID fail cleanly for all resolve entry points.
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.ResolveMeshGeometry(Uuid{}, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.ResolveImage(Uuid{}, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.ResolveMaterial(Uuid{}, info, posMask)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.ResolveMesh(Uuid{}, Uuid{}, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.ResolveMeshGeometry(missingId, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.ResolveImage(missingId, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.ResolveMaterial(missingId, info, posMask)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.ResolveMesh(missingId, Uuid{}, info)));

    // Type mismatch fails cleanly without polluting caches.
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.ResolveMeshGeometry(validTexId, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.ResolveImage(validMeshId, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.ResolveMaterial(validMeshId, info, posMask)));

    // Failed assets fail cleanly and loading assets report pending without committing invalid handles.
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.ResolveMeshGeometry(failedMeshId, info)));
    EXPECT_TRUE(std::holds_alternative<std::monostate>(feeder.ResolveMeshGeometry(loadingMeshId, info)));
    EXPECT_EQ(feeder.GetCachedMeshCount(), 0u);

    // Invalidating an unknown UUID is a safe no-op.
    feeder.Invalidate(missingId);
    feeder.Invalidate(Uuid{});

    // Closing the RenderResourceHost rejects subsequent new resolutions cleanly.
    host->Close();
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.ResolveMeshGeometry(validMeshId, info)));
    EXPECT_TRUE(std::holds_alternative<RendererError>(feeder.ResolveImage(validTexId, info)));
}
