#include "SceneAssetFixtures.h"
#include "ShaderSourcesFixture.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <aurora/adaptor/assets/MaterialAsset.h>
#include <aurora/adaptor/assets/MaterialInstanceAsset.h>
#include <aurora/adaptor/components/StaticMeshComponent.h>
#include <aurora/adaptor/renderer/AssetResourceFeeder.h>
#include <aurora/adaptor/renderer/RenderSceneBridge.h>
#include <aurora/pipeline/SceneMaterialContract.h>
#include <aurora/renderer/MaterialBinder.h>
#include <aurora/shader/IShaderCompiler.h>
#include <aurora/shader/ShaderCacheService.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <chrono>
#include <condition_variable>
#include <core/file/FileSystem.h>
#include <cstring>
#include <filesystem>
#include <framework/asset/AssetEvent.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/world/World.h>
#include <future>
#include <gtest/gtest.h>
#include <mutex>
#include <thread>

using namespace sky;
using namespace sky::aurora;

TEST(SceneMaterialSource, PipelineRecognizesBuiltInLitFromShaderIdentity)
{
    ShaderCompilerSlang compiler;
    struct Registration {
        IShaderCompiler *previous;
        ~Registration()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } registration{ShaderCompilerFactory::Get().GetCompiler()};
    ShaderCompilerFactory::Get().Register(&compiler);
    auto files = TestShaderSources();
    ASSERT_TRUE(files);
    auto               source = CreateTestSceneAssetSource(files);
    VertexSemanticMask mask;
    mask.Set(VertexSemantic::POSITION);
    for (const auto id : {SceneLitMaterialId(), SceneUnlitMaterialId()}) {
        const auto result = source->ResolveMaterial(id, RendererInfo{.backend = API::VULKAN}, mask);
        if (const auto *error = std::get_if<RendererError>(&result))
            ADD_FAILURE() << error->message;
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(result));
        const auto &ready = std::get<std::shared_ptr<const SceneMaterialResources>>(result);
        ASSERT_TRUE(ready->materialData);
        EXPECT_TRUE(ready->materialProxy.IsValid());
        EXPECT_TRUE(ready->instanceProxy.IsValid());
        EXPECT_NE(ready->materialData->schema.set2Layout.layoutFingerprint, 0u);
        const auto &opaqueTech = ready->materialData->techniques.front();
        MaterialOverrideInput defaults;
        for (const auto &v : opaqueTech.parameters.values) {
            defaults.fields.emplace_back(v.name, v.value);
        }
        auto packed = MaterialBinder::PackDefaultBlob(ready->materialData->schema.set2Layout, defaults);
        ASSERT_TRUE(std::holds_alternative<MaterialParamBlob>(packed));
        const MaterialRenderState state{opaqueTech.program.blend, opaqueTech.program.depth, opaqueTech.program.cullMode};
        const auto facts = MaterialBinder::ExtractSurfaceFacts(ready->materialData->schema.set2Layout, std::get<MaterialParamBlob>(packed), state, 1u);
        EXPECT_TRUE(facts.giEligible);
        EXPECT_TRUE(facts.opaquePickable);
        EXPECT_NEAR(facts.giDiffuse.x, 0.65f, 1e-4f);
        EXPECT_NEAR(facts.giDiffuse.y, 0.72f, 1e-4f);
        EXPECT_NEAR(facts.giDiffuse.z, 0.82f, 1e-4f);
    }
}

TEST(SceneImageConversion, CompleteEnvironmentMipChainKeepsAllCookedBytes)
{
    Asset<Texture> asset;
    asset.SetUuid(Uuid::CreateWithSeed(715));
    auto &data     = asset.Data();
    data.format    = PixelFormat::RGBA8_UNORM;
    data.width     = 256;
    data.height    = 128;
    data.mipLevels = 9;
    for (uint32_t level = 0; level < data.mipLevels; ++level) {
        const auto offset = static_cast<uint32_t>(data.rawData.size());
        const auto size   = std::max(1u, data.width >> level) * std::max(1u, data.height >> level) * 4;
        data.slices.push_back({offset, size, level});
        for (uint32_t i = 0; i < size; ++i)
            data.rawData.push_back(static_cast<uint8_t>((level * 31 + i * 13) % 251 + 1));
    }
    data.dataSize = data.rawData.size();
    RenderImageLayout layout;
    const auto        converted = ConvertSceneTextureData(asset, RendererInfo{.backend = API::VULKAN}, SceneImageUsage::ENVIRONMENT, &layout);
    ASSERT_TRUE(std::holds_alternative<DecodedTextureData>(converted));
    const auto &decoded = std::get<DecodedTextureData>(converted);
    EXPECT_EQ(layout.mipLevels, 9u);
    EXPECT_EQ(layout.format, PixelFormat::RGBA8_UNORM);
    EXPECT_EQ(decoded.desc.mipLevels, 9u);
    EXPECT_EQ(decoded.desc.format, PixelFormat::RGBA8_UNORM);
    ASSERT_EQ(decoded.mips.size(), 9u);
    std::vector<uint8_t> combined;
    for (const auto &mip : decoded.mips) {
        combined.insert(combined.end(), mip.bytes.begin(), mip.bytes.end());
    }
    EXPECT_EQ(combined, data.rawData);
    EXPECT_EQ(combined.size(), 174764u);
}

TEST(SceneImageConversion, OwnsReorderedMipBytesAndRejectsInvalidRadianceOrSlices)
{
    Asset<Texture> asset;
    asset.SetUuid(Uuid::CreateWithSeed(712));
    auto &data     = asset.Data();
    data.format    = PixelFormat::RGBA16_SFLOAT;
    data.width     = 2;
    data.mipLevels = 2;
    data.dataSize  = 24;
    data.slices    = {{16, 8, 1}, {0, 16, 0}};
    data.rawData.resize(24);
    for (size_t offset = 0; offset < data.rawData.size(); offset += 2) {
        const uint16_t half = offset < 16 ? 0x4400 : 0x3800;
        std::memcpy(data.rawData.data() + offset, &half, 2);
    }
    RenderImageLayout layout;
    const auto        result = ConvertSceneTextureData(asset, RendererInfo{.backend = API::VULKAN}, SceneImageUsage::ENVIRONMENT, &layout);
    ASSERT_TRUE(std::holds_alternative<DecodedTextureData>(result));
    const auto &decoded = std::get<DecodedTextureData>(result);
    ASSERT_EQ(decoded.mips.size(), 2u);
    std::vector<uint8_t> combined;
    for (const auto &mip : decoded.mips) {
        combined.insert(combined.end(), mip.bytes.begin(), mip.bytes.end());
    }
    EXPECT_EQ(combined, data.rawData);
    EXPECT_EQ(layout.format, PixelFormat::RGBA16_SFLOAT);
    const auto original = data;
    for (uint16_t invalid : {uint16_t{0x7c00}, uint16_t{0x7e00}, uint16_t{0xbc00}}) {
        std::memcpy(data.rawData.data(), &invalid, 2);
        EXPECT_TRUE(std::holds_alternative<RendererError>(ConvertSceneTextureData(asset, RendererInfo{.backend = API::VULKAN})));
    }
    std::vector<uint8_t> recheck;
    for (const auto &mip : decoded.mips) {
        recheck.insert(recheck.end(), mip.bytes.begin(), mip.bytes.end());
    }
    EXPECT_EQ(recheck, original.rawData);
    data                  = original;
    data.slices[0].offset = 8;
    EXPECT_TRUE(std::holds_alternative<RendererError>(ConvertSceneTextureData(asset, RendererInfo{.backend = API::VULKAN})));
    data                    = original;
    data.slices[0].mipLevel = 0;
    EXPECT_TRUE(std::holds_alternative<RendererError>(ConvertSceneTextureData(asset, RendererInfo{.backend = API::VULKAN})));
    data      = original;
    data.type = ImageAssetType::TEXTURE_CUBE;
    EXPECT_TRUE(std::holds_alternative<RendererError>(ConvertSceneTextureData(asset, RendererInfo{.backend = API::VULKAN})));
}

TEST(SceneImageConversion, PendingAndMissingAssetsRemainExplicit)
{
    auto pending = std::make_shared<Asset<Texture>>();
    pending->SetType(Name(AssetTraits<Texture>::ASSET_TYPE.data()));
    auto source = CreateTestSceneAssetSource({}, [pending](const Uuid &) { return pending; });
    EXPECT_TRUE(std::holds_alternative<std::monostate>(source->ResolveImage(Uuid::CreateWithSeed(713), RendererInfo{.backend = API::VULKAN})));
    source = CreateTestSceneAssetSource({}, [](const Uuid &) { return AssetPtr{}; });
    EXPECT_TRUE(std::holds_alternative<RendererError>(source->ResolveImage(Uuid::CreateWithSeed(713), RendererInfo{.backend = API::VULKAN})));
}

TEST(SceneImageConversion, MaterialColorAndLinearDataKeepDifferentNativeFormats)
{
    Asset<Texture> asset;
    asset.SetUuid(Uuid::CreateWithSeed(714));
    auto &data  = asset.Data();
    data.format = PixelFormat::RGBA8_SRGB;
    data.width = data.height = 1;
    data.dataSize            = 4;
    data.slices              = {{0, 4, 0}};
    data.rawData             = {128, 64, 32, 255};
    RenderImageLayout colorLayout;
    const auto        color = ConvertSceneTextureData(asset, RendererInfo{.backend = API::METAL}, SceneImageUsage::MATERIAL, &colorLayout);
    ASSERT_TRUE(std::holds_alternative<DecodedTextureData>(color));
    const auto &decoded = std::get<DecodedTextureData>(color);
    EXPECT_EQ(colorLayout.format, PixelFormat::RGBA8_SRGB);
    EXPECT_EQ(decoded.desc.format, PixelFormat::RGBA8_SRGB);
    ASSERT_EQ(decoded.mips.size(), 1u);
    EXPECT_EQ(decoded.mips.front().bytes, data.rawData);
    EXPECT_TRUE(std::holds_alternative<RendererError>(ConvertSceneTextureData(asset, RendererInfo{.backend = API::METAL}, SceneImageUsage::ENVIRONMENT)));

    data.format = PixelFormat::RGBA8_UNORM;
    RenderImageLayout linearLayout;
    const auto        linear = ConvertSceneTextureData(asset, RendererInfo{.backend = API::METAL}, SceneImageUsage::MATERIAL, &linearLayout);
    ASSERT_TRUE(std::holds_alternative<DecodedTextureData>(linear));
    EXPECT_EQ(linearLayout.format, PixelFormat::RGBA8_UNORM);
    EXPECT_EQ(std::get<DecodedTextureData>(linear).desc.format, PixelFormat::RGBA8_UNORM);
    data.rawData[0] = 255;
    EXPECT_EQ(decoded.mips.front().bytes.front(), 128u);
}

