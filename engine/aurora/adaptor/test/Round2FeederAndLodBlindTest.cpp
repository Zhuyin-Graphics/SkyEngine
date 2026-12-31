//
// Created on 2026/12/29.
//

#include "CoreTestHelpers.h"
#include "SceneAssetFixtures.h"
#include "ShaderSourcesFixture.h"

#include <aurora/adaptor/assets/ImageAsset.h>
#include <aurora/adaptor/assets/LodGroupAsset.h>
#include <aurora/adaptor/assets/MaterialAsset.h>
#include <aurora/adaptor/assets/MaterialInstanceAsset.h>
#include <aurora/adaptor/assets/MeshAsset.h>
#include <aurora/adaptor/assets/SkinAsset.h>
#include <aurora/adaptor/components/LodGroupComponent.h>
#include <aurora/adaptor/components/StaticMeshComponent.h>
#include <aurora/adaptor/renderer/AssetResourceFeeder.h>
#include <aurora/adaptor/renderer/RenderSceneBridge.h>
#include <aurora/renderer/ISkeletalRigSource.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/rhi/VertexSemantic.h>
#include <aurora/shader/IShaderCompiler.h>
#include <aurora/shader/ShaderCacheService.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/archive/StreamArchive.h>
#include <core/file/FileSystem.h>
#include <core/math/GeometryGenerator.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/asset/BulkIoService.h>
#include <framework/interface/Interface.h>
#include <framework/serialization/JsonArchive.h>
#include <framework/world/World.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    constexpr SceneId kBlindTestScene{0u, 1u};

    template <typename T>
    struct TestInMemoryAsset final : Asset<T> {
        TestInMemoryAsset(const Uuid &id, uint64_t rev, AssetBase::Status st = AssetBase::Status::LOADED)
        {
            this->SetUuid(id);
            this->SetType(Name(AssetTraits<T>::ASSET_TYPE.data()));
            this->revision = rev;
            this->status.store(st, std::memory_order_release);
        }

        void SetStatusForTest(AssetBase::Status st)
        {
            this->status.store(st, std::memory_order_release);
        }
    };

    class CountingMaterialCompiler final : public IShaderCompiler {
    public:
        std::atomic<uint32_t> compileCalls{0u};

        ShaderProducerIdentity GetProducerIdentity() const override
        {
            return {"round2-blind-compiler", "1", 1, ShaderReflection::kProtocolVersion, 0};
        }

        bool Compile(const ShaderCompileDesc &desc, ShaderCompileResult &out) override
        {
            compileCalls.fetch_add(1u, std::memory_order_acq_rel);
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

            auto &refl        = out.reflection;
            refl.kind         = ShaderReflectionKind::STAGE;
            refl.complete     = true;
            refl.stages       = ShaderStageFlags(desc.stage);
            refl.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
            refl.declarations = {{.name             = "gMat",
                                  .type             = ShaderResourceType::UNIFORM_BUFFER,
                                  .set              = 2,
                                  .binding          = 1,
                                  .stages           = ShaderStageFlags(desc.stage),
                                  .declarationOwner = "fixture/round2"},
                                 {.name             = "albedoTex",
                                  .type             = ShaderResourceType::SAMPLED_IMAGE,
                                  .set              = 2,
                                  .binding          = 2,
                                  .texture          = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, 4},
                                  .stages           = ShaderStageFlags(desc.stage),
                                  .declarationOwner = "fixture/round2"}};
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

    struct ScopedCountingCompiler {
        std::shared_ptr<CountingMaterialCompiler>  ownedCompiler = std::make_shared<CountingMaterialCompiler>();
        CountingMaterialCompiler                  &compiler      = *ownedCompiler;
        std::shared_ptr<const ShaderCompilerLease> previousOwnedLease;
        IShaderCompiler                           *previousCompiler = nullptr;
        bool                                       previousMemCache = false;

        explicit ScopedCountingCompiler(bool enableProcessMemoryCache = false)
            : previousOwnedLease(ShaderCompilerFactory::Get().Acquire(false))
            , previousCompiler(ShaderCompilerFactory::Get().GetCompiler())
            , previousMemCache(ShaderCacheService::Get().IsMemoryOnlyCacheEnabled())
        {
            ShaderCacheService::Get().ResetForTesting();
            ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(enableProcessMemoryCache);
            if (previousCompiler != nullptr) {
                ShaderCompilerFactory::Get().Unregister(previousCompiler);
                ShaderCompilerFactory::Get().Register(nullptr);
            }
            EXPECT_TRUE(ShaderCompilerFactory::Get().RegisterOwned(ownedCompiler));
        }

        ~ScopedCountingCompiler()
        {
            ShaderCompilerFactory::Get().Unregister(ownedCompiler.get());
            if (previousOwnedLease && previousOwnedLease->compiler) {
                (void)ShaderCompilerFactory::Get().RegisterOwned(previousOwnedLease->compiler);
            } else if (previousCompiler != nullptr) {
                ShaderCompilerFactory::Get().Register(previousCompiler);
            }
            ShaderCacheService::Get().ResetForTesting();
            ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(previousMemCache);
        }
    };

    struct ScopedRigSourceRegistration {
        ISkeletalRigSource *current  = nullptr;
        ISkeletalRigSource *previous = nullptr;

        explicit ScopedRigSourceRegistration(ISkeletalRigSource &source)
            : current(&source)
            , previous(Interface<ISkeletalRigSource>::Get()->GetApi())
        {
            if (previous != nullptr) {
                Interface<ISkeletalRigSource>::Get()->UnRegister();
            }
            Interface<ISkeletalRigSource>::Get()->Register(source);
        }

        ~ScopedRigSourceRegistration()
        {
            if (Interface<ISkeletalRigSource>::Get()->GetApi() == current) {
                Interface<ISkeletalRigSource>::Get()->UnRegister();
            }
            if (previous != nullptr) {
                Interface<ISkeletalRigSource>::Get()->Register(*previous);
            }
        }
    };

    struct ProductSerialRigSource final : ISkeletalRigSource {
        std::map<Uuid, SkeletalRigLayoutResult> rigs;
        mutable std::atomic<uint32_t>           resolveRigCalls{0u};

        SkeletalRigLayoutResult ResolveRig(const Uuid &id) const override
        {
            resolveRigCalls.fetch_add(1u, std::memory_order_acq_rel);
            if (const auto it = rigs.find(id); it != rigs.end()) {
                return it->second;
            }
            SkeletalRigLayoutResult missing;
            missing.state         = SkeletalPoseState::Error;
            missing.version.asset = id;
            missing.diagnostic    = "Rig not found";
            return missing;
        }

        uint64_t GetChangeSerial() const override
        {
            return AssetManager::Get()->GetProductChangeSerial();
        }
    };

    ShaderResources MakeRound2ShaderResources()
    {
        auto files = std::make_shared<ShaderFileSystem>();
        files->AddVirtualFile("fixture/Round2Mat.slang", "fixture");
        files->AddVirtualFile("aurora/config/pipeline_variants.json", R"({"reservedBits":16,"variants":[]})");
        files->AddVirtualFile("fixture/Round2Mat.slang.json", R"({"entries":["VSMain","FSMain"],"variants":[]})");
        ShaderResources shaders;
        shaders.mode    = ShaderResourceMode::DEVELOPMENT;
        shaders.sources = std::move(files);
        return shaders;
    }

    RendererInfo MakeVulkanRendererInfo()
    {
        RendererInfo info;
        info.backend = API::VULKAN;
        return info;
    }

    VertexSemanticMask MakePositionMask()
    {
        VertexSemanticMask mask;
        mask.Set(VertexSemantic::POSITION);
        return mask;
    }

    void PopulateCubeMeshData(MeshAssetData &data, std::vector<uint8_t> &outBulk, float cubeSize, const Uuid &defaultMaterial = {})
    {
        const GeometryStreams streams = GenerateCube(cubeSize);
        data                          = {};
        data.version                  = MeshAssetData::CURRENT_VERSION;
        data.vertexCount              = static_cast<uint32_t>(streams.positions.size());
        data.vertexStride             = sizeof(Vector3);
        data.vertexSize               = static_cast<uint64_t>(streams.positions.size()) * sizeof(Vector3);
        data.vertexOffset             = 0u;
        data.vertexData.resize(static_cast<size_t>(data.vertexSize));
        std::memcpy(data.vertexData.data(), streams.positions.data(), static_cast<size_t>(data.vertexSize));

        std::vector<uint16_t> idx16;
        idx16.reserve(streams.indices.size());
        for (const uint32_t idx : streams.indices) {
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
        if (defaultMaterial) {
            data.materials.push_back(defaultMaterial);
        }
        const float half = cubeSize * 0.5f;
        data.bounds      = BoundingBoxSphere{{0.f, 0.f, 0.f}, {half, half, half}};

        outBulk.resize(static_cast<size_t>(data.vertexSize + data.indexSize));
        std::memcpy(outBulk.data(), data.vertexData.data(), static_cast<size_t>(data.vertexSize));
        std::memcpy(outBulk.data() + data.indexOffset, data.indexData.data(), static_cast<size_t>(data.indexSize));
    }

    void PopulateMaterialData(MaterialAssetData &data, const Uuid &defaultTexId, const Vector4 &tint)
    {
        data         = {};
        data.version = MaterialAssetData::CURRENT_VERSION;

        MaterialTechniqueData tech;
        tech.tag                                 = "opaque";
        tech.program.vertex                      = {.relativePath = "fixture/Round2Mat.slang", .entry = "VSMain"};
        tech.program.fragment                    = {.relativePath = "fixture/Round2Mat.slang", .entry = "FSMain"};
        tech.aliases                             = {{"tint", "gMat.tint"}};
        tech.renderState.depthStencil.depthTest  = true;
        tech.renderState.depthStencil.depthWrite = true;
        tech.renderState.depthStencil.compareOp  = CompareOp::LESS_OR_EQUAL;
        data.techniques.push_back(std::move(tech));

        data.properties.push_back({"tint", MaterialPropertyType::FLOAT4, tint});
        if (defaultTexId) {
            data.properties.push_back({"albedoTex", MaterialPropertyType::TEXTURE2D, defaultTexId});
        }
    }

    std::shared_ptr<TestInMemoryAsset<Mesh>>
    MakeInMemoryMeshAsset(const Uuid &id, uint64_t rev, float cubeSize = 1.0f, AssetBase::Status st = AssetBase::Status::LOADED)
    {
        auto                 asset = std::make_shared<TestInMemoryAsset<Mesh>>(id, rev, st);
        std::vector<uint8_t> bulk;
        PopulateCubeMeshData(asset->Data(), bulk, cubeSize);
        asset->AddBulk(bulk.data(), bulk.size());
        return asset;
    }

    std::shared_ptr<TestInMemoryAsset<Material>> MakeInMemoryMaterialAsset(const Uuid       &id,
                                                                           uint64_t          rev,
                                                                           const Vector4    &tint,
                                                                           AssetBase::Status st = AssetBase::Status::LOADED)
    {
        auto asset = std::make_shared<TestInMemoryAsset<Material>>(id, rev, st);
        PopulateMaterialData(asset->Data(), Uuid{}, tint);
        return asset;
    }

    size_t CountOpsForAsset(std::span<const ResourceOp> ops, ResourceOpKind kind, const Uuid &assetKey)
    {
        size_t count = 0u;
        for (const auto &op : ops) {
            if (op.kind == kind && op.assetKey == assetKey) {
                ++count;
            }
        }
        return count;
    }

    size_t CountOpsForKind(std::span<const ResourceOp> ops, ResourceOpKind kind)
    {
        size_t count = 0u;
        for (const auto &op : ops) {
            if (op.kind == kind) {
                ++count;
            }
        }
        return count;
    }

    template <typename T>
    std::vector<T> ExtractPacketCommands(const FramePacket &packet)
    {
        std::vector<T> out;
        for (const auto &cmd : packet.commands) {
            if (const auto *typed = std::get_if<T>(&cmd)) {
                out.push_back(*typed);
            }
        }
        return out;
    }

    template <typename ResultT, typename Fn>
    ResultT ResolveUntilSettled(Fn &&resolveFn)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        ResultT    last{};
        while (std::chrono::steady_clock::now() < deadline) {
            last = resolveFn();
            if (!std::holds_alternative<std::monostate>(last)) {
                return last;
            }
            AssetExecutor::Get()->WaitForAll();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return last;
    }

    class Round2FeederAndLodBlindTest : public ::testing::Test {
    protected:
        void SetUp() override
        {
            savedRigSource = Interface<ISkeletalRigSource>::Get()->GetApi();
            AssetExecutor::Get()->WaitForAll();
            ASSERT_TRUE(AssetManager::Get()->ResetRuntimeState());
            BulkIoService::Get()->EvictAllHandles();
        }

        void TearDown() override
        {
            const auto *currentRig = Interface<ISkeletalRigSource>::Get()->GetApi();
            if (currentRig != savedRigSource) {
                if (currentRig != nullptr) {
                    Interface<ISkeletalRigSource>::Get()->UnRegister();
                }
                if (savedRigSource != nullptr) {
                    Interface<ISkeletalRigSource>::Get()->Register(*savedRigSource);
                }
            }
            AssetExecutor::Get()->WaitForAll();
            EXPECT_TRUE(AssetManager::Get()->ResetRuntimeState());
            BulkIoService::Get()->EvictAllHandles();
            tempDir.reset();
        }

        FileSystemPtr MountTempBundle(std::string_view prefix, std::string &outBundleKey)
        {
            tempDir.emplace(prefix);
            outBundleKey        = std::string(prefix) + "-" + Uuid::Create().ToString();
            const auto bundleFs = NativeFileSystem::Create(FilePath(tempDir->root / outBundleKey));
            AssetManager::Get()->MountOrReplaceProductBundle(bundleFs, outBundleKey);
            return bundleFs;
        }

        bool SaveTextureProduct(const std::string &bundleKey, const Uuid &texId, uint8_t fillByte)
        {
            auto      *manager  = AssetManager::Get();
            const auto rawAsset = manager->CreateBuildAsset(texId, Name(AssetTraits<Texture>::ASSET_TYPE.data()));
            const auto texBuild = std::static_pointer_cast<Asset<Texture>>(rawAsset);
            if (!texBuild) {
                return false;
            }
            auto &img       = texBuild->Data();
            img.version     = ImageAssetData::CURRENT_VERSION;
            img.format      = PixelFormat::RGBA8_UNORM;
            img.type        = ImageAssetType::TEXTURE_2D;
            img.width       = 4u;
            img.height      = 4u;
            img.depth       = 1u;
            img.mipLevels   = 1u;
            img.arrayLayers = 1u;
            img.dataSize    = 64u;
            img.slices      = {{.offset = 0u, .size = 64u, .mipLevel = 0u, .layer = 0u, .depth = 0u}};

            const std::vector<uint8_t> pixels(64u, fillByte);
            texBuild->AddBulk(pixels.data(), pixels.size());
            return static_cast<bool>(manager->SaveAsset(texBuild, bundleKey));
        }

        bool SaveMaterialProduct(const std::string &bundleKey, const Uuid &matId, const Uuid &texId, const Vector4 &tint)
        {
            auto      *manager  = AssetManager::Get();
            const auto rawAsset = manager->CreateBuildAsset(matId, Name(AssetTraits<Material>::ASSET_TYPE.data()));
            const auto matBuild = std::static_pointer_cast<Asset<Material>>(rawAsset);
            if (!matBuild) {
                return false;
            }
            PopulateMaterialData(matBuild->Data(), texId, tint);
            if (texId) {
                matBuild->AddDependencies(texId);
            }
            return static_cast<bool>(manager->SaveAsset(matBuild, bundleKey));
        }

        bool SaveMaterialInstanceProduct(const std::string &bundleKey,
                                         const Uuid        &instId,
                                         const Uuid        &parentMatId,
                                         const Uuid        &overrideTexId,
                                         const Vector4     &tint)
        {
            auto      *manager   = AssetManager::Get();
            const auto rawAsset  = manager->CreateBuildAsset(instId, Name(AssetTraits<MaterialInstance>::ASSET_TYPE.data()));
            const auto instBuild = std::static_pointer_cast<Asset<MaterialInstance>>(rawAsset);
            if (!instBuild) {
                return false;
            }
            auto &data    = instBuild->Data();
            data          = {};
            data.version  = MaterialInstanceAssetData::CURRENT_VERSION;
            data.material = parentMatId;
            data.valueOverrides.push_back({"tint", MaterialPropertyType::FLOAT4, tint});
            instBuild->AddDependencies(parentMatId);
            if (overrideTexId) {
                data.textureOverrides.push_back({"albedoTex", overrideTexId});
                instBuild->AddDependencies(overrideTexId);
            }
            return static_cast<bool>(manager->SaveAsset(instBuild, bundleKey));
        }

        bool SaveMeshProduct(const std::string &bundleKey, const Uuid &meshId, const Uuid &defaultMatId, float cubeSize = 1.0f)
        {
            auto      *manager   = AssetManager::Get();
            const auto rawAsset  = manager->CreateBuildAsset(meshId, Name(AssetTraits<Mesh>::ASSET_TYPE.data()));
            const auto meshBuild = std::static_pointer_cast<Asset<Mesh>>(rawAsset);
            if (!meshBuild) {
                return false;
            }
            std::vector<uint8_t> bulk;
            PopulateCubeMeshData(meshBuild->Data(), bulk, cubeSize, defaultMatId);
            meshBuild->AddBulk(bulk.data(), bulk.size());
            if (defaultMatId) {
                meshBuild->AddDependencies(defaultMatId);
            }
            return static_cast<bool>(manager->SaveAsset(meshBuild, bundleKey));
        }

        bool SaveLodGroupProduct(const std::string &bundleKey, const Uuid &lodId, const std::vector<LodGroupLevelData> &levels)
        {
            auto      *manager  = AssetManager::Get();
            const auto rawAsset = manager->CreateBuildAsset(lodId, Name(AssetTraits<aurora::LodGroup>::ASSET_TYPE.data()));
            const auto lodBuild = std::static_pointer_cast<Asset<aurora::LodGroup>>(rawAsset);
            if (!lodBuild) {
                return false;
            }
            lodBuild->Data().version = LodGroupAssetData::CURRENT_VERSION;
            lodBuild->Data().levels  = levels;
            for (const auto &lvl : levels) {
                if (lvl.mesh) {
                    lodBuild->AddDependencies(lvl.mesh);
                }
            }
            return static_cast<bool>(manager->SaveAsset(lodBuild, bundleKey));
        }

        ISkeletalRigSource                    *savedRigSource = nullptr;
        std::optional<sky_test::ScopedTempDir> tempDir;
    };

} // namespace

TEST_F(Round2FeederAndLodBlindTest, TextureAndMaterialUpdatesPreserveMeshProxyWithoutReUploadingGeometry)
{
    ScopedCountingCompiler compilerScope(false);
    std::string            bundleKey;
    ASSERT_NE(MountTempBundle("sky_round2_direct_changed", bundleKey), nullptr);

    const Uuid texId  = Uuid::Create();
    const Uuid matId  = Uuid::Create();
    const Uuid meshId = Uuid::Create();

    ASSERT_TRUE(SaveTextureProduct(bundleKey, texId, 0x22u));
    ASSERT_TRUE(SaveMaterialProduct(bundleKey, matId, texId, Vector4{1.f, 0.25f, 0.25f, 1.f}));
    ASSERT_TRUE(SaveMeshProduct(bundleKey, meshId, matId, 1.0f));

    // Verify catalog tracks Mesh -> Material -> Texture so transitive reverseDeps exist in AssetManager.
    std::vector<AssetCatalogDep> matDeps;
    std::vector<AssetCatalogDep> meshDeps;
    ASSERT_TRUE(AssetManager::Get()->GetCatalogDependencies(matId, matDeps));
    ASSERT_TRUE(AssetManager::Get()->GetCatalogDependencies(meshId, meshDeps));
    ASSERT_EQ(matDeps.size(), 1u);
    EXPECT_EQ(matDeps[0].uuid, texId);
    ASSERT_EQ(meshDeps.size(), 1u);
    EXPECT_EQ(meshDeps[0].uuid, matId);

    const auto host = RenderResourceHost::Create();
    const auto productsLoader = [](const Uuid &id) -> AssetPtr {
        return AssetManager::Get()->LoadAsset(id, AssetLoadPolicy::ProductsOnly);
    };
    AssetResourceFeeder feeder(host, MakeRound2ShaderResources(), productsLoader);
    const RendererInfo  info = MakeVulkanRendererInfo();

    const auto meshRes1 = ResolveUntilSettled<SceneResourceResult>([&] { return feeder.ResolveMesh(meshId, Uuid{}, info); });
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(meshRes1));
    const auto geoRes1 = ResolveUntilSettled<SceneMeshGeometryResult>([&] { return feeder.ResolveMeshGeometry(meshId, info); });
    ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(geoRes1));

    const auto         initialGeoHandle = std::get<SceneMeshGeometryHandle>(geoRes1);
    const MeshResHandle initialMeshId   = initialGeoHandle.mesh.GetHandle();
    const uint64_t      initialMeshRev  = initialGeoHandle.revision;
    ASSERT_TRUE(initialMeshId.IsValid());
    EXPECT_GE(initialMeshRev, 1u);

    const auto initialOps = host->DrainPendingOps();
    EXPECT_EQ(CountOpsForKind(initialOps, ResourceOpKind::CREATE_MESH), 1u);
    EXPECT_EQ(CountOpsForKind(initialOps, ResourceOpKind::CREATE_TEXTURE), 1u);
    EXPECT_EQ(CountOpsForKind(initialOps, ResourceOpKind::CREATE_MATERIAL_TEMPLATE), 1u);

    // Step 1: Republish ONLY the leaf Texture; Mesh geometry must NOT be marked dirty or hot-reloaded.
    const uint64_t meshGenBefore = AssetManager::Get()->GetAssetGeneration(meshId);
    ASSERT_TRUE(SaveTextureProduct(bundleKey, texId, 0xEEu));
    // Transitive reverseDeps advances meshId generation in AssetManager, so only outDirectChanged isolates texId.
    EXPECT_GT(AssetManager::Get()->GetAssetGeneration(meshId), meshGenBefore);

    feeder.Refresh();
    const auto meshRes2 = ResolveUntilSettled<SceneResourceResult>([&] { return feeder.ResolveMesh(meshId, Uuid{}, info); });
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(meshRes2));
    const auto geoRes2 = ResolveUntilSettled<SceneMeshGeometryResult>([&] { return feeder.ResolveMeshGeometry(meshId, info); });
    ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(geoRes2));

    const auto afterTexGeo = std::get<SceneMeshGeometryHandle>(geoRes2);
    EXPECT_EQ(afterTexGeo.mesh.GetHandle(), initialMeshId);
    EXPECT_EQ(afterTexGeo.revision, initialMeshRev);

    const auto afterTexOps = host->DrainPendingOps();
    EXPECT_GE(CountOpsForAsset(afterTexOps, ResourceOpKind::HOT_RELOAD_TEXTURE, texId), 1u);
    EXPECT_EQ(CountOpsForKind(afterTexOps, ResourceOpKind::HOT_RELOAD_MESH), 0u);
    EXPECT_EQ(CountOpsForKind(afterTexOps, ResourceOpKind::CREATE_MESH), 0u);

    // Step 2: Republish ONLY the Material; Mesh geometry still must NOT be marked dirty or hot-reloaded.
    ASSERT_TRUE(SaveMaterialProduct(bundleKey, matId, texId, Vector4{0.1f, 0.8f, 0.3f, 1.f}));
    feeder.Refresh();
    const auto meshRes3 = ResolveUntilSettled<SceneResourceResult>([&] { return feeder.ResolveMesh(meshId, Uuid{}, info); });
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(meshRes3));
    const auto geoRes3 = ResolveUntilSettled<SceneMeshGeometryResult>([&] { return feeder.ResolveMeshGeometry(meshId, info); });
    ASSERT_TRUE(std::holds_alternative<SceneMeshGeometryHandle>(geoRes3));

    const auto afterMatGeo = std::get<SceneMeshGeometryHandle>(geoRes3);
    EXPECT_EQ(afterMatGeo.mesh.GetHandle(), initialMeshId);
    EXPECT_EQ(afterMatGeo.revision, initialMeshRev);

    const auto afterMatOps = host->DrainPendingOps();
    EXPECT_GE(CountOpsForAsset(afterMatOps, ResourceOpKind::HOT_RELOAD_MATERIAL_TEMPLATE, matId), 1u);
    EXPECT_EQ(CountOpsForKind(afterMatOps, ResourceOpKind::HOT_RELOAD_MESH), 0u);
    EXPECT_EQ(CountOpsForKind(afterMatOps, ResourceOpKind::CREATE_MESH), 0u);
}