namespace {
    class InactiveMaterialCompiler final : public IShaderCompiler {
    public:
        explicit InactiveMaterialCompiler(bool activeImage = false) : activeImage(activeImage)
        {
        }
        ShaderProducerIdentity GetProducerIdentity() const override
        {
            return {"inactive-material-fixture", activeImage ? "active-image" : "1", 1, ShaderReflection::kProtocolVersion, 0};
        }
        bool Compile(const ShaderCompileDesc &desc, ShaderCompileResult &out) override
        {
            out                       = {};
            out.identity              = {.sourcePath  = desc.sourcePath,
                                         .sourceEntry = desc.entry,
                                         .nativeEntry = desc.entry,
                                         .stage       = desc.stage,
                                         .sourceHash  = desc.sourceHash,
                                         .variantHash = desc.variantHash,
                                         .layoutFp    = desc.layoutFp,
                                         .schemaFp    = desc.schemaFp,
                                         .environment = desc.environment,
                                         .producer    = GetProducerIdentity()};
            auto &reflection          = out.reflection;
            reflection.kind           = ShaderReflectionKind::STAGE;
            reflection.complete       = true;
            reflection.stages         = ShaderStageFlags(desc.stage);
            reflection.bindingModel   = ShaderBindingModel::VULKAN_DESCRIPTORS;
            reflection.declarations   = {{.name             = "inactiveValues",
                                          .type             = ShaderResourceType::UNIFORM_BUFFER,
                                          .set              = 2,
                                          .binding          = 1,
                                          .stages           = ShaderStageFlags(desc.stage),
                                          .declarationOwner = "fixture/inactive"},
                                         {.name             = "inactiveImage",
                                          .type             = ShaderResourceType::SAMPLED_IMAGE,
                                          .set              = 2,
                                          .binding          = 2,
                                          .texture          = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, 4},
                                          .stages           = ShaderStageFlags(desc.stage),
                                          .declarationOwner = "fixture/inactive"},
                                         {.name             = "inactiveSampler",
                                          .type             = ShaderResourceType::SAMPLER,
                                          .set              = 2,
                                          .binding          = 3,
                                          .sampler          = ShaderSamplerType::REGULAR,
                                          .stages           = ShaderStageFlags(desc.stage),
                                          .declarationOwner = "fixture/inactive"}};
            reflection.declaredBlocks = {
                {"inactiveValues",
                 "Values",
                 2,
                 1,
                 16,
                 {{.name = "tint", .size = 16, .scalarType = ShaderScalarType::FLOAT, .kind = ShaderTypeKind::VECTOR, .cols = 4, .alignment = 16}},
                 16}};
            if (activeImage) {
                reflection.blocks         = {reflection.declaredBlocks[0]};
                reflection.resources      = {reflection.declarations[0], reflection.declarations[1]};
                reflection.nativeBindings = {
                    {.set = 2, .binding = 1, .stage = desc.stage, .index = 1, .category = ShaderNativeCategory::DESCRIPTOR, .space = 2},
                    {.set = 2, .binding = 2, .stage = desc.stage, .index = 2, .category = ShaderNativeCategory::DESCRIPTOR, .space = 2}};
            }
            out.data = {3, 2, 35, 7, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0};
            return SealShaderArtifact(out, out.errorInfo);
        }

    private:
        bool activeImage = false;
    };
    class LoadedMaterialAsset : public Asset<Material> {
    public:
        LoadedMaterialAsset()
        {
            SetUuid(Uuid::Create());
            SetType(Name(AssetTraits<Material>::ASSET_TYPE.data()));
            status.store(Status::LOADED);
        }
        void BumpRevision()
        {
            ++revision;
        }
    };
    class LoadedTextureAsset : public Asset<Texture> {
    public:
        LoadedTextureAsset()
        {
            SetUuid(Uuid::Create());
            SetType(Name(AssetTraits<Texture>::ASSET_TYPE.data()));
            status.store(Status::LOADED);
            auto &data = Data();
            data.width = data.height = 1;
            data.format              = PixelFormat::RGBA8_SRGB;
            data.dataSize            = 4;
            data.slices              = {{0, 4, 0}};
            data.rawData             = {128, 64, 32, 255};
        }
        void BumpRevision()
        {
            ++revision;
        }
    };
} // namespace

TEST(SceneMaterialSource, IndependentMaterialOwnsTextureVersionsWithoutLoadingAnyMesh)
{
    InactiveMaterialCompiler compiler(true);
    struct Registration {
        IShaderCompiler *previous;
        ~Registration()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } registration{ShaderCompilerFactory::Get().GetCompiler()};
    ShaderCompilerFactory::Get().Register(&compiler);
    auto                  material = std::make_shared<LoadedMaterialAsset>();
    auto                  texture  = std::make_shared<LoadedTextureAsset>();
    MaterialTechniqueData technique;
    technique.tag               = "opaque";
    technique.program           = {{"fixture/Reload.slang", "VSMain"}, {"fixture/Reload.slang", "FSMain"}};
    technique.aliases           = {{"color", "inactiveImage"}};
    material->Data().techniques = {technique};
    material->Data().properties = {{"color", MaterialPropertyType::TEXTURE2D, texture->GetUuid()}};
    auto files                  = std::make_shared<ShaderFileSystem>();
    files->AddVirtualFile("fixture/Reload.slang", "fixture");
    files->AddVirtualFile("aurora/config/pipeline_variants.json", R"({"reservedBits":16,"variants":[]})");
    files->AddVirtualFile("fixture/Reload.slang.json", R"({"entries":["VSMain","FSMain"],"variants":[]})");
    auto host = RenderResourceHost::Create();
    ShaderResources shaders;
    shaders.mode    = ShaderResourceMode::DEVELOPMENT;
    shaders.sources = files;
    auto source     = std::make_shared<AssetResourceFeeder>(host, std::move(shaders), [material, texture](const Uuid &id) -> AssetPtr {
        if (id == material->GetUuid())
            return material;
        if (id == texture->GetUuid())
            return texture;
        ADD_FAILURE() << "Independent material must not request an unrelated mesh or asset";
        return {};
    });
    VertexSemanticMask mask;
    mask.Set(VertexSemantic::POSITION);
    const auto resolve = [&] { return source->ResolveMaterial(material->GetUuid(), RendererInfo{.backend = API::VULKAN}, mask); };
    const auto first   = resolve();
    if (const auto *error = std::get_if<RendererError>(&first))
        ADD_FAILURE() << error->message;
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(first));
    const auto original = std::get<std::shared_ptr<const SceneMaterialResources>>(first);
    ASSERT_EQ(original->dependencyTextures.size(), 1u);
    ASSERT_TRUE(original->materialData);
    ASSERT_FALSE(original->materialData->techniques.empty());
    ASSERT_FALSE(original->materialData->techniques.front().parameters.images.empty());
    const auto oldKey       = original->materialData->techniques.front().parameters.images.front().resource;
    const auto oldTexHandle = original->dependencyTextures.front().GetHandle();
    const auto initialOps   = host->DrainPendingOps();
    const auto initialTexOp = std::ranges::find_if(
        initialOps, [&](const ResourceOp &op) { return op.kind == ResourceOpKind::CREATE_TEXTURE && op.texture == oldTexHandle; });
    ASSERT_NE(initialTexOp, initialOps.end());
    ASSERT_TRUE(initialTexOp->textureData && !initialTexOp->textureData->mips.empty());
    EXPECT_EQ(initialTexOp->textureData->mips.front().bytes.front(), 128u);

    texture->Data().rawData[0] = 255;
    source->Invalidate(texture->GetUuid());
    const auto second = resolve();
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(second));
    const auto revised = std::get<std::shared_ptr<const SceneMaterialResources>>(second);
    ASSERT_EQ(revised->dependencyTextures.size(), 1u);
    EXPECT_EQ(revised->dependencyTextures.front().GetHandle(), oldTexHandle);
    const auto reloadOps   = host->DrainPendingOps();
    const auto reloadTexOp = std::ranges::find_if(
        reloadOps, [&](const ResourceOp &op) { return op.kind == ResourceOpKind::HOT_RELOAD_TEXTURE && op.texture == oldTexHandle; });
    ASSERT_NE(reloadTexOp, reloadOps.end());
    ASSERT_TRUE(reloadTexOp->textureData && !reloadTexOp->textureData->mips.empty());
    EXPECT_EQ(reloadTexOp->textureData->mips.front().bytes.front(), 255u);
    EXPECT_EQ(initialTexOp->textureData->mips.front().bytes.front(), 128u);
    ASSERT_TRUE(revised->materialData);
    bool linked = false;
    for (const auto &entry : revised->materialData->techniques)
        for (const auto &image : entry.parameters.images) {
            EXPECT_EQ(image.resource.product, oldKey.product);
            EXPECT_GT(image.resource.revision, oldKey.revision);
            EXPECT_EQ(image.resource.revision, reloadTexOp->revision);
            linked = true;
        }
    EXPECT_TRUE(linked);
}

namespace {
    using namespace std::chrono_literals;

    class GatedMaterialCompiler final : public IShaderCompiler {
    public:
        explicit GatedMaterialCompiler(std::shared_ptr<IShaderCompiler> implementation = std::make_shared<InactiveMaterialCompiler>())
            : compiler(std::move(implementation))
        {
        }
        ShaderProducerIdentity GetProducerIdentity() const override
        {
            return compiler->GetProducerIdentity();
        }
        ShaderProducerIdentity GetProducerIdentity(ShaderTarget target) const override
        {
            return compiler->GetProducerIdentity(target);
        }
        bool InspectVariants(const ShaderCompileDesc &desc, std::vector<ShaderVariantBinding> &bindings, std::string &error) override
        {
            if (std::this_thread::get_id() == host) {
                error = "Material shader inspection ran on the host thread";
                return false;
            }
            return compiler->InspectVariants(desc, bindings, error);
        }
        bool Compile(const ShaderCompileDesc &desc, ShaderCompileResult &out) override
        {
            std::unique_lock lock(mutex);
            ++calls;
            changed.notify_all();
            if (std::this_thread::get_id() == host) {
                out.errorInfo = "Material compilation ran on the host thread";
                return false;
            }
            if (!changed.wait_for(lock, 5s, [&] { return released; }) || fail) {
                out.errorInfo = "Gated shader compilation failed";
                return false;
            }
            lock.unlock();
            return compiler->Compile(desc, out);
        }
        bool WaitForEntry()
        {
            std::unique_lock lock(mutex);
            return changed.wait_for(lock, 5s, [&] { return calls != 0; });
        }
        void Release(bool failCompile = false)
        {
            std::lock_guard lock(mutex);
            fail     = failCompile;
            released = true;
            changed.notify_all();
        }