TEST_F(Round2FeederAndLodBlindTest, NonMaterialAndMaterialInstanceUpdatesPreserveCompiledShaderProgramsCache)
{
    // Disable ShaderCacheService memory-only cache so AssetResourceFeeder's own shader program cache is exercised directly.
    ScopedCountingCompiler compilerScope(false);
    std::string            bundleKey;
    const auto             bundleFs = MountTempBundle("sky_round2_programs_cache", bundleKey);
    ASSERT_NE(bundleFs, nullptr);

    const Uuid texId        = Uuid::Create();
    const Uuid baseMatId    = Uuid::Create();
    const Uuid siblingMatId = Uuid::Create();
    const Uuid inst1Id      = Uuid::Create();
    const Uuid inst2Id      = Uuid::Create();
    const Uuid meshAId      = Uuid::Create();
    const Uuid meshBId      = Uuid::Create();
    const Uuid unrelatedId  = Uuid::Create();
    const Uuid extraTexId   = Uuid::Create();

    ASSERT_TRUE(SaveTextureProduct(bundleKey, texId, 0x40u));
    ASSERT_TRUE(SaveMaterialProduct(bundleKey, baseMatId, texId, Vector4{1.f, 0.5f, 0.2f, 1.f}));
    ASSERT_TRUE(SaveMaterialProduct(bundleKey, siblingMatId, texId, Vector4{0.2f, 0.5f, 1.f, 1.f}));
    ASSERT_TRUE(SaveMaterialInstanceProduct(bundleKey, inst1Id, baseMatId, Uuid{}, Vector4{0.8f, 0.8f, 0.2f, 1.f}));
    ASSERT_TRUE(SaveMaterialInstanceProduct(bundleKey, inst2Id, baseMatId, Uuid{}, Vector4{0.2f, 0.9f, 0.6f, 1.f}));
    ASSERT_TRUE(SaveMeshProduct(bundleKey, meshAId, baseMatId, 1.0f));
    ASSERT_TRUE(SaveMeshProduct(bundleKey, meshBId, baseMatId, 2.0f));

    const auto host = RenderResourceHost::Create();
    const auto productsLoader = [](const Uuid &id) -> AssetPtr {
        return AssetManager::Get()->LoadAsset(id, AssetLoadPolicy::ProductsOnly);
    };
    AssetResourceFeeder feeder(host, MakeRound2ShaderResources(), productsLoader);
    const RendererInfo  info = MakeVulkanRendererInfo();

    const auto firstBase = ResolveUntilSettled<SceneResourceResult>([&] { return feeder.ResolveMesh(meshAId, baseMatId, info); });
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(firstBase));
    const auto firstInst = ResolveUntilSettled<SceneResourceResult>([&] { return feeder.ResolveMesh(meshAId, inst1Id, info); });
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(firstInst));

    const uint32_t compileCountAfterFirst = compilerScope.compiler.compileCalls.load(std::memory_order_acquire);
    ASSERT_GT(compileCountAfterFirst, 0u);
    (void)host->DrainPendingOps();

    // Notify an unrelated product UUID, publish an unrelated Texture, and republish MaterialInstance scalar/color override.
    AssetManager::Get()->NotifyProductsPublished(std::array<Uuid, 1>{unrelatedId}, bundleFs);
    ASSERT_TRUE(SaveTextureProduct(bundleKey, extraTexId, 0x99u));
    ASSERT_TRUE(SaveMaterialInstanceProduct(bundleKey, inst1Id, baseMatId, Uuid{}, Vector4{0.95f, 0.15f, 0.35f, 1.f}));

    feeder.Refresh();

    // Reloaded MaterialInstance + second mesh with BaseMaterial + second MaterialInstance + sibling material sharing the shader.
    const auto reloadedInst = ResolveUntilSettled<SceneResourceResult>([&] { return feeder.ResolveMesh(meshAId, inst1Id, info); });
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(reloadedInst));
    const auto secondMeshBase = ResolveUntilSettled<SceneResourceResult>([&] { return feeder.ResolveMesh(meshBId, baseMatId, info); });
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(secondMeshBase));
    const auto secondMeshInst = ResolveUntilSettled<SceneResourceResult>([&] { return feeder.ResolveMesh(meshBId, inst2Id, info); });
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(secondMeshInst));
    const auto siblingShaderMat = ResolveUntilSettled<SceneResourceResult>([&] { return feeder.ResolveMesh(meshBId, siblingMatId, info); });
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(siblingShaderMat));

    EXPECT_EQ(compilerScope.compiler.compileCalls.load(std::memory_order_acquire), compileCountAfterFirst);

    const auto ops = host->DrainPendingOps();
    EXPECT_GE(CountOpsForAsset(ops, ResourceOpKind::HOT_RELOAD_MATERIAL_INSTANCE, inst1Id), 1u);
    EXPECT_EQ(CountOpsForAsset(ops, ResourceOpKind::HOT_RELOAD_MATERIAL_TEMPLATE, baseMatId), 0u);
}

TEST_F(Round2FeederAndLodBlindTest, SkeletalRigSourceTiedToProductChangeSerialPreservesUnrelatedSkeletalCache)
{
    ShaderCompilerSlang compiler;
    auto               *prevCompiler = ShaderCompilerFactory::Get().GetCompiler();
    ShaderCompilerFactory::Get().Register(&compiler);
    struct RestoreSlangCompiler {
        IShaderCompiler *prev = nullptr;
        ~RestoreSlangCompiler()
        {
            ShaderCompilerFactory::Get().Register(prev);
        }
    } restoreCompiler{prevCompiler};

    ProductSerialRigSource      rigSource;
    ScopedRigSourceRegistration rigReg(rigSource);

    const auto files = TestShaderSources();
    ASSERT_NE(files, nullptr);

    std::string bundleKey;
    ASSERT_NE(MountTempBundle("sky_round2_skeletal_serial", bundleKey), nullptr);

    const Uuid meshId         = Uuid::Create();
    const Uuid skinId         = Uuid::Create();
    const Uuid rigId          = Uuid::Create();
    const Uuid rigGeneration  = Uuid::Create();
    const Uuid unrelatedTexId = Uuid::Create();

    const auto skinnedMesh = std::make_shared<TestInMemoryAsset<Mesh>>(meshId, 1u);
    auto &meshData        = skinnedMesh->Data();
    meshData              = ScenePrimitiveMesh(ScenePrimitive::CUBE);
    const auto positions  = meshData.vertexData;
    meshData.skinInput    = {123u, {"root"}};
    meshData.slotBounds   = {{true, meshData.bounds.ToAABB()}};
    meshData.vertexStride = 32u;
    meshData.vertexSize   = static_cast<uint64_t>(meshData.vertexCount) * meshData.vertexStride;
    meshData.vertexOffset = 0u;
    meshData.vertexData.assign(static_cast<size_t>(meshData.vertexSize), 0u);
    meshData.attributes.push_back({static_cast<uint8_t>(VertexSemantic::JOINTS), 0u, 0u, static_cast<uint32_t>(Format::U_RGBA8), 12u});
    meshData.attributes.push_back({static_cast<uint8_t>(VertexSemantic::WEIGHTS), 0u, 0u, static_cast<uint32_t>(Format::F_RGBA32), 16u});
    for (uint32_t i = 0u; i < meshData.vertexCount; ++i) {
        auto *vertex = meshData.vertexData.data() + static_cast<size_t>(i) * meshData.vertexStride;
        std::memcpy(vertex, positions.data() + static_cast<size_t>(i) * sizeof(Vector3), sizeof(Vector3));
        const float weight = 1.f;
        std::memcpy(vertex + 16, &weight, sizeof(weight));
    }
    meshData.indexOffset = meshData.vertexSize;
    std::vector<uint8_t> meshBulk(static_cast<size_t>(meshData.vertexSize + meshData.indexSize));
    std::memcpy(meshBulk.data(), meshData.vertexData.data(), static_cast<size_t>(meshData.vertexSize));
    std::memcpy(meshBulk.data() + meshData.indexOffset, meshData.indexData.data(), static_cast<size_t>(meshData.indexSize));
    skinnedMesh->AddBulk(meshBulk.data(), meshBulk.size());

    const auto skinAsset            = std::make_shared<TestInMemoryAsset<Skin>>(skinId, 1u);
    skinAsset->Data().binding.input = meshData.skinInput;
    skinAsset->Data().binding.binds = {{Matrix4::Identity(), "root", 0u}};

    SkeletalRigLayoutResult rigLayout;
    rigLayout.state                        = SkeletalPoseState::Ready;
    rigLayout.version                      = {rigId, rigGeneration, 1u, 777u};
    rigLayout.targetLayout.signature       = 777u;
    rigLayout.targetLayout.paths           = {"root"};
    rigLayout.targetLayout.referenceModels = {Matrix4::Identity()};
    rigSource.rigs[rigId]                  = rigLayout;

    ASSERT_TRUE(SaveTextureProduct(bundleKey, unrelatedTexId, 0x11u));

    std::unordered_map<Uuid, AssetPtr> table{{meshId, skinnedMesh}, {skinId, skinAsset}};
    const auto feeder = CreateTestSceneAssetSource(files, [&](const Uuid &id) -> AssetPtr {
        if (const auto it = table.find(id); it != table.end()) {
            return it->second;
        }
        return AssetManager::Get()->LoadAsset(id, AssetLoadPolicy::ProductsOnly);
    });

    const RendererInfo info{API::VULKAN, 1u};
    const auto         first = feeder->ResolveSkeletal(meshId, Uuid{}, skinId, rigId, info);
    if (const auto *err = std::get_if<RendererError>(&first)) {
        ADD_FAILURE() << err->message;
    }
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneSkeletalResources>>(first));
    const auto firstResources = std::get<std::shared_ptr<const SceneSkeletalResources>>(first);
    ASSERT_NE(firstResources, nullptr);
    EXPECT_EQ(rigSource.resolveRigCalls.load(std::memory_order_acquire), 1u);
    (void)feeder->GetResourceHost()->DrainPendingOps();

    // Republish an unrelated Texture product so AssetManager::GetProductChangeSerial() (and rigSource.GetChangeSerial()) advances.
    const uint64_t serialBefore = rigSource.GetChangeSerial();
    ASSERT_TRUE(SaveTextureProduct(bundleKey, unrelatedTexId, 0x77u));
    EXPECT_GT(rigSource.GetChangeSerial(), serialBefore);

    feeder->Refresh();
    const auto second = feeder->ResolveSkeletal(meshId, Uuid{}, skinId, rigId, info);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneSkeletalResources>>(second));
    const auto secondResources = std::get<std::shared_ptr<const SceneSkeletalResources>>(second);
    ASSERT_NE(secondResources, nullptr);

    // Unrelated product publication must preserve the cached SceneSkeletalResources entry instead of wiping skeletalCache.
    EXPECT_EQ(secondResources, firstResources);
    EXPECT_EQ(secondResources->binding, firstResources->binding);
    EXPECT_TRUE(feeder->GetResourceHost()->DrainPendingOps().empty());
}