        std::atomic_uint32_t calls{0};

    private:
        const std::thread::id            host = std::this_thread::get_id();
        std::shared_ptr<IShaderCompiler> compiler;
        std::mutex                       mutex;
        std::condition_variable          changed;
        bool                             released = false, fail = false;
    };

    class AsyncSceneMaterialSource : public testing::Test {
    protected:
        void SetUp() override
        {
            previousMemoryOnlyCache = ShaderCacheService::Get().IsMemoryOnlyCacheEnabled();
            ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(false);
            ASSERT_TRUE(ShaderCompilerFactory::Get().RegisterOwned(compiler));
            files = std::make_shared<ShaderFileSystem>();
            files->AddVirtualFile("aurora/config/pipeline_variants.json", R"({"reservedBits":16,"variants":[]})");
            files->AddVirtualFile("fixture/Scene.slang", "fixture");
            files->AddVirtualFile("fixture/Scene.slang.json", R"({"entries":["VSMain","FSMain"],"variants":[]})");
            MaterialTechniqueData technique;
            technique.tag     = "opaque";
            technique.program = {{"fixture/Scene.slang", "VSMain"}, {"fixture/Scene.slang", "FSMain"}};
            for (const auto &material : materials)
                material->Data().techniques = {technique};
            source = CreateTestSceneAssetSource(
                files,
                [this](const Uuid &id) -> AssetPtr {
                    for (const auto &material : materials)
                        if (material->GetUuid() == id)
                            return material;
                    return {};
                },
                {}, {}, SceneMaterialCompilation::Asynchronous);
        }
        void TearDown() override
        {
            compiler->Release();
            source.reset();
            ShaderCompilerFactory::Get().Unregister(compiler.get());
            ShaderCacheService::Get().SetMemoryOnlyCacheEnabled(previousMemoryOnlyCache);
        }
        SceneResourceResult Resolve(size_t material)
        {
            return source->ResolveMesh(ScenePrimitiveId(ScenePrimitive::CUBE), materials[material]->GetUuid(), RendererInfo{.backend = API::VULKAN});
        }
        SceneResourceResult Await(size_t material)
        {
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            auto       result   = Resolve(material);
            while (std::holds_alternative<std::monostate>(result) && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(1ms);
                result = Resolve(material);
            }
            return result;
        }

        std::array<std::shared_ptr<LoadedMaterialAsset>, 2> materials{std::make_shared<LoadedMaterialAsset>(),
                                                                      std::make_shared<LoadedMaterialAsset>()};
        std::shared_ptr<GatedMaterialCompiler>              compiler = std::make_shared<GatedMaterialCompiler>();
        std::shared_ptr<ShaderFileSystem>                   files;
        std::shared_ptr<AssetResourceFeeder>                source;
        bool                                                previousMemoryOnlyCache = false;
    };

    class AsyncVirtualSceneMaterialSource : public AsyncSceneMaterialSource {
    protected:
        void SetUp() override
        {
            compiler = std::make_shared<GatedMaterialCompiler>(std::make_shared<ShaderCompilerSlang>());
            AsyncSceneMaterialSource::SetUp();
            ASSERT_TRUE(files->AddVirtualFile("fixture/Scene.slang", R"(
#define SURFACE_HEADER "fixture/Surface.slangh"
#include SURFACE_HEADER
struct VertexOutput { float4 position : SV_Position; };
[shader("vertex")]
VertexOutput VSMain(float3 position : POSITION)
{
    VertexOutput result;
    result.position = float4(position, 1);
    return result;
}
[shader("fragment")]
float4 FSMain(VertexOutput input) : SV_Target { return SurfaceColor(); }
)"));
            ASSERT_TRUE(files->AddVirtualFile("fixture/Surface.slangh", "float4 SurfaceColor() { return float4(0.25, 0.5, 0.75, 1); }"));
        }
    };
} // namespace

TEST_F(AsyncVirtualSceneMaterialSource, MacroIncludeUsesOwnedSourcesAfterAuthoringChanges)
{
    ASSERT_TRUE(std::holds_alternative<std::monostate>(Resolve(0)));
    ASSERT_TRUE(files->AddVirtualFile("fixture/Surface.slangh", "#error authored header changed after scheduling"));
    compiler->Release();
    const auto result = Await(0);
    if (const auto *error = std::get_if<RendererError>(&result))
        ADD_FAILURE() << error->message;
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(result));
    EXPECT_EQ(compiler->calls.load(), 2u);
}

TEST_F(AsyncSceneMaterialSource, PendingRequestsShareProgramsAcrossMaterials)
{
    EXPECT_TRUE(std::holds_alternative<std::monostate>(Resolve(0)));
    ASSERT_TRUE(compiler->WaitForEntry());
    EXPECT_TRUE(std::holds_alternative<std::monostate>(Resolve(0)));
    EXPECT_TRUE(std::holds_alternative<std::monostate>(Resolve(1)));
    compiler->Release();
    const auto first = Await(0), second = Await(1);
    if (const auto *failure = std::get_if<RendererError>(&first))
        ADD_FAILURE() << failure->message;
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(first));
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(second));
    EXPECT_EQ(compiler->calls.load(), 2u); // One VS and one FS for the shared program.
}

TEST_F(AsyncSceneMaterialSource, FailedCompilationIsStableAcrossFramePolls)
{
    EXPECT_TRUE(std::holds_alternative<std::monostate>(Resolve(0)));
    ASSERT_TRUE(compiler->WaitForEntry());
    compiler->Release(true);
    const auto  result  = Await(0);
    const auto *failure = std::get_if<RendererError>(&result);
    ASSERT_NE(failure, nullptr);
    EXPECT_NE(failure->message.find("Gated shader compilation failed"), std::string::npos);
    const auto again = Resolve(0);
    ASSERT_TRUE(std::holds_alternative<RendererError>(again));
    EXPECT_EQ(std::get<RendererError>(again).message, failure->message);
    EXPECT_EQ(compiler->calls.load(), 1u);
}

TEST_F(AsyncSceneMaterialSource, SourceDestructionDrainsActiveCompilation)
{
    EXPECT_TRUE(std::holds_alternative<std::monostate>(Resolve(0)));
    ASSERT_TRUE(compiler->WaitForEntry());
    std::promise<void> closing;
    auto               close = std::async(std::launch::async, [owned = std::move(source), &closing]() mutable {
        closing.set_value();
        owned.reset();
    });
    closing.get_future().wait();
    EXPECT_EQ(close.wait_for(25ms), std::future_status::timeout);
    compiler->Release();
    EXPECT_EQ(close.wait_for(5s), std::future_status::ready);
}

TEST(SceneMaterialSource, InactiveDeclarationsPreserveTypedValues)
{
    InactiveMaterialCompiler compiler;
    struct Registration {
        IShaderCompiler *previous;
        ~Registration()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } registration{ShaderCompilerFactory::Get().GetCompiler()};
    ShaderCompilerFactory::Get().Register(&compiler);
    const auto resolve = [](MaterialPropertyData property, const std::string &target) {
        auto                  material = std::make_shared<LoadedMaterialAsset>();
        MaterialTechniqueData technique;
        technique.tag               = "opaque";
        technique.program           = {{"fixture/Inactive.slang", "VSMain"}, {"fixture/Inactive.slang", "FSMain"}};
        technique.aliases           = {{property.name, target}};
        material->Data().techniques = {technique};
        material->Data().properties = {std::move(property)};
        auto files                  = std::make_shared<ShaderFileSystem>();
        files->AddVirtualFile("fixture/Inactive.slang", "fixture");
        files->AddVirtualFile("aurora/config/pipeline_variants.json", R"({"reservedBits":16,"variants":[]})");
        files->AddVirtualFile("fixture/Inactive.slang.json", R"({"entries":["VSMain","FSMain"],"variants":[]})");
        auto source = CreateTestSceneAssetSource(files, [material](const Uuid &id) -> AssetPtr {
            EXPECT_EQ(id, material->GetUuid()) << "Inactive textures must not invoke the asset loader";
            return id == material->GetUuid() ? material : nullptr;
        });
        return source->ResolveMesh(ScenePrimitiveId(ScenePrimitive::CUBE), material->GetUuid(), RendererInfo{.backend = API::VULKAN});
    };
    EXPECT_FALSE(std::holds_alternative<RendererError>(resolve({"value", MaterialPropertyType::FLOAT4, Vector4{1}}, "inactiveValues.tint")));
    EXPECT_FALSE(std::holds_alternative<RendererError>(resolve({"image", MaterialPropertyType::TEXTURE2D, Uuid::Create()}, "inactiveImage")));
    EXPECT_FALSE(std::holds_alternative<RendererError>(resolve({"filter", MaterialPropertyType::SAMPLER, Sampler::Descriptor{}}, "inactiveSampler")));
    EXPECT_TRUE(std::holds_alternative<RendererError>(resolve({"value", MaterialPropertyType::FLOAT4, Vector4{1}}, "inactiveSampler")));
    EXPECT_TRUE(std::holds_alternative<RendererError>(resolve({"value", MaterialPropertyType::INT, int32_t{1}}, "inactiveValues.tint")));
    EXPECT_TRUE(
        std::holds_alternative<RendererError>(resolve({"filter", MaterialPropertyType::SAMPLER, Sampler::Descriptor{}}, "inactiveValues.tint")));
    EXPECT_TRUE(std::holds_alternative<RendererError>(resolve({"image", MaterialPropertyType::TEXTURE2D, Uuid::Create()}, "inactiveSampler")));
}

TEST(SceneMaterialSource, DefinitionGeneratesKeysAndMigratesExactAliasesTransactionally)
{
    InactiveMaterialCompiler compiler;
    struct Registration {
        IShaderCompiler *previous;
        ~Registration()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } registration{ShaderCompilerFactory::Get().GetCompiler()};
    ShaderCompilerFactory::Get().Register(&compiler);
    ShaderFileSystem files;
    files.AddVirtualFile("fixture/Definition.slang", "fixture");
    files.AddVirtualFile("fixture/Definition.slang.json", R"({"entries":["VSMain","FSMain"],"variants":[]})");
    MaterialAssetData     source;
    MaterialTechniqueData technique;
    technique.tag     = "opaque";
    technique.program = {{"fixture/Definition.slang", "VSMain"}, {"fixture/Definition.slang", "FSMain"}};
    technique.aliases = {{"color", "inactiveValues.tint"}};
    source.techniques = {technique};
    source.properties = {{"color", MaterialPropertyType::FLOAT4, Vector4{1}}};
    MaterialDefinitionData definition;
    std::string            error;
    ASSERT_TRUE(ResolveMaterialDefinition(source, files, API::VULKAN, nullptr, definition, error)) << error;
    EXPECT_EQ(definition.schema.keys.size(), 3u);
    EXPECT_TRUE(definition.canonical.techniques[0].aliases.empty());
    ASSERT_EQ(definition.canonical.properties.size(), 1u);
    EXPECT_EQ(definition.canonical.properties[0].name, "inactiveValues.tint");
    source.techniques[0].aliases[0].target = "unrelated.tint";
    EXPECT_FALSE(ResolveMaterialDefinition(source, files, API::VULKAN, nullptr, definition, error));
    EXPECT_EQ(definition.canonical.properties[0].name, "inactiveValues.tint");
}