TEST_F(Round2FeederAndLodBlindTest, DirtyFailedAndPendingEntriesDoNotRetryOnEveryActorResolveWithinFrame)
{
    ScopedCountingCompiler compilerScope(false);
    const auto             host = RenderResourceHost::Create();

    const Uuid matBad     = Uuid::Create();
    const Uuid matPending = Uuid::Create();
    const Uuid matGood    = Uuid::Create();
    const Uuid meshGood   = Uuid::Create();

    std::mutex                         storeMutex;
    std::unordered_map<Uuid, AssetPtr> store;
    store[matBad]     = MakeInMemoryMaterialAsset(matBad, 1u, Vector4{1.f, 0.f, 0.f, 1.f});
    store[matPending] = MakeInMemoryMaterialAsset(matPending, 1u, Vector4{0.f, 0.f, 1.f, 1.f});
    store[matGood]    = MakeInMemoryMaterialAsset(matGood, 1u, Vector4{0.f, 1.f, 0.f, 1.f});
    store[meshGood]   = MakeInMemoryMeshAsset(meshGood, 1u, 1.0f);

    std::atomic<uint32_t> badLoads{0u};
    std::atomic<uint32_t> pendingLoads{0u};

    const auto customLoader = [&](const Uuid &id) -> AssetPtr {
        if (id == matBad) {
            badLoads.fetch_add(1u, std::memory_order_acq_rel);
        } else if (id == matPending) {
            pendingLoads.fetch_add(1u, std::memory_order_acq_rel);
        }
        std::lock_guard<std::mutex> lock(storeMutex);
        const auto                  it = store.find(id);
        return it != store.end() ? it->second : AssetPtr{};
    };

    AssetResourceFeeder      feeder(host, MakeRound2ShaderResources(), customLoader);
    const RendererInfo       info    = MakeVulkanRendererInfo();
    const VertexSemanticMask posMask = MakePositionMask();

    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(feeder.ResolveMaterial(matBad, info, posMask)));
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(feeder.ResolveMaterial(matPending, info, posMask)));
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(feeder.ResolveMesh(meshGood, matGood, info)));

    // 1. Simulate broken/missing reload (loader returns nullptr) on matBad, then resolve 8 actors in one frame.
    {
        std::lock_guard<std::mutex> lock(storeMutex);
        store.erase(matBad);
    }
    badLoads.store(0u, std::memory_order_release);
    feeder.Invalidate(matBad);

    for (uint32_t actorIdx = 0u; actorIdx < 8u; ++actorIdx) {
        const auto res = feeder.ResolveMesh(meshGood, matGood, info);
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(res));
    }
    EXPECT_LE(badLoads.load(std::memory_order_acquire), 1u);

    // 2. Simulate pending async reload (Status::LOADING) on matPending, then resolve 8 actors in one frame.
    {
        std::lock_guard<std::mutex> lock(storeMutex);
        store[matPending] = MakeInMemoryMaterialAsset(matPending, 2u, Vector4{0.5f, 0.5f, 1.f, 1.f}, AssetBase::Status::LOADING);
    }
    pendingLoads.store(0u, std::memory_order_release);
    feeder.Invalidate(matPending);

    for (uint32_t actorIdx = 0u; actorIdx < 8u; ++actorIdx) {
        const auto res = feeder.ResolveMesh(meshGood, matGood, info);
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(res));
    }
    EXPECT_LE(pendingLoads.load(std::memory_order_acquire), 1u);
}