TEST(SceneImageConversion, RefreshRetiresWatchesInsteadOfExhaustingLifetimeBudget)
{
    size_t loads  = 0;
    auto   source = CreateTestSceneAssetSource(
        {},
        [&](const Uuid &id) -> AssetPtr {
            ++loads;
            auto image = std::make_shared<Asset<Texture>>();
            image->SetUuid(id);
            image->SetType(Name(AssetTraits<Texture>::ASSET_TYPE.data()));
            return image;
        },
        {}, {}, SceneMaterialCompilation::Synchronous);
    for (uint32_t i = 0; i < 1030; ++i) {
        const auto id = Uuid::CreateWithSeed(50000 + i);
        EXPECT_TRUE(std::holds_alternative<std::monostate>(source->ResolveImage(id, RendererInfo{.backend = API::VULKAN})));
        source->Invalidate(id);
    }
    EXPECT_EQ(loads, 1030u);
}

TEST(SceneImageConversion, TargetedInvalidationOnlyReloadsChangedUuidAndPreservesSiblings)
{
    auto texA = std::make_shared<LoadedTextureAsset>();
    auto texB = std::make_shared<LoadedTextureAsset>();
    texA->Data().rawData = {10, 20, 30, 255};
    texB->Data().rawData = {40, 50, 60, 255};
    auto host   = RenderResourceHost::Create();
    auto source = CreateTestSceneAssetSource(
        {},
        [&](const Uuid &id) -> AssetPtr {
            if (id == texA->GetUuid())
                return texA;
            if (id == texB->GetUuid())
                return texB;
            return {};
        },
        {}, {}, SceneMaterialCompilation::Synchronous, host);

    const auto resA = source->ResolveImage(texA->GetUuid(), RendererInfo{.backend = API::VULKAN}, SceneImageUsage::MATERIAL);
    const auto resB = source->ResolveImage(texB->GetUuid(), RendererInfo{.backend = API::VULKAN}, SceneImageUsage::MATERIAL);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneImageResources>>(resA));
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneImageResources>>(resB));
    const auto handleA = std::get<std::shared_ptr<const SceneImageResources>>(resA)->texture.GetHandle();
    const auto handleB = std::get<std::shared_ptr<const SceneImageResources>>(resB)->texture.GetHandle();
    const auto revA0   = source->GetTrackedRevision(texA->GetUuid());
    const auto revB0   = source->GetTrackedRevision(texB->GetUuid());
    EXPECT_EQ(source->GetCachedTextureCount(), 2u);
    (void)host->DrainPendingOps();

    texA->Data().rawData[0] = 200;
    texA->BumpRevision();
    source->Invalidate(texA->GetUuid());
    source->Refresh();

    EXPECT_GT(source->GetTrackedRevision(texA->GetUuid()), revA0);
    EXPECT_EQ(source->GetTrackedRevision(texB->GetUuid()), revB0);
    const auto resA2 = source->ResolveImage(texA->GetUuid(), RendererInfo{.backend = API::VULKAN}, SceneImageUsage::MATERIAL);
    const auto resB2 = source->ResolveImage(texB->GetUuid(), RendererInfo{.backend = API::VULKAN}, SceneImageUsage::MATERIAL);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneImageResources>>(resA2));
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneImageResources>>(resB2));
    EXPECT_EQ(std::get<std::shared_ptr<const SceneImageResources>>(resA2)->texture.GetHandle(), handleA);
    EXPECT_EQ(std::get<std::shared_ptr<const SceneImageResources>>(resB2)->texture.GetHandle(), handleB);
    const auto ops = host->DrainPendingOps();
    bool       reloadedA = false;
    bool       reloadedB = false;
    for (const auto &op : ops) {
        if (op.kind == ResourceOpKind::HOT_RELOAD_TEXTURE && op.texture == handleA)
            reloadedA = true;
        if (op.kind == ResourceOpKind::HOT_RELOAD_TEXTURE && op.texture == handleB)
            reloadedB = true;
    }
    EXPECT_TRUE(reloadedA);
    EXPECT_FALSE(reloadedB);
}

TEST(SceneMaterialSource, MeshWithoutCookedMaterialFailsWithoutAnyImplicitGlobalLookup)
{
    auto mesh = std::make_shared<LoadedSceneTestAsset<Mesh>>();
    mesh->SetUuid(Uuid::Create());
    mesh->Data() = ScenePrimitiveMesh(ScenePrimitive::CUBE);
    mesh->Data().materials.clear();
    uint32_t   loads  = 0;
    auto       source = std::make_shared<AssetResourceFeeder>(RenderResourceHost::Create(), ShaderResources{}, [mesh, &loads](const Uuid &id) -> AssetPtr {
        ++loads;
        EXPECT_EQ(id, mesh->GetUuid());
        return id == mesh->GetUuid() ? mesh : AssetPtr{};
    });
    const auto result = source->ResolveMesh(mesh->GetUuid(), {}, RendererInfo{.backend = API::VULKAN});
    ASSERT_TRUE(std::holds_alternative<RendererError>(result));
    EXPECT_NE(std::get<RendererError>(result).message.find("recook"), std::string::npos);
    EXPECT_EQ(loads, 1u);
}

TEST(SceneMaterialSource, IndependentMaterialReportsPendingMissingAndMismatchedIdentity)
{
    const Uuid         requested = Uuid::Create();
    VertexSemanticMask mask;
    mask.Set(VertexSemantic::POSITION);
    auto pending = std::make_shared<Asset<Material>>();
    pending->SetUuid(requested);
    pending->SetType(Name(AssetTraits<Material>::ASSET_TYPE.data()));
    auto source = std::make_shared<AssetResourceFeeder>(RenderResourceHost::Create(), ShaderResources{}, [pending](const Uuid &) -> AssetPtr { return pending; });
    EXPECT_TRUE(std::holds_alternative<std::monostate>(source->ResolveMaterial(requested, RendererInfo{.backend = API::VULKAN}, mask)));
    source = std::make_shared<AssetResourceFeeder>(RenderResourceHost::Create(), ShaderResources{}, [](const Uuid &) -> AssetPtr { return {}; });
    EXPECT_TRUE(std::holds_alternative<RendererError>(source->ResolveMaterial(requested, RendererInfo{.backend = API::VULKAN}, mask)));
    auto wrong        = std::make_shared<LoadedMaterialAsset>();
    source            = std::make_shared<AssetResourceFeeder>(RenderResourceHost::Create(), ShaderResources{}, [wrong](const Uuid &) -> AssetPtr { return wrong; });
    const auto result = source->ResolveMaterial(requested, RendererInfo{.backend = API::VULKAN}, mask);
    ASSERT_TRUE(std::holds_alternative<RendererError>(result));
    EXPECT_NE(std::get<RendererError>(result).message.find("identity"), std::string::npos);
}

TEST_F(AsyncSceneMaterialSource, MeshesShareMaterialPayloadAndCacheChargesOnlyNewGeometry)
{
    compiler->Release();
    const auto firstResult = Await(0);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(firstResult));
    const auto first        = std::get<std::shared_ptr<const SceneMeshResources>>(firstResult);
    auto       secondResult = source->ResolveMesh(ScenePrimitiveId(ScenePrimitive::PLANE), materials[0]->GetUuid(), RendererInfo{.backend = API::VULKAN});
    const auto deadline     = std::chrono::steady_clock::now() + 5s;
    while (std::holds_alternative<std::monostate>(secondResult) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
        secondResult = source->ResolveMesh(ScenePrimitiveId(ScenePrimitive::PLANE), materials[0]->GetUuid(), RendererInfo{.backend = API::VULKAN});
    }
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(secondResult));
    const auto second = std::get<std::shared_ptr<const SceneMeshResources>>(secondResult);
    ASSERT_EQ(first->meshes.size(), 1u);
    ASSERT_EQ(second->meshes.size(), 1u);
    ASSERT_EQ(first->materials.size(), 1u);
    ASSERT_EQ(second->materials.size(), 1u);
    EXPECT_EQ(first->materials.front(), second->materials.front());
    EXPECT_NE(first->meshes.front(), second->meshes.front());
    EXPECT_EQ(source->GetCachedMeshCount(), 2u);
    const auto variant = Await(1);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(variant));
    EXPECT_EQ(first->meshes.front(), std::get<std::shared_ptr<const SceneMeshResources>>(variant)->meshes.front());
    const auto prevMatRev = source->GetTrackedRevision(materials[0]->GetUuid());
    const auto prevMeshRev = source->GetTrackedRevision(ScenePrimitiveId(ScenePrimitive::CUBE));
    materials[0]->BumpRevision();
    source->Invalidate(materials[0]->GetUuid());
    const auto refreshedResult = Await(0);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(refreshedResult));
    const auto refreshed = std::get<std::shared_ptr<const SceneMeshResources>>(refreshedResult);
    EXPECT_EQ(refreshed->meshes.front(), first->meshes.front());
    EXPECT_EQ(refreshed->materials.front(), first->materials.front());
    EXPECT_GT(source->GetTrackedRevision(materials[0]->GetUuid()), prevMatRev);
    EXPECT_EQ(source->GetTrackedRevision(ScenePrimitiveId(ScenePrimitive::CUBE)), prevMeshRev);
}