TEST_F(Round2FeederAndLodBlindTest, AsyncHotReloadRetainsLiveEntityInRenderSceneBridgeWithoutBlink)
{
    ScopedCountingCompiler compilerScope(false);
    const auto             host = RenderResourceHost::Create();

    const Uuid meshId = Uuid::Create();
    const Uuid matId  = Uuid::Create();

    std::mutex                         storeMutex;
    std::unordered_map<Uuid, AssetPtr> store;
    store[meshId] = MakeInMemoryMeshAsset(meshId, 1u, 1.0f, AssetBase::Status::LOADED);
    store[matId]  = MakeInMemoryMaterialAsset(matId, 1u, Vector4{0.7f, 0.7f, 0.7f, 1.f}, AssetBase::Status::LOADED);

    const auto feeder = std::make_shared<AssetResourceFeeder>(
        host,
        MakeRound2ShaderResources(),
        [&](const Uuid &id) -> AssetPtr {
            std::lock_guard<std::mutex> lock(storeMutex);
            const auto                  it = store.find(id);
            return it != store.end() ? it->second : AssetPtr{};
        },
        nullptr,
        SceneMaterialCompilation::Asynchronous);

    WorldPtr world = World::CreateWorld();
    Actor   *actor = world->CreateActor("AsyncHotReloadActor");
    auto    *mesh  = actor->AddComponent<StaticMeshComponent>();
    ASSERT_NE(mesh, nullptr);
    mesh->SetMeshUuid(meshId);
    mesh->SetMaterialUuid(matId);

    const RendererInfo info = MakeVulkanRendererInfo();
    RenderSceneBridge  bridge(info, feeder);
    bridge.SetWorld(world.Get());

    uint64_t        sequence = 0u;
    RenderEntityRef liveEntity{};
    const auto      deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        FramePacket pkt;
        pkt.sequence = ++sequence;
        ASSERT_FALSE(bridge.Append(pkt, kBlindTestScene).has_value());
        const auto created = ExtractPacketCommands<CreateRenderEntity>(pkt);
        if (!created.empty()) {
            ASSERT_EQ(created.size(), 1u);
            liveEntity = created.front().id;
            break;
        }
        AssetExecutor::Get()->WaitForAll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(liveEntity.entity.IsValid());
    const std::array<Uuid, 1> actorIds{actor->GetUuid()};
    ASSERT_EQ(bridge.LiveEntities(actorIds).size(), 1u);
    EXPECT_EQ(bridge.LiveEntities(actorIds).front().id, liveEntity);

    // Replace meshId with a v2 asset still in Status::LOADING and invalidate the feeder cache.
    const auto loadingReplacement = MakeInMemoryMeshAsset(meshId, 2u, 2.5f, AssetBase::Status::LOADING);
    {
        std::lock_guard<std::mutex> lock(storeMutex);
        store[meshId] = loadingReplacement;
    }
    feeder->Invalidate(meshId);

    // Syncing RenderSceneBridge while the replacement is LOADING must retain the live entity without retiring it.
    const auto retainedDuringLoad = feeder->ResolveMesh(meshId, matId, info);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(retainedDuringLoad));

    FramePacket pendingFrame;
    pendingFrame.sequence = ++sequence;
    ASSERT_FALSE(bridge.Append(pendingFrame, kBlindTestScene).has_value());
    EXPECT_TRUE(ExtractPacketCommands<DestroyRenderEntity>(pendingFrame).empty());
    ASSERT_EQ(bridge.LiveEntities(actorIds).size(), 1u);
    EXPECT_EQ(bridge.LiveEntities(actorIds).front().id, liveEntity);

    // Force an actor re-evaluation while replacement is still LOADING to guarantee bridge queries feeder->ResolveMesh.
    mesh->SetReceiveShadow(false);
    FramePacket forcedEvalFrame;
    forcedEvalFrame.sequence = ++sequence;
    ASSERT_FALSE(bridge.Append(forcedEvalFrame, kBlindTestScene).has_value());
    EXPECT_TRUE(ExtractPacketCommands<DestroyRenderEntity>(forcedEvalFrame).empty());
    ASSERT_EQ(bridge.LiveEntities(actorIds).size(), 1u);
    EXPECT_EQ(bridge.LiveEntities(actorIds).front().id, liveEntity);

    // Finish loading v2 and pump through async bulk staging; zero DestroyRenderEntity commands may fire at any step.
    loadingReplacement->SetStatusForTest(AssetBase::Status::LOADED);
    FramePacket stagingFrame;
    stagingFrame.sequence = ++sequence;
    ASSERT_FALSE(bridge.Append(stagingFrame, kBlindTestScene).has_value());
    EXPECT_TRUE(ExtractPacketCommands<DestroyRenderEntity>(stagingFrame).empty());

    AssetExecutor::Get()->WaitForAll();
    FramePacket settledFrame;
    settledFrame.sequence = ++sequence;
    ASSERT_FALSE(bridge.Append(settledFrame, kBlindTestScene).has_value());
    EXPECT_TRUE(ExtractPacketCommands<DestroyRenderEntity>(settledFrame).empty());
    ASSERT_EQ(bridge.LiveEntities(actorIds).size(), 1u);
    EXPECT_EQ(bridge.LiveEntities(actorIds).front().id, liveEntity);
}