TEST_F(AsyncSceneMaterialSource, MaterialChurnRetiresCachesWithoutRepublishingGeometryOrChangingRetainedFrames)
{
    materials[0]->Data().properties = {{"inactiveValues.tint", MaterialPropertyType::FLOAT4, Vector4{0.25F}}};
    compiler->Release();
    const auto initial = Await(0);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(initial));
    const auto first = std::get<std::shared_ptr<const SceneMeshResources>>(initial);
    ASSERT_EQ(first->meshes.size(), 1U);
    ASSERT_EQ(first->materials.size(), 1U);
    const auto firstMaterial = materials[0]->GetUuid();
    const auto compiled      = compiler->calls.load();
    WorldPtr   world         = World::CreateWorld();
    auto      *component     = world->CreateActor()->AddComponent<StaticMeshComponent>();
    component->SetMeshUuid(ScenePrimitiveId(ScenePrimitive::CUBE));
    component->SetMaterialUuid(firstMaterial);
    RenderSceneBridge bridge{RendererInfo{.backend = API::VULKAN}, source};
    bridge.SetWorld(world.Get());
    FramePacket originalFrame;
    originalFrame.sequence = 1;
    ASSERT_FALSE(bridge.Append(originalFrame, {0, 1}));
    ASSERT_FALSE(originalFrame.commands.empty());
    for (uint32_t i = 0; i < 64; ++i) {
        SCOPED_TRACE(i);
        auto next                             = std::make_shared<LoadedMaterialAsset>();
        next->Data()                          = materials[0]->Data();
        next->Data().properties.front().value = Vector4{static_cast<float>(i + 1) / 65.0F};
        materials[0]                          = std::move(next);
        const auto result                     = Await(0);
        if (const auto *error = std::get_if<RendererError>(&result))
            ADD_FAILURE() << error->message;
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(result));
        const auto current = std::get<std::shared_ptr<const SceneMeshResources>>(result);
        EXPECT_EQ(current->meshes.front(), first->meshes.front());
        EXPECT_EQ(current->parts.front().material.resource.product, materials[0]->GetUuid());
        component->SetMaterialUuid(materials[0]->GetUuid());
        FramePacket frame;
        frame.sequence = i + 2;
        ASSERT_FALSE(bridge.Append(frame, {0, 1}));
    }
    EXPECT_EQ(compiler->calls.load(), compiled);
    const auto revision = source->Revision();
    AssetEvent::BroadCast(materials[0]->GetUuid(), &IAssetEvent::OnAssetReload);
    EXPECT_GT(source->Revision(), revision);
    const auto refreshed = Await(0);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(refreshed));
    const auto refreshedMesh = std::get<std::shared_ptr<const SceneMeshResources>>(refreshed);
    EXPECT_NE(refreshedMesh, first);
    EXPECT_EQ(refreshedMesh->meshes.front(), first->meshes.front());
}

TEST_F(AsyncSceneMaterialSource, MeshChurnRetiresPayloadsBoundsAndWatchesWhileOldFramesRemainValid)
{
    auto       current  = std::make_shared<std::shared_ptr<LoadedSceneTestAsset<Mesh>>>();
    const auto makeMesh = [&] {
        auto mesh = std::make_shared<LoadedSceneTestAsset<Mesh>>();
        mesh->SetUuid(Uuid::Create());
        mesh->Data()           = ScenePrimitiveMesh(ScenePrimitive::CUBE);
        mesh->Data().materials = {materials[0]->GetUuid()};
        *current               = std::move(mesh);
    };
    makeMesh();
    source = CreateTestSceneAssetSource(
        files,
        [this, current](const Uuid &id) -> AssetPtr {
            if (id == (*current)->GetUuid())
                return *current;
            if (id == materials[0]->GetUuid())
                return materials[0];
            return {};
        },
        {}, {}, SceneMaterialCompilation::Asynchronous);
    compiler->Release();
    const auto awaitMesh = [&] {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        auto       result   = source->ResolveMesh((*current)->GetUuid(), {}, RendererInfo{.backend = API::VULKAN});
        while (std::holds_alternative<std::monostate>(result) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
            result = source->ResolveMesh((*current)->GetUuid(), {}, RendererInfo{.backend = API::VULKAN});
        }
        return result;
    };
    const auto firstResult = awaitMesh();
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(firstResult));
    const auto first    = std::get<std::shared_ptr<const SceneMeshResources>>(firstResult);
    const auto firstId  = (*current)->GetUuid();
    const auto compiled = compiler->calls.load();
    WorldPtr   world    = World::CreateWorld();
    auto      *component = world->CreateActor()->AddComponent<StaticMeshComponent>();
    component->SetMeshUuid(firstId);
    RenderSceneBridge bridge{RendererInfo{.backend = API::VULKAN}, source};
    bridge.SetWorld(world.Get());
    FramePacket originalFrame;
    originalFrame.sequence = 1;
    ASSERT_FALSE(bridge.Append(originalFrame, {0, 1}));
    for (uint32_t i = 0; i < 64; ++i) {
        SCOPED_TRACE(i);
        makeMesh();
        const auto result = awaitMesh();
        if (const auto *error = std::get_if<RendererError>(&result))
            ADD_FAILURE() << error->message;
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(result));
        const auto ready    = std::get<std::shared_ptr<const SceneMeshResources>>(result);
        const auto repeated = awaitMesh();
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(repeated));
        EXPECT_EQ(ready, std::get<std::shared_ptr<const SceneMeshResources>>(repeated));
        EXPECT_EQ(ready->parts.front().mesh.resource.product, (*current)->GetUuid());
        EXPECT_TRUE(ready->meshes.front().IsValid());
        component->SetMeshUuid((*current)->GetUuid());
        FramePacket frame;
        frame.sequence = i + 2;
        ASSERT_FALSE(bridge.Append(frame, {0, 1}));
    }
    EXPECT_EQ(compiler->calls.load(), compiled);
    const auto revision = source->Revision();
    AssetEvent::BroadCast((*current)->GetUuid(), &IAssetEvent::OnAssetReload);
    EXPECT_GT(source->Revision(), revision);
}

TEST(SceneMaterialSource, FailedMaterialResolutionsDoNotExhaustUnreferencedMeshPayloadCapacity)
{
    std::shared_ptr<LoadedSceneTestAsset<Mesh>> current;
    const auto                                  source = std::make_shared<AssetResourceFeeder>(
        RenderResourceHost::Create(), ShaderResources{}, [&](const Uuid &id) -> AssetPtr { return current && id == current->GetUuid() ? current : AssetPtr{}; });
    for (uint32_t i = 0; i < 260; ++i) {
        SCOPED_TRACE(i);
        current = std::make_shared<LoadedSceneTestAsset<Mesh>>();
        current->SetUuid(Uuid::Create());
        current->Data() = ScenePrimitiveMesh(ScenePrimitive::CUBE);
        current->Data().materials.clear();
        const auto result = source->ResolveMesh(current->GetUuid(), {}, RendererInfo{.backend = API::VULKAN});
        ASSERT_TRUE(std::holds_alternative<RendererError>(result));
        EXPECT_NE(std::get<RendererError>(result).code, RendererErrorCode::OUT_OF_MEMORY);
        EXPECT_NE(std::get<RendererError>(result).message.find("recook"), std::string::npos);
    }
}

TEST_F(AsyncSceneMaterialSource, CacheEvictionPreservesReloadWatchForRetainedMaterialInstanceParent)
{
    materials[1]->Data().properties = {{"inactiveValues.tint", MaterialPropertyType::FLOAT4, Vector4{0.25F}}};
    auto instance                   = std::make_shared<LoadedSceneTestAsset<MaterialInstance>>();
    instance->SetUuid(Uuid::Create());
    instance->Data().material = materials[1]->GetUuid();
    source                    = CreateTestSceneAssetSource(
        files,
        [this, instance](const Uuid &id) -> AssetPtr {
            if (id == instance->GetUuid())
                return instance;
            for (const auto &material : materials)
                if (id == material->GetUuid())
                    return material;
            return {};
        },
        {}, {}, SceneMaterialCompilation::Asynchronous);
    compiler->Release();
    const auto resolveInstance = [&] {
        VertexSemanticMask mask;
        mask.Set(VertexSemantic::POSITION);
        auto       result   = source->ResolveMaterial(instance->GetUuid(), RendererInfo{.backend = API::VULKAN}, mask);
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::holds_alternative<std::monostate>(result) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
            result = source->ResolveMaterial(instance->GetUuid(), RendererInfo{.backend = API::VULKAN}, mask);
        }
        return result;
    };
    const auto initial = resolveInstance();
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(initial));
    const auto first = std::get<std::shared_ptr<const SceneMaterialResources>>(initial);
    ASSERT_TRUE(first->materialData);
    const auto bytes = first->materialData->techniques.front().parameters.values.front().value.bytes;
    for (uint32_t i = 0; i < 64; ++i) {
        SCOPED_TRACE(i);
        auto next    = std::make_shared<LoadedMaterialAsset>();
        next->Data() = materials[0]->Data();
        materials[0] = std::move(next);
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(Await(0)));
        const auto retained = resolveInstance();
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(retained));
        EXPECT_EQ(std::get<std::shared_ptr<const SceneMaterialResources>>(retained), first);
    }
    materials[1]->Data().properties.front().value = Vector4{0.75F};
    const auto revision                           = source->Revision();
    AssetEvent::BroadCast(materials[1]->GetUuid(), &IAssetEvent::OnAssetReload);
    EXPECT_GT(source->Revision(), revision);
    const auto refreshed = resolveInstance();
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(refreshed));
    const auto current = std::get<std::shared_ptr<const SceneMaterialResources>>(refreshed);
    EXPECT_NE(current, first);
    EXPECT_EQ(current->instanceProxy, first->instanceProxy);
    ASSERT_TRUE(current->materialData);
    EXPECT_NE(current->materialData->techniques.front().parameters.values.front().value.bytes, bytes);
    EXPECT_EQ(first->materialData->techniques.front().parameters.values.front().value.bytes, bytes);
}

TEST_F(AsyncSceneMaterialSource, MeshPayloadCacheRebuildsWhenSectionCountChangesBeforeRefresh)
{
    auto mesh = std::make_shared<LoadedSceneTestAsset<Mesh>>();
    mesh->SetUuid(Uuid::Create());
    mesh->Data()           = ScenePrimitiveMesh(ScenePrimitive::CUBE);
    mesh->Data().subMeshes = {{0, 36, 0}};
    mesh->Data().materials = {materials[0]->GetUuid()};

    auto host = RenderResourceHost::Create();
    source    = CreateTestSceneAssetSource(
        files,
        [this, mesh](const Uuid &id) -> AssetPtr {
            if (id == mesh->GetUuid()) {
                return mesh;
            }
            if (id == materials[0]->GetUuid()) {
                return materials[0];
            }
            return {};
        },
        {}, {}, SceneMaterialCompilation::Asynchronous, host);

    const auto first = source->ResolveMesh(mesh->GetUuid(), {}, RendererInfo{.backend = API::VULKAN});
    EXPECT_TRUE(std::holds_alternative<std::monostate>(first));

    mesh->Data().subMeshes = {{0, 18, 0}, {18, 18, 1}};
    mesh->Data().materials = {materials[0]->GetUuid(), materials[0]->GetUuid()};
    compiler->Release();

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    auto       second   = source->ResolveMesh(mesh->GetUuid(), {}, RendererInfo{.backend = API::VULKAN});
    while (std::holds_alternative<std::monostate>(second) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
        second = source->ResolveMesh(mesh->GetUuid(), {}, RendererInfo{.backend = API::VULKAN});
    }
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(second));
    const auto &ready = std::get<std::shared_ptr<const SceneMeshResources>>(second);
    ASSERT_TRUE(ready);
    ASSERT_EQ(ready->parts.size(), 2u);
    EXPECT_EQ(ready->lod0SubMeshCount, 2u);
    const auto ops = host->DrainPendingOps();
    const ResourceOp *latestMeshOp = nullptr;
    for (const auto &op : ops) {
        if ((op.kind == ResourceOpKind::CREATE_MESH || op.kind == ResourceOpKind::HOT_RELOAD_MESH) && op.meshData) {
            latestMeshOp = &op;
        }
    }
    ASSERT_NE(latestMeshOp, nullptr);
    ASSERT_EQ(latestMeshOp->meshData->lods.size(), 1u);
    EXPECT_EQ(latestMeshOp->meshData->lods[0].subMeshes.size(), 2u);
}

TEST(SceneMaterialSource, MeshWithMissingDefaultMaterialProductStillResolvesWithOverrideMaterial)
{
    InactiveMaterialCompiler compiler;
    struct Registration {
        IShaderCompiler *previous;
        ~Registration()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } registration{ShaderCompilerFactory::Get().GetCompiler()};
    ShaderCompilerFactory::Get().Register(&compiler);

    struct TempBundleGuard {
        std::filesystem::path root;
        ~TempBundleGuard()
        {
            AssetExecutor::Get()->WaitForAll();
            EXPECT_TRUE(AssetManager::Get()->ResetRuntimeState());
            if (!root.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(root, ec);
            }
        }
    } guard;

    std::error_code ec;
    guard.root = std::filesystem::temp_directory_path(ec) / ("sky-scene-override-mat-" + Uuid::Create().ToString());
    ASSERT_FALSE(ec);
    NativeFileSystemPtr fs      = new NativeFileSystem(FilePath(guard.root));
    auto               *manager = AssetManager::Get();
    ASSERT_TRUE(manager->ResetRuntimeState());
    manager->AddAssetProductBundle(new AssetProductBundle(fs, "scene-override-test"));

    const Uuid meshId              = Uuid::Create();
    const Uuid missingDefaultMatId = Uuid::Create();
    const Uuid overrideMatId       = Uuid::Create();

    {
        auto meshAsset = std::static_pointer_cast<Asset<Mesh>>(
            manager->CreateBuildAsset(meshId, Name(AssetTraits<Mesh>::ASSET_TYPE.data())));
        ASSERT_NE(meshAsset, nullptr);
        auto cube         = ScenePrimitiveMesh(ScenePrimitive::CUBE);
        cube.materials    = {missingDefaultMatId};
        cube.vertexOffset = 0;
        cube.indexOffset  = cube.vertexData.size();
        meshAsset->Data() = cube;
        meshAsset->AddBulk(cube.vertexData.data(), cube.vertexData.size());
        meshAsset->AddBulk(cube.indexData.data(), cube.indexData.size());
        meshAsset->AddDependencies(missingDefaultMatId);
        ASSERT_TRUE(manager->SaveAsset(meshAsset, "scene-override-test"));
    }
    {
        auto matAsset = std::static_pointer_cast<Asset<Material>>(
            manager->CreateBuildAsset(overrideMatId, Name(AssetTraits<Material>::ASSET_TYPE.data())));
        ASSERT_NE(matAsset, nullptr);
        MaterialTechniqueData technique;
        technique.tag               = "opaque";
        technique.program           = {{"fixture/Override.slang", "VSMain"}, {"fixture/Override.slang", "FSMain"}};
        matAsset->Data().techniques = {technique};
        ASSERT_TRUE(manager->SaveAsset(matAsset, "scene-override-test"));
    }

    auto files = std::make_shared<ShaderFileSystem>();
    files->AddVirtualFile("fixture/Override.slang", "fixture");
    files->AddVirtualFile("aurora/config/pipeline_variants.json", R"({"reservedBits":16,"variants":[]})");
    files->AddVirtualFile("fixture/Override.slang.json", R"({"entries":["VSMain","FSMain"],"variants":[]})");

    auto source = CreateTestSceneAssetSource(files, [](const Uuid &id) -> AssetPtr {
        return AssetManager::Get()->LoadAsset(id, AssetLoadPolicy::ProductsOnly);
    });

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    auto       result   = source->ResolveMesh(meshId, overrideMatId, RendererInfo{.backend = API::VULKAN});
    while (std::holds_alternative<std::monostate>(result) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
        result = source->ResolveMesh(meshId, overrideMatId, RendererInfo{.backend = API::VULKAN});
    }
    if (const auto *error = std::get_if<RendererError>(&result))
        ADD_FAILURE() << error->message;
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(result));
    EXPECT_EQ(manager->FindAsset(missingDefaultMatId), nullptr);
}

TEST(SceneMaterialSource, MaterialWithMissingInactiveTextureDependencyStillResolves)
{
    InactiveMaterialCompiler compiler(false);
    struct Registration {
        IShaderCompiler *previous;
        ~Registration()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } registration{ShaderCompilerFactory::Get().GetCompiler()};
    ShaderCompilerFactory::Get().Register(&compiler);

    struct TempBundleGuard {
        std::filesystem::path root;
        ~TempBundleGuard()
        {
            AssetExecutor::Get()->WaitForAll();
            EXPECT_TRUE(AssetManager::Get()->ResetRuntimeState());
            if (!root.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(root, ec);
            }
        }
    } guard;

    std::error_code ec;
    guard.root = std::filesystem::temp_directory_path(ec) / ("sky-scene-inactive-tex-" + Uuid::Create().ToString());
    ASSERT_FALSE(ec);
    NativeFileSystemPtr fs      = new NativeFileSystem(FilePath(guard.root));
    auto               *manager = AssetManager::Get();
    ASSERT_TRUE(manager->ResetRuntimeState());
    manager->AddAssetProductBundle(new AssetProductBundle(fs, "scene-inactive-test"));

    const Uuid matId        = Uuid::Create();
    const Uuid missingTexId = Uuid::Create();
    {
        auto matAsset = std::static_pointer_cast<Asset<Material>>(
            manager->CreateBuildAsset(matId, Name(AssetTraits<Material>::ASSET_TYPE.data())));
        ASSERT_NE(matAsset, nullptr);
        MaterialTechniqueData technique;
        technique.tag               = "opaque";
        technique.program           = {{"fixture/InactiveTex.slang", "VSMain"}, {"fixture/InactiveTex.slang", "FSMain"}};
        technique.aliases           = {{"image", "inactiveImage"}};
        matAsset->Data().techniques = {technique};
        matAsset->Data().properties = {{"image", MaterialPropertyType::TEXTURE2D, missingTexId}};
        matAsset->AddDependencies(missingTexId);
        ASSERT_TRUE(manager->SaveAsset(matAsset, "scene-inactive-test"));
    }

    auto files = std::make_shared<ShaderFileSystem>();
    files->AddVirtualFile("fixture/InactiveTex.slang", "fixture");
    files->AddVirtualFile("aurora/config/pipeline_variants.json", R"({"reservedBits":16,"variants":[]})");
    files->AddVirtualFile("fixture/InactiveTex.slang.json", R"({"entries":["VSMain","FSMain"],"variants":[]})");

    auto source = CreateTestSceneAssetSource(files, [](const Uuid &id) -> AssetPtr {
        return AssetManager::Get()->LoadAsset(id, AssetLoadPolicy::ProductsOnly);
    });

    VertexSemanticMask mask;
    mask.Set(VertexSemantic::POSITION);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    auto       result   = source->ResolveMaterial(matId, RendererInfo{.backend = API::VULKAN}, mask);
    while (std::holds_alternative<std::monostate>(result) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
        result = source->ResolveMaterial(matId, RendererInfo{.backend = API::VULKAN}, mask);
    }
    if (const auto *error = std::get_if<RendererError>(&result))
        ADD_FAILURE() << error->message;
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(result));
    EXPECT_EQ(manager->FindAsset(missingTexId), nullptr);
}

TEST(SceneMaterialSource, ResolveMeshEmitsMultiLodIndexBuffersAndDistances)
{
    InactiveMaterialCompiler compiler(false);
    struct Registration {
        IShaderCompiler *previous;
        ~Registration()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } registration{ShaderCompilerFactory::Get().GetCompiler()};
    ShaderCompilerFactory::Get().Register(&compiler);

    auto material = std::make_shared<LoadedMaterialAsset>();
    MaterialTechniqueData technique;
    technique.tag               = "opaque";
    technique.program           = {{"fixture/Reload.slang", "VSMain"}, {"fixture/Reload.slang", "FSMain"}};
    material->Data().techniques = {technique};

    auto mesh = std::make_shared<LoadedSceneTestAsset<Mesh>>();
    mesh->SetUuid(Uuid::Create());
    mesh->Data()           = ScenePrimitiveMesh(ScenePrimitive::CUBE);
    mesh->Data().materials = {material->GetUuid()};

    // Add 2 extra LODs referencing the first 6 and 3 indices of the cube.
    const uint32_t stride = mesh->Data().indexType == uint32_t(IndexType::U32) ? 4u : 2u;
    MeshLodData    lod1;
    lod1.distance   = 25.f;
    lod1.indexCount = 6;
    lod1.indexSize  = 6 * stride;
    lod1.subMeshes  = {{0, 6, 0}};
    MeshLodData lod2;
    lod2.distance   = 75.f;
    lod2.indexCount = 3;
    lod2.indexSize  = 3 * stride;
    lod2.subMeshes  = {{0, 3, 0}};
    mesh->Data().extraLods = {lod1, lod2};
    mesh->Data().extraLodIndexData.emplace_back(mesh->Data().indexData.begin(), mesh->Data().indexData.begin() + lod1.indexSize);
    mesh->Data().extraLodIndexData.emplace_back(mesh->Data().indexData.begin(), mesh->Data().indexData.begin() + lod2.indexSize);

    auto files = std::make_shared<ShaderFileSystem>();
    files->AddVirtualFile("fixture/Reload.slang", "fixture");
    files->AddVirtualFile("aurora/config/pipeline_variants.json", R"({"reservedBits":16,"variants":[]})");
    files->AddVirtualFile("fixture/Reload.slang.json", R"({"entries":["VSMain","FSMain"],"variants":[]})");

    auto host = RenderResourceHost::Create();
    ShaderResources shaders;
    shaders.mode    = ShaderResourceMode::DEVELOPMENT;
    shaders.sources = files;
    auto source     = std::make_shared<AssetResourceFeeder>(host, std::move(shaders), [&](const Uuid &id) -> AssetPtr {
        if (id == mesh->GetUuid())
            return mesh;
        if (id == material->GetUuid())
            return material;
        return {};
    });

    const auto resolved = source->ResolveMesh(mesh->GetUuid(), {}, RendererInfo{.backend = API::VULKAN});
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(resolved));
    const auto &res = *std::get<std::shared_ptr<const SceneMeshResources>>(resolved);
    ASSERT_FALSE(res.parts.empty());
    ASSERT_FALSE(res.meshes.empty());
    const auto ops    = host->DrainPendingOps();
    const auto meshOp = std::ranges::find_if(ops, [&](const ResourceOp &op) {
        return op.kind == ResourceOpKind::CREATE_MESH && op.mesh == res.meshes.front().GetHandle() && op.meshData;
    });
    ASSERT_NE(meshOp, ops.end());
    const auto &geom = *meshOp->meshData;
    ASSERT_EQ(geom.lods.size(), 3u);
    EXPECT_EQ(geom.lods[0].indexCount, mesh->Data().indexCount);
    EXPECT_EQ(geom.lods[1].indexCount, 6u);
    EXPECT_EQ(geom.lods[2].indexCount, 3u);
    EXPECT_EQ(geom.lods[1].indexOffset % 4u, 0u);
    EXPECT_EQ(geom.lods[2].indexOffset % 4u, 0u);
    EXPECT_GT(geom.lods[1].indexOffset, geom.lods[0].indexOffset);
    EXPECT_GT(geom.lods[2].indexOffset, geom.lods[1].indexOffset);
    ASSERT_EQ(meshOp->meshLodDistances.size(), 2u);
    EXPECT_FLOAT_EQ(meshOp->meshLodDistances[0], 25.f);
    EXPECT_FLOAT_EQ(meshOp->meshLodDistances[1], 75.f);
}