TEST_F(Round2FeederAndLodBlindTest, LodGroupComponentHotReloadsWhenLodGroupAssetIsRepublished)
{
    std::string bundleKey;
    ASSERT_NE(MountTempBundle("sky_round2_lodgroup_hotreload", bundleKey), nullptr);

    const Uuid mesh0Id    = Uuid::CreateWithSeed(9801u);
    const Uuid mesh1Id    = Uuid::CreateWithSeed(9802u);
    const Uuid lodGroupId = Uuid::Create();
    const Uuid otherLodId = Uuid::Create();

    ASSERT_TRUE(SaveLodGroupProduct(bundleKey, lodGroupId, {{0.5f, mesh0Id}}));
    ASSERT_TRUE(SaveLodGroupProduct(bundleKey, otherLodId, {{0.9f, mesh0Id}}));

    WorldPtr world = World::CreateWorld();
    Actor   *actor = world->CreateActor("LodActor");
    auto    *lod   = actor->AddComponent<LodGroupComponent>();
    ASSERT_NE(lod, nullptr);
    lod->SetLoadPolicy(AssetLoadPolicy::ProductsOnly);
    lod->SetLodGroupUuid(lodGroupId);

    // Also test a JSON-deserialized LodGroupComponent attached to a second actor.
    std::stringstream serialized;
    StreamArchive     storage(serialized);
    {
        JsonOutputArchive writer(storage);
        lod->SaveJson(writer);
    }
    Actor *deserializedActor = world->CreateActor("DeserializedLodActor");
    auto  *deserializedLod   = deserializedActor->AddComponent<LodGroupComponent>();
    ASSERT_NE(deserializedLod, nullptr);
    deserializedLod->SetLoadPolicy(AssetLoadPolicy::ProductsOnly);
    {
        JsonInputArchive reader(storage);
        deserializedLod->LoadJson(reader);
        ASSERT_TRUE(reader.GetError().empty()) << reader.GetError();
        deserializedLod->OnSerialized();
    }

    const auto pumpLodSlots = [&]() {
        for (int iter = 0; iter < 12; ++iter) {
            (void)lod->IsLodGroupLoaded();
            (void)lod->GetLodGroupAsset();
            (void)deserializedLod->IsLodGroupLoaded();
            (void)deserializedLod->GetLodGroupAsset();
            AssetExecutor::Get()->WaitForAll();
            world->Tick(0.016f);
        }
    };

    pumpLodSlots();
    ASSERT_TRUE(lod->IsLodGroupLoaded());
    ASSERT_NE(lod->GetLodGroupAsset(), nullptr);
    ASSERT_EQ(lod->GetLodGroupAsset()->Data().levels.size(), 1u);
    EXPECT_FLOAT_EQ(lod->GetLodGroupAsset()->Data().levels[0].screenSize, 0.5f);

    ASSERT_TRUE(deserializedLod->IsLodGroupLoaded());
    ASSERT_NE(deserializedLod->GetLodGroupAsset(), nullptr);
    ASSERT_EQ(deserializedLod->GetLodGroupAsset()->Data().levels.size(), 1u);
    EXPECT_FLOAT_EQ(deserializedLod->GetLodGroupAsset()->Data().levels[0].screenSize, 0.5f);

    // Republishing an unrelated LodGroup UUID must leave the bound v1 asset untouched.
    const auto *v1Ptr = lod->GetLodGroupAsset();
    ASSERT_TRUE(SaveLodGroupProduct(bundleKey, otherLodId, {{0.8f, mesh0Id}, {0.3f, mesh1Id}}));
    pumpLodSlots();
    ASSERT_NE(lod->GetLodGroupAsset(), nullptr);
    EXPECT_EQ(lod->GetLodGroupAsset(), v1Ptr);
    EXPECT_EQ(lod->GetLodGroupAsset()->Data().levels.size(), 1u);

    // Republish v2 under the SAME lodGroupId (2 levels: 0.75 / 0.25) and verify automatic hot-reload.
    ASSERT_TRUE(SaveLodGroupProduct(bundleKey, lodGroupId, {{0.75f, mesh0Id}, {0.25f, mesh1Id}}));
    pumpLodSlots();

    ASSERT_TRUE(lod->IsLodGroupLoaded());
    ASSERT_NE(lod->GetLodGroupAsset(), nullptr);
    ASSERT_EQ(lod->GetLodGroupAsset()->Data().levels.size(), 2u);
    EXPECT_FLOAT_EQ(lod->GetLodGroupAsset()->Data().levels[0].screenSize, 0.75f);
    EXPECT_EQ(lod->GetLodGroupAsset()->Data().levels[0].mesh, mesh0Id);
    EXPECT_FLOAT_EQ(lod->GetLodGroupAsset()->Data().levels[1].screenSize, 0.25f);
    EXPECT_EQ(lod->GetLodGroupAsset()->Data().levels[1].mesh, mesh1Id);

    ASSERT_TRUE(deserializedLod->IsLodGroupLoaded());
    ASSERT_NE(deserializedLod->GetLodGroupAsset(), nullptr);
    ASSERT_EQ(deserializedLod->GetLodGroupAsset()->Data().levels.size(), 2u);
    EXPECT_FLOAT_EQ(deserializedLod->GetLodGroupAsset()->Data().levels[0].screenSize, 0.75f);
    EXPECT_FLOAT_EQ(deserializedLod->GetLodGroupAsset()->Data().levels[1].screenSize, 0.25f);
}