TEST(SceneImageConversionTest, MaterialTexturesAcceptCompressedBcAndAstcFormatsWithMipSizes)
{
    const PixelFormat cases[] = {
        PixelFormat::BC5_UNORM_BLOCK,
        PixelFormat::BC7_UNORM_BLOCK,
        PixelFormat::BC7_SRGB_BLOCK,
        PixelFormat::ASTC_4x4_UNORM_BLOCK,
        PixelFormat::ASTC_4x4_SRGB_BLOCK,
        PixelFormat::ASTC_6x6_UNORM_BLOCK,
        PixelFormat::ASTC_8x8_SRGB_BLOCK,
    };
    for (const auto pf : cases) {
        auto tex = std::make_shared<LoadedTextureAsset>();
        auto &d  = tex->Data();
        d.width  = 8;
        d.height = 8;
        d.mipLevels = 2;
        d.format    = pf;
        const RenderImageLayout layout{8, 8, 2, 1, pf};
        const auto              m0 = RenderImageMipByteSize(layout, 0);
        const auto              m1 = RenderImageMipByteSize(layout, 1);
        ASSERT_TRUE(m0.has_value() && m1.has_value());
        d.dataSize = static_cast<uint32_t>(*m0 + *m1);
        d.slices   = {{0, static_cast<uint32_t>(*m0), 0, 0, 0}, {static_cast<uint32_t>(*m0), static_cast<uint32_t>(*m1), 1, 0, 0}};
        d.rawData.assign(d.dataSize, 0xAB);

        RenderImageLayout outLayout;
        const auto        matRes = ConvertSceneTextureData(*tex, RendererInfo{.backend = API::VULKAN}, SceneImageUsage::MATERIAL, &outLayout);
        ASSERT_TRUE(std::holds_alternative<DecodedTextureData>(matRes));
        const auto &decoded = std::get<DecodedTextureData>(matRes);
        EXPECT_EQ(outLayout.format, pf);
        EXPECT_EQ(decoded.desc.format, pf);
        size_t totalBytes = 0;
        for (const auto &mip : decoded.mips) {
            totalBytes += mip.bytes.size();
        }
        EXPECT_EQ(totalBytes, *m0 + *m1);

        // Environment inputs remain strictly linear RGBA8/RGBA16F.
        const auto envRes = ConvertSceneTextureData(*tex, RendererInfo{.backend = API::VULKAN}, SceneImageUsage::ENVIRONMENT);
        EXPECT_TRUE(std::holds_alternative<RendererError>(envRes));
    }
}

TEST(SceneMaterialSource, ResolveMaterialPropagatesBackAndFrontFaceCulling)
{
    InactiveMaterialCompiler compiler(false);
    struct Registration {
        IShaderCompiler *previous;
        ~Registration()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } registration{ShaderCompilerFactory::Get().GetCompiler()};
    ShaderCompilerFactory::Get().Register(&compiler);

    auto material = std::make_shared<LoadedMaterialAsset>();
    MaterialTechniqueData technique;
    technique.tag                        = "opaque";
    technique.program                    = {{"fixture/Reload.slang", "VSMain"}, {"fixture/Reload.slang", "FSMain"}};
    technique.renderState.rasterState.cullMode = CullModeFlagBits::BACK;
    material->Data().techniques          = {technique};

    auto files = std::make_shared<ShaderFileSystem>();
    files->AddVirtualFile("fixture/Reload.slang", "fixture");
    files->AddVirtualFile("aurora/config/pipeline_variants.json", R"({"reservedBits":16,"variants":[]})");
    files->AddVirtualFile("fixture/Reload.slang.json", R"({"entries":["VSMain","FSMain"],"variants":[]})");

    ShaderResources shaders;
    shaders.mode    = ShaderResourceMode::DEVELOPMENT;
    shaders.sources = files;
    auto source     = std::make_shared<AssetResourceFeeder>(
        RenderResourceHost::Create(), std::move(shaders), [&](const Uuid &id) -> AssetPtr { return id == material->GetUuid() ? material : AssetPtr{}; });
    VertexSemanticMask mask;
    mask.Set(VertexSemantic::POSITION);
    const auto resolved = source->ResolveMaterial(material->GetUuid(), RendererInfo{.backend = API::VULKAN}, mask);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(resolved));
    const auto &res = *std::get<std::shared_ptr<const SceneMaterialResources>>(resolved);
    ASSERT_TRUE(res.materialData);
    ASSERT_EQ(res.materialData->techniques.size(), 1u);
    EXPECT_EQ(res.materialData->techniques[0].program.cullMode, CullModeFlagBits::BACK);
}

TEST(SceneMaterialSource, SingleTextureEditPreservesMeshPayloadsAndUnrelatedResources)
{
    InactiveMaterialCompiler compiler(true);
    struct Registration {
        IShaderCompiler *previous;
        ~Registration()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    } registration{ShaderCompilerFactory::Get().GetCompiler()};
    ShaderCompilerFactory::Get().Register(&compiler);

    struct TempBundleGuard {
        std::filesystem::path root;
        ~TempBundleGuard()
        {
            AssetExecutor::Get()->WaitForAll();
            EXPECT_TRUE(AssetManager::Get()->ResetRuntimeState());
            if (!root.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(root, ec);
            }
        }
    } guard;

    std::error_code ec;
    guard.root = std::filesystem::temp_directory_path(ec) / ("sky-scene-precision-inv-" + Uuid::Create().ToString());
    ASSERT_FALSE(ec);
    NativeFileSystemPtr fs      = new NativeFileSystem(FilePath(guard.root));
    auto               *manager = AssetManager::Get();
    ASSERT_TRUE(manager->ResetRuntimeState());
    manager->AddAssetProductBundle(new AssetProductBundle(fs, "precision"));

    const Uuid texA  = Uuid::Create();
    const Uuid texB  = Uuid::Create();
    const Uuid matA  = Uuid::Create();
    const Uuid matB  = Uuid::Create();
    const Uuid meshA = Uuid::Create();
    const Uuid meshB = Uuid::Create();

    const auto saveTex = [&](const Uuid &id, uint8_t fill) {
        auto asset = std::static_pointer_cast<Asset<Texture>>(
            manager->CreateBuildAsset(id, Name(AssetTraits<Texture>::ASSET_TYPE.data())));
        ASSERT_NE(asset, nullptr);
        auto &d       = asset->Data();
        d.format      = PixelFormat::RGBA8_UNORM;
        d.type        = ImageAssetType::TEXTURE_2D;
        d.width       = 2;
        d.height      = 2;
        d.mipLevels   = 1;
        d.arrayLayers = 1;
        d.dataSize    = 16;
        d.slices      = {{0, 16, 0, 0, 0}};
        std::vector<uint8_t> pixels(16, fill);
        asset->AddBulk(pixels.data(), pixels.size());
        ASSERT_TRUE(manager->SaveAsset(asset, "precision"));
    };
    const auto saveMat = [&](const Uuid &id, const Uuid &texId) {
        auto asset = std::static_pointer_cast<Asset<Material>>(
            manager->CreateBuildAsset(id, Name(AssetTraits<Material>::ASSET_TYPE.data())));
        ASSERT_NE(asset, nullptr);
        MaterialTechniqueData technique;
        technique.tag               = "opaque";
        technique.program           = {{"fixture/Prec.slang", "VSMain"}, {"fixture/Prec.slang", "FSMain"}};
        asset->Data().techniques    = {technique};
        asset->Data().properties    = {{"inactiveImage", MaterialPropertyType::TEXTURE2D, texId}};
        asset->AddDependencies(texId);
        ASSERT_TRUE(manager->SaveAsset(asset, "precision"));
    };
    const auto saveMesh = [&](const Uuid &id, const Uuid &matId) {
        auto asset = std::static_pointer_cast<Asset<Mesh>>(
            manager->CreateBuildAsset(id, Name(AssetTraits<Mesh>::ASSET_TYPE.data())));
        ASSERT_NE(asset, nullptr);
        auto cube         = ScenePrimitiveMesh(ScenePrimitive::CUBE);
        cube.materials    = {matId};
        cube.vertexOffset = 0;
        cube.indexOffset  = cube.vertexData.size();
        const auto vBytes = cube.vertexData;
        const auto iBytes = cube.indexData;
        cube.vertexData.clear();
        cube.indexData.clear();
        asset->Data() = cube;
        asset->AddBulk(vBytes.data(), vBytes.size());
        asset->AddBulk(iBytes.data(), iBytes.size());
        asset->AddDependencies(matId);
        ASSERT_TRUE(manager->SaveAsset(asset, "precision"));
    };

    saveTex(texA, 0x11u);
    saveTex(texB, 0x22u);
    saveMat(matA, texA);
    saveMat(matB, texB);
    saveMesh(meshA, matA);
    saveMesh(meshB, matB);

    auto files = std::make_shared<ShaderFileSystem>();
    files->AddVirtualFile("fixture/Prec.slang", "fixture");
    files->AddVirtualFile("aurora/config/pipeline_variants.json", R"({"reservedBits":16,"variants":[]})");
    files->AddVirtualFile("fixture/Prec.slang.json", R"({"entries":["VSMain","FSMain"],"variants":[]})");

    auto host   = RenderResourceHost::Create();
    auto source = CreateTestSceneAssetSource(
        files, [](const Uuid &id) -> AssetPtr { return AssetManager::Get()->LoadAsset(id, AssetLoadPolicy::ProductsOnly); }, {}, {},
        SceneMaterialCompilation::Synchronous, host);
    const auto resolveMesh = [&](const Uuid &id) -> std::shared_ptr<const SceneMeshResources> {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        auto       res      = source->ResolveMesh(id, {}, RendererInfo{.backend = API::VULKAN});
        while (std::holds_alternative<std::monostate>(res) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
            res = source->ResolveMesh(id, {}, RendererInfo{.backend = API::VULKAN});
        }
        EXPECT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(res));
        return std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(res)
                   ? std::get<std::shared_ptr<const SceneMeshResources>>(res)
                   : nullptr;
    };

    const auto firstA = resolveMesh(meshA);
    const auto firstB = resolveMesh(meshB);
    ASSERT_TRUE(firstA && firstB);
    ASSERT_FALSE(firstA->meshes.empty());
    const auto meshProxyA = firstA->meshes.front();
    (void)host->DrainPendingOps();

    // Edit ONLY texA: meshB stays completely untouched (same pointer), while meshA reuses meshProxyA and hot-reloads texA bytes.
    saveTex(texA, 0x99u);
    const auto secondB = resolveMesh(meshB);
    const auto secondA = resolveMesh(meshA);
    ASSERT_TRUE(secondA && secondB);

    EXPECT_EQ(secondB.get(), firstB.get());
    EXPECT_NE(secondA.get(), firstA.get());
    EXPECT_EQ(secondA->meshes.front(), meshProxyA);

    const auto ops      = host->DrainPendingOps();
    bool       sawTexOp = false;
    for (const auto &op : ops) {
        if ((op.kind == ResourceOpKind::HOT_RELOAD_TEXTURE || op.kind == ResourceOpKind::CREATE_TEXTURE) && op.assetKey == texA && op.textureData) {
            ASSERT_FALSE(op.textureData->mips.empty());
            ASSERT_EQ(op.textureData->mips.front().bytes.size(), 16u);
            EXPECT_EQ(op.textureData->mips.front().bytes[0], 0x99u);
            sawTexOp = true;
        }
    }
    EXPECT_TRUE(sawTexOp);
}

TEST(SceneMaterialSource, AsyncBulkResolutionAndOnResourceResidentRetainsSharedBulk)
{
    auto compiler = std::make_shared<InactiveMaterialCompiler>(true);
    struct Registration {
        std::shared_ptr<IShaderCompiler> owned;
        ~Registration()
        {
            ShaderCompilerFactory::Get().Unregister(owned.get());
        }
    } registration{compiler};
    ASSERT_TRUE(ShaderCompilerFactory::Get().RegisterOwned(compiler));

    struct TempBundleGuard {
        std::filesystem::path root;
        ~TempBundleGuard()
        {
            AssetExecutor::Get()->WaitForAll();
            EXPECT_TRUE(AssetManager::Get()->ResetRuntimeState());
            if (!root.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(root, ec);
            }
        }
    } guard;

    std::error_code ec;
    guard.root = std::filesystem::temp_directory_path(ec) / ("sky-scene-async-bulk-" + Uuid::Create().ToString());
    ASSERT_FALSE(ec);
    NativeFileSystemPtr fs      = new NativeFileSystem(FilePath(guard.root));
    auto               *manager = AssetManager::Get();
    ASSERT_TRUE(manager->ResetRuntimeState());
    manager->AddAssetProductBundle(new AssetProductBundle(fs, "asyncbulk"));

    const Uuid texId  = Uuid::Create();
    const Uuid matId  = Uuid::Create();
    const Uuid meshId = Uuid::Create();

    {
        auto asset = std::static_pointer_cast<Asset<Texture>>(
            manager->CreateBuildAsset(texId, Name(AssetTraits<Texture>::ASSET_TYPE.data())));
        auto &d       = asset->Data();
        d.format      = PixelFormat::RGBA8_UNORM;
        d.type        = ImageAssetType::TEXTURE_2D;
        d.width       = 2;
        d.height      = 2;
        d.mipLevels   = 1;
        d.arrayLayers = 1;
        d.dataSize    = 16;
        d.slices      = {{0, 16, 0, 0, 0}};
        std::vector<uint8_t> pixels(16, 0x5Au);
        asset->AddBulk(pixels.data(), pixels.size());
        ASSERT_TRUE(manager->SaveAsset(asset, "asyncbulk"));
    }
    {
        auto asset = std::static_pointer_cast<Asset<Material>>(
            manager->CreateBuildAsset(matId, Name(AssetTraits<Material>::ASSET_TYPE.data())));
        MaterialTechniqueData technique;
        technique.tag            = "opaque";
        technique.program        = {{"fixture/AsyncBulk.slang", "VSMain"}, {"fixture/AsyncBulk.slang", "FSMain"}};
        asset->Data().techniques = {technique};
        asset->Data().properties = {{"inactiveImage", MaterialPropertyType::TEXTURE2D, texId}};
        asset->AddDependencies(texId);
        ASSERT_TRUE(manager->SaveAsset(asset, "asyncbulk"));
    }
    {
        auto asset        = std::static_pointer_cast<Asset<Mesh>>(manager->CreateBuildAsset(meshId, Name(AssetTraits<Mesh>::ASSET_TYPE.data())));
        auto cube         = ScenePrimitiveMesh(ScenePrimitive::CUBE);
        cube.materials    = {matId};
        cube.vertexOffset = 0;
        cube.indexOffset  = cube.vertexData.size();
        const auto vBytes = cube.vertexData;
        const auto iBytes = cube.indexData;
        cube.vertexData.clear();
        cube.indexData.clear();
        asset->Data() = cube;
        asset->AddBulk(vBytes.data(), vBytes.size());
        asset->AddBulk(iBytes.data(), iBytes.size());
        asset->AddDependencies(matId);
        ASSERT_TRUE(manager->SaveAsset(asset, "asyncbulk"));
    }

    // Preload headers so the first ResolveMesh/ResolveImage hits the async bulk stage directly.
    auto texLoaded  = manager->LoadAsset<Texture>(texId, AssetLoadPolicy::ProductsOnly);
    auto meshLoaded = manager->LoadAsset<Mesh>(meshId, AssetLoadPolicy::ProductsOnly);
    auto matLoaded  = manager->LoadAsset<Material>(matId, AssetLoadPolicy::ProductsOnly);
    ASSERT_TRUE(texLoaded && meshLoaded && matLoaded);
    texLoaded->BlockUntilLoaded();
    meshLoaded->BlockUntilLoaded();
    matLoaded->BlockUntilLoaded();
    ASSERT_TRUE(texLoaded->HasBulk());
    ASSERT_TRUE(meshLoaded->HasBulk());

    auto files = std::make_shared<ShaderFileSystem>();
    files->AddVirtualFile("fixture/AsyncBulk.slang", "fixture");
    files->AddVirtualFile("aurora/config/pipeline_variants.json", R"({"reservedBits":16,"variants":[]})");
    files->AddVirtualFile("fixture/AsyncBulk.slang.json", R"({"entries":["VSMain","FSMain"],"variants":[]})");

    auto host   = RenderResourceHost::Create();
    auto source = CreateTestSceneAssetSource(
        files, [](const Uuid &id) -> AssetPtr { return AssetManager::Get()->LoadAsset(id, AssetLoadPolicy::ProductsOnly); }, {}, {},
        SceneMaterialCompilation::Asynchronous, host);

    // First ResolveImage schedules async bulk read and returns pending (std::monostate).
    const auto firstImg = source->ResolveImage(texId, RendererInfo{.backend = API::VULKAN}, SceneImageUsage::MATERIAL);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(firstImg));

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    auto       imgRes   = source->ResolveImage(texId, RendererInfo{.backend = API::VULKAN}, SceneImageUsage::MATERIAL);
    while (std::holds_alternative<std::monostate>(imgRes) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
        imgRes = source->ResolveImage(texId, RendererInfo{.backend = API::VULKAN}, SceneImageUsage::MATERIAL);
    }
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneImageResources>>(imgRes));
    const auto texResources = std::get<std::shared_ptr<const SceneImageResources>>(imgRes);
    ASSERT_TRUE(texResources && texResources->texture.IsValid());
    {
        const auto ops      = host->DrainPendingOps();
        bool       sawTexOp = false;
        for (const auto &op : ops) {
            if (op.kind == ResourceOpKind::CREATE_TEXTURE && op.assetKey == texId && op.textureData) {
                ASSERT_FALSE(op.textureData->mips.empty());
                ASSERT_EQ(op.textureData->mips.front().bytes.size(), 16u);
                EXPECT_EQ(op.textureData->mips.front().bytes[0], 0x5Au);
                sawTexOp = true;
            }
        }
        EXPECT_TRUE(sawTexOp);
    }

    // Resolve mesh asynchronously as well.
    auto meshRes = source->ResolveMesh(meshId, {}, RendererInfo{.backend = API::VULKAN});
    while (std::holds_alternative<std::monostate>(meshRes) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
        meshRes = source->ResolveMesh(meshId, {}, RendererInfo{.backend = API::VULKAN});
    }
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMeshResources>>(meshRes));
    const auto meshKey = std::get<std::shared_ptr<const SceneMeshResources>>(meshRes)->parts.front().mesh.resource;

    // RenderSceneBridge forwards RESIDENT to OnResourceResident while retaining bulk on process-shared assets.
    RenderSceneBridge bridge(RendererInfo{.backend = API::VULKAN}, source);
    bridge.OnEvent(ResourceStateChanged{texResources->resource, ResidencyState::RESIDENT, 1, {}});
    bridge.OnEvent(ResourceStateChanged{meshKey, ResidencyState::RESIDENT, 1, {}});
    EXPECT_TRUE(texLoaded->HasBulk());
    EXPECT_TRUE(meshLoaded->HasBulk());
}
