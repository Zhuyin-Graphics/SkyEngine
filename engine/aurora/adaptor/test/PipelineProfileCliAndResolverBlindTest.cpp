//
// Blind TDD tests for AuroraModule --aurora-pipeline CLI validation,
// RendererProvider invalid-profile rejection, and AssetResourceFeeder /
// SceneMaterialResolver Desktop vs Mobile variant resolution and Set 2 parity.
//

#include "SceneAssetFixtures.h"
#include "ShaderSourcesFixture.h"

#include <aurora/adaptor/AuroraModule.h>
#include <aurora/adaptor/assets/ImageAsset.h>
#include <aurora/adaptor/assets/MaterialAsset.h>
#include <aurora/adaptor/renderer/AssetResourceFeeder.h>
#include <aurora/pipeline/SceneMaterialContract.h>
#include <aurora/renderer/IRenderer.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RendererProvider.h>
#include <aurora/renderer/RendererTypes.h>
#include <aurora/rhi/VertexSemantic.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/math/Vector4.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <framework/application/ModuleManager.h>
#include <framework/interface/Interface.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    constexpr std::array<const char *, 5> kGiResourceNames{
        "gSceneGi", "gGiIrradiance", "gGiDistance", "gGiVctVolume", "gGiSampler",
    };

    class CliStubRenderer final : public IRenderer {
    public:
        explicit CliStubRenderer(RendererInfo info) : info(info)
        {
        }
        PacketSubmitResult TrySubmit(std::unique_ptr<FramePacket> &) override
        {
            return {PacketSubmitStatus::ACCEPTED};
        }
        size_t PollEvents(std::span<RendererEvent> events) override
        {
            if (state == RendererState::STOPPING && !events.empty()) {
                state     = RendererState::STOPPED;
                events[0] = RendererStopped{};
                return 1u;
            }
            return 0u;
        }
        RendererState GetState() const override
        {
            return state;
        }
        RendererInfo GetInfo() const override
        {
            return info;
        }
        void RequestShutdown() override
        {
            if (state != RendererState::STOPPED) {
                state = RendererState::STOPPING;
            }
        }

    private:
        RendererInfo  info;
        RendererState state = RendererState::RUNNING;
    };

    class CliRecordingProvider final : public IRendererProvider {
    public:
        RendererCreateResult Create(const RendererInitInfo &info) override
        {
            ++createCount;
            lastInitInfo = info;
            RendererInfo active{};
            active.backend               = info.backend == API::DEFAULT ? API::VULKAN : info.backend;
            active.inflightFrames        = info.inflightFrames;
            active.prepareWorkers        = info.prepareWorkers;
            active.encodeWorkers         = info.encodeWorkers;
            active.transientAliasingMode = info.transientAliasingMode;
            active.pipelineProfile       = ResolveScenePipelineProfile(info.pipelineProfile);
            return std::unique_ptr<IRenderer>(std::make_unique<CliStubRenderer>(active));
        }

        uint32_t         createCount = 0u;
        RendererInitInfo lastInitInfo{};
    };

    class AuroraModulePipelineCliTest : public testing::Test {
    protected:
        void SetUp() override
        {
            ASSERT_EQ(Interface<IRendererProvider>::Get()->GetApi(), nullptr);
            ASSERT_EQ(Interface<IRenderer>::Get()->GetApi(), nullptr);
            ASSERT_EQ(Interface<ISceneProducerHost>::Get()->GetApi(), nullptr);
        }

        void TearDown() override
        {
            EXPECT_EQ(Interface<IRendererProvider>::Get()->GetApi(), nullptr);
            EXPECT_EQ(Interface<IRenderer>::Get()->GetApi(), nullptr);
            EXPECT_EQ(Interface<ISceneProducerHost>::Get()->GetApi(), nullptr);
        }
    };

    template <class T>
    struct LoadedBlindAsset final : Asset<T> {
        explicit LoadedBlindAsset(const Uuid &id)
        {
            this->SetUuid(id);
            this->SetType(Name(AssetTraits<T>::ASSET_TYPE.data()));
            this->revision = 1u;
            this->status.store(AssetBase::Status::LOADED, std::memory_order_release);
        }
    };

    std::shared_ptr<LoadedBlindAsset<Texture>> MakeDummyTextureAsset(const Uuid &id)
    {
        auto            asset = std::make_shared<LoadedBlindAsset<Texture>>(id);
        ImageAssetData &data  = asset->Data();
        data.version          = ImageAssetData::CURRENT_VERSION;
        data.format           = PixelFormat::RGBA8_UNORM;
        data.type             = ImageAssetType::TEXTURE_2D;
        data.width            = 4u;
        data.height           = 4u;
        data.depth            = 1u;
        data.mipLevels        = 1u;
        data.arrayLayers      = 1u;
        data.dataSize         = 64u;
        data.slices.push_back({.offset = 0u, .size = 64u, .mipLevel = 0u, .layer = 0u, .depth = 0u});
        data.rawData.assign(64u, 255u);
        asset->AddBulk(data.rawData.data(), data.rawData.size());
        return asset;
    }

    std::shared_ptr<LoadedBlindAsset<Material>> MakeLitMaterialAsset(const Uuid &id)
    {
        auto               asset = std::make_shared<LoadedBlindAsset<Material>>(id);
        MaterialAssetData &data  = asset->Data();
        data.version             = MaterialAssetData::CURRENT_VERSION;

        MaterialTechniqueData opaque{};
        opaque.tag                                 = "opaque";
        opaque.program.vertex                      = {.relativePath = "aurora/materials/Lit.slang", .entry = "VSMain"};
        opaque.program.fragment                    = {.relativePath = "aurora/materials/Lit.slang", .entry = "FSMain"};
        opaque.renderState.depthStencil.depthTest  = true;
        opaque.renderState.depthStencil.depthWrite = true;
        opaque.renderState.depthStencil.compareOp  = CompareOp::LESS_OR_EQUAL;

        MaterialTechniqueData shadow = opaque;
        shadow.tag                   = "shadow";
        shadow.program.vertex        = {.relativePath = "aurora/materials/Shadow.slang", .entry = "VSMain"};
        shadow.program.fragment      = {.relativePath = "aurora/materials/Shadow.slang", .entry = "FSMain"};

        data.techniques = {opaque, shadow};
        data.properties = {
            {"gMaterial.tint", MaterialPropertyType::FLOAT4, Vector4{0.7f, 0.6f, 0.5f, 1.f}},
            {"gMaterial.surface", MaterialPropertyType::FLOAT4, Vector4{0.5f, 0.f, 0.f, 0.f}},
        };
        return asset;
    }

    std::shared_ptr<LoadedBlindAsset<Material>> MakeLitPbrMaterialAsset(const Uuid &id, const Uuid &texId)
    {
        auto               asset = std::make_shared<LoadedBlindAsset<Material>>(id);
        MaterialAssetData &data  = asset->Data();
        data.version             = MaterialAssetData::CURRENT_VERSION;

        MaterialTechniqueData opaque{};
        opaque.tag                                 = "opaque";
        opaque.program.vertex                      = {.relativePath = "aurora/materials/LitPbr.slang", .entry = "VSMain"};
        opaque.program.fragment                    = {.relativePath = "aurora/materials/LitPbr.slang", .entry = "FSMain"};
        opaque.renderState.depthStencil.depthTest  = true;
        opaque.renderState.depthStencil.depthWrite = true;
        opaque.renderState.depthStencil.compareOp  = CompareOp::LESS_OR_EQUAL;

        MaterialTechniqueData shadow = opaque;
        shadow.tag                   = "shadow";
        shadow.program.vertex        = {.relativePath = "aurora/materials/Shadow.slang", .entry = "VSMain"};
        shadow.program.fragment      = {.relativePath = "aurora/materials/Shadow.slang", .entry = "FSMain"};

        Sampler::Descriptor smp{};
        smp.minFilter = smp.magFilter = Filter::LINEAR;
        smp.addressModeU = smp.addressModeV = smp.addressModeW = WrapMode::REPEAT;

        data.techniques = {opaque, shadow};
        data.properties = {
            {"gPbrMaterial.baseColorFactor", MaterialPropertyType::FLOAT4, Vector4{1.f, 1.f, 1.f, 1.f}},
            {"gPbrMaterial.surfaceFactors", MaterialPropertyType::FLOAT4, Vector4{0.5f, 0.f, 1.f, 1.f}},
            {"gPbrMaterial.emissiveFactor", MaterialPropertyType::FLOAT4, Vector4{0.f, 0.f, 0.f, 0.f}},
            {"gPbrMaterial.uvAndDetail", MaterialPropertyType::FLOAT4, Vector4{1.f, 1.f, 0.f, 0.f}},
            {"gPbrMaterial.mapFlags", MaterialPropertyType::FLOAT4, Vector4{1.f, 0.f, 0.f, 0.f}},
            {"gBaseColorMap", MaterialPropertyType::TEXTURE2D, texId},
            {"gNormalMap", MaterialPropertyType::TEXTURE2D, texId},
            {"gOrmMap", MaterialPropertyType::TEXTURE2D, texId},
            {"gEmissiveMap", MaterialPropertyType::TEXTURE2D, texId},
            {"gPbrSampler", MaterialPropertyType::SAMPLER, smp},
        };
        return asset;
    }

    std::shared_ptr<LoadedBlindAsset<Material>> MakeTransparentMaterialAsset(const Uuid &id)
    {
        auto               asset = std::make_shared<LoadedBlindAsset<Material>>(id);
        MaterialAssetData &data  = asset->Data();
        data.version             = MaterialAssetData::CURRENT_VERSION;

        MaterialTechniqueData trn{};
        trn.tag                                 = "transparent";
        trn.program.vertex                      = {.relativePath = "aurora/materials/Transparent.slang", .entry = "VSMain"};
        trn.program.fragment                    = {.relativePath = "aurora/materials/Transparent.slang", .entry = "FSTransparent"};
        trn.renderState.depthStencil.depthTest  = true;
        trn.renderState.depthStencil.depthWrite = false;
        trn.renderState.depthStencil.compareOp  = CompareOp::LESS_OR_EQUAL;
        BlendState blend{};
        blend.blendEn  = true;
        blend.srcColor = BlendFactor::SRC_ALPHA;
        blend.dstColor = BlendFactor::ONE_MINUS_SRC_ALPHA;
        blend.srcAlpha = BlendFactor::ONE;
        blend.dstAlpha = BlendFactor::ONE_MINUS_SRC_ALPHA;
        trn.renderState.blendStates.push_back(blend);

        data.techniques = {trn};
        data.properties = {
            {"gMaterial.tint", MaterialPropertyType::FLOAT4, Vector4{0.4f, 0.65f, 0.85f, 0.65f}},
            {"gMaterial.surface", MaterialPropertyType::FLOAT4, Vector4{0.2f, 0.f, 0.f, 0.f}},
        };
        return asset;
    }

    std::shared_ptr<LoadedBlindAsset<Material>> MakeBuildingFacadeMaterialAsset(const Uuid &id)
    {
        auto               asset = std::make_shared<LoadedBlindAsset<Material>>(id);
        MaterialAssetData &data  = asset->Data();
        data.version             = MaterialAssetData::CURRENT_VERSION;

        MaterialTechniqueData opaque{};
        opaque.tag                                 = "opaque";
        opaque.program.vertex                      = {.relativePath = "aurora/materials/BuildingFacade.slang", .entry = "VSMain"};
        opaque.program.fragment                    = {.relativePath = "aurora/materials/BuildingFacade.slang", .entry = "FSMain"};
        opaque.renderState.depthStencil.depthTest  = true;
        opaque.renderState.depthStencil.depthWrite = true;
        opaque.renderState.depthStencil.compareOp  = CompareOp::LESS_OR_EQUAL;

        data.techniques = {opaque};
        data.properties = {
            {"gFacadeMaterial.glassTint", MaterialPropertyType::FLOAT4, Vector4{0.2f, 0.35f, 0.5f, 0.7f}},
            {"gFacadeMaterial.mullionColor", MaterialPropertyType::FLOAT4, Vector4{0.4f, 0.4f, 0.42f, 0.5f}},
            {"gFacadeMaterial.layout", MaterialPropertyType::FLOAT4, Vector4{3.5f, 2.0f, 0.1f, 0.25f}},
            {"gFacadeMaterial.interior", MaterialPropertyType::FLOAT4, Vector4{2.5f, 0.5f, 1.0f, 1.0f}},
            {"gFacadeMaterial.surface", MaterialPropertyType::FLOAT4, Vector4{0.15f, 0.4f, 0.f, 0.2f}},
        };
        return asset;
    }

    bool HasNamedResource(const std::vector<ShaderResource> &list, std::string_view name)
    {
        return std::ranges::any_of(list, [name](const ShaderResource &r) { return r.name == name; });
    }

    class SceneMaterialResolverProfileSplitTest : public testing::Test {
    protected:
        void SetUp() override
        {
            static ShaderCompilerSlang sharedCompiler;
            previousCompiler = ShaderCompilerFactory::Get().GetCompiler();
            ShaderCompilerFactory::Get().Register(&sharedCompiler);
            files = TestShaderSources();
            ASSERT_NE(files, nullptr);
        }

        void TearDown() override
        {
            ShaderCompilerFactory::Get().Register(previousCompiler);
        }

        IShaderCompiler                  *previousCompiler = nullptr;
        std::shared_ptr<ShaderFileSystem> files;
    };

} // namespace

// ============================================================================
// 1. AuroraModule::Init --aurora-pipeline CLI Parsing & Validation
// ============================================================================

TEST_F(AuroraModulePipelineCliTest, DefaultWithoutFlagUsesAutoAndValidValuesPropagateToInitInfo)
{
    // No flag -> default AUTO.
    {
        auto         provider = std::make_unique<CliRecordingProvider>();
        const auto  *rec      = provider.get();
        AuroraModule module(std::move(provider), {});
        ASSERT_TRUE(module.Init({}));
        EXPECT_EQ(rec->createCount, 1u);
        EXPECT_EQ(rec->lastInitInfo.pipelineProfile, ScenePipelineProfile::AUTO);
        module.Shutdown();
    }

    // Valid tokens: auto, desktop, mobile.
    const std::array<std::pair<const char *, ScenePipelineProfile>, 3> validCases{{
        {"auto", ScenePipelineProfile::AUTO},
        {"desktop", ScenePipelineProfile::DESKTOP},
        {"mobile", ScenePipelineProfile::MOBILE},
    }};
    for (const auto &[token, expectedProfile] : validCases) {
        SCOPED_TRACE(token);
        auto           provider = std::make_unique<CliRecordingProvider>();
        const auto    *rec      = provider.get();
        AuroraModule   module(std::move(provider), {});
        StartArguments args;
        args.args = {"AuroraPipelineCliTest", "--aurora-pipeline", token};
        ASSERT_TRUE(module.Init(args));
        EXPECT_EQ(rec->createCount, 1u);
        EXPECT_EQ(rec->lastInitInfo.pipelineProfile, expectedProfile);
        module.Shutdown();
    }

    // Valid combination alongside other strict flags.
    {
        auto           provider = std::make_unique<CliRecordingProvider>();
        const auto    *rec      = provider.get();
        AuroraModule   module(std::move(provider), {});
        StartArguments args;
        args.args = {"AuroraPipelineCliTest", "--aurora-transient-aliasing", "heap", "--aurora-pipeline", "mobile"};
        ASSERT_TRUE(module.Init(args));
        EXPECT_EQ(rec->createCount, 1u);
        EXPECT_EQ(rec->lastInitInfo.transientAliasingMode, TransientAliasingMode::HEAP);
        EXPECT_EQ(rec->lastInitInfo.pipelineProfile, ScenePipelineProfile::MOBILE);
        module.Shutdown();
    }
}

TEST_F(AuroraModulePipelineCliTest, InvalidEqualsDuplicatesMissingNullAndUnknownValuesFailClosed)
{
    const auto expectRejected = [](std::vector<const char *> argv, const char *label) {
        SCOPED_TRACE(label);
        auto           provider = std::make_unique<CliRecordingProvider>();
        const auto    *rec      = provider.get();
        AuroraModule   module(std::move(provider), {});
        StartArguments args;
        args.args = std::move(argv);
        EXPECT_FALSE(module.Init(args));
        EXPECT_EQ(rec->createCount, 0u);
        EXPECT_EQ(Interface<IRendererProvider>::Get()->GetApi(), nullptr);
        EXPECT_EQ(Interface<IRenderer>::Get()->GetApi(), nullptr);
        EXPECT_EQ(Interface<ISceneProducerHost>::Get()->GetApi(), nullptr);
    };

    // Equals syntax rejected.
    expectRejected({"Test", "--aurora-pipeline=auto"}, "equals-auto");
    expectRejected({"Test", "--aurora-pipeline=desktop"}, "equals-desktop");
    expectRejected({"Test", "--aurora-pipeline=mobile"}, "equals-mobile");

    // Duplicate flags rejected.
    expectRejected({"Test", "--aurora-pipeline", "mobile", "--aurora-pipeline", "mobile"}, "duplicate-same");
    expectRejected({"Test", "--aurora-pipeline", "desktop", "--aurora-pipeline", "mobile"}, "duplicate-diff");

    // Missing or null argument rejected.
    expectRejected({"Test", "--aurora-pipeline"}, "missing-value");
    expectRejected({"Test", "--aurora-pipeline", nullptr}, "null-value");

    // Unknown, empty, or wrong-case values rejected.
    for (const char *bad : {"", "es3", "DESKTOP", "MOBILE", "AUTO", "pc", "vulkan", "0", "1", "mobile "}) {
        expectRejected({"Test", "--aurora-pipeline", bad}, bad);
    }
}

TEST(RendererProviderPipelineProfileBlindTest, RejectsEndAndOutOfRangePipelineProfilesFailClosed)
{
    auto provider = CreateRendererProvider();
    ASSERT_NE(provider, nullptr);

    for (const ScenePipelineProfile badProfile :
         {ScenePipelineProfile::END, static_cast<ScenePipelineProfile>(99u), static_cast<ScenePipelineProfile>(255u)}) {
        RendererInitInfo init{};
        init.pipelineProfile = badProfile;
        const auto res       = provider->Create(init);
        ASSERT_TRUE(std::holds_alternative<RendererError>(res));
        EXPECT_EQ(std::get<RendererError>(res).code, RendererErrorCode::INVALID_ARGUMENT);
    }
}

// ============================================================================
// 2. AssetResourceFeeder / SceneMaterialResolver Mobile vs Desktop Resolution
// ============================================================================

TEST_F(SceneMaterialResolverProfileSplitTest, BuiltInPbrMaterialsCompileSingleVariantPerProfileAndMatchSet2Schema)
{
    const Uuid dummyTexId = Uuid::Create();
    const Uuid litId      = Uuid::Create();
    const Uuid litPbrId   = Uuid::Create();
    const Uuid trnId      = Uuid::Create();
    const Uuid facadeId   = Uuid::Create();

    std::map<Uuid, AssetPtr> store;
    store[dummyTexId] = MakeDummyTextureAsset(dummyTexId);
    store[litId]      = MakeLitMaterialAsset(litId);
    store[litPbrId]   = MakeLitPbrMaterialAsset(litPbrId, dummyTexId);
    store[trnId]      = MakeTransparentMaterialAsset(trnId);
    store[facadeId]   = MakeBuildingFacadeMaterialAsset(facadeId);

    const auto loader = [&store](const Uuid &id) -> AssetPtr {
        const auto it = store.find(id);
        return it == store.end() ? nullptr : it->second;
    };

    auto mobileFeeder  = CreateTestSceneAssetSource(files, loader);
    auto desktopFeeder = CreateTestSceneAssetSource(files, loader);

    VertexSemanticMask posMask;
    posMask.Set(VertexSemantic::POSITION);

    VertexSemanticMask posNormMask = posMask;
    posNormMask.Set(VertexSemantic::NORMAL);

    VertexSemanticMask pbrMask = posNormMask;
    pbrMask.Set(VertexSemantic::TANGENT);
    pbrMask.Set(VertexSemantic::UV1);

    struct MaterialCase {
        const char        *label;
        Uuid               id;
        VertexSemanticMask mask;
        Name               colorTag;
        bool               expectDesktopGi;
    };
    const std::array<MaterialCase, 4> cases{{
        {"Lit", litId, posMask, Name("opaque"), true},
        {"LitPbr", litPbrId, pbrMask, Name("opaque"), true},
        {"Transparent", trnId, posMask, Name("transparent"), true},
        {"BuildingFacade", facadeId, posNormMask, Name("opaque"), false},
    }};

    const RendererInfo mobileInfo{.backend = API::VULKAN, .pipelineProfile = ScenePipelineProfile::MOBILE};
    const RendererInfo desktopInfo{.backend = API::VULKAN, .pipelineProfile = ScenePipelineProfile::DESKTOP};

    for (const auto &tc : cases) {
        SCOPED_TRACE(tc.label);
        const auto mobRes = mobileFeeder->ResolveMaterial(tc.id, mobileInfo, tc.mask, false);
        if (const auto *err = std::get_if<RendererError>(&mobRes)) {
            ADD_FAILURE() << "Mobile resolve failed for " << tc.label << ": " << err->message;
        }
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(mobRes));
        const auto mobMat = std::get<std::shared_ptr<const SceneMaterialResources>>(mobRes);
        ASSERT_NE(mobMat, nullptr);
        ASSERT_NE(mobMat->materialData, nullptr);

        const auto deskRes = desktopFeeder->ResolveMaterial(tc.id, desktopInfo, tc.mask, false);
        if (const auto *err = std::get_if<RendererError>(&deskRes)) {
            ADD_FAILURE() << "Desktop resolve failed for " << tc.label << ": " << err->message;
        }
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(deskRes));
        const auto deskMat = std::get<std::shared_ptr<const SceneMaterialResources>>(deskRes);
        ASSERT_NE(deskMat, nullptr);
        ASSERT_NE(deskMat->materialData, nullptr);

        // Set 2 MaterialSchema MUST be identical across Mobile and Desktop.
        EXPECT_EQ(mobMat->materialData->schema.keys, deskMat->materialData->schema.keys);
        EXPECT_EQ(mobMat->materialData->schema.set2Layout, deskMat->materialData->schema.set2Layout);
        EXPECT_EQ(mobMat->materialData->schema.set2Layout.layoutFingerprint, deskMat->materialData->schema.set2Layout.layoutFingerprint);

        ASSERT_EQ(mobMat->materialData->techniques.size(), deskMat->materialData->techniques.size());
        for (size_t i = 0; i < mobMat->materialData->techniques.size(); ++i) {
            const auto &mobTech  = mobMat->materialData->techniques[i];
            const auto &deskTech = deskMat->materialData->techniques[i];
            EXPECT_EQ(mobTech.tag, deskTech.tag);

            // Strictly 1 variant compiled per technique for the active profile (no 2x compile cost).
            ASSERT_EQ(mobTech.variants.size(), 1u);
            ASSERT_EQ(deskTech.variants.size(), 1u);

            // Mobile tags variant.pipeline with {AURORA_MOBILE_PROFILE=1}; Desktop keeps it empty.
            const auto &mobPipeline = mobTech.variants[0].pipeline;
            ASSERT_EQ(mobPipeline.entries.size(), 1u);
            EXPECT_EQ(mobPipeline.entries[0].key, Name("AURORA_MOBILE_PROFILE"));
            EXPECT_EQ(mobPipeline.entries[0].value, 1u);
            EXPECT_EQ(mobPipeline.entries[0].type, ShaderVariantType::BOOL);
            EXPECT_TRUE(deskTech.variants[0].pipeline.entries.empty());

            // Set 2 interface fingerprint matches identically.
            EXPECT_EQ(RenderMaterialInterfaceFingerprint(mobTech.program, GetSceneMaterialResourceSet()),
                      RenderMaterialInterfaceFingerprint(deskTech.program, GetSceneMaterialResourceSet()));

            if (mobTech.tag == tc.colorTag) {
                for (const char *giName : kGiResourceNames) {
                    EXPECT_FALSE(HasNamedResource(mobTech.program.reflection.resources, giName)) << giName;
                    EXPECT_FALSE(HasNamedResource(mobTech.program.reflection.declarations, giName)) << giName;
                    if (tc.expectDesktopGi) {
                        EXPECT_TRUE(HasNamedResource(deskTech.program.reflection.resources, giName)) << giName;
                    }
                }
                const size_t mobileSet0Sampled =
                    static_cast<size_t>(std::ranges::count_if(mobTech.program.reflection.resources, [](const ShaderResource &r) {
                        return r.set == 0u && r.type == ShaderResourceType::SAMPLED_IMAGE;
                    }));
                EXPECT_LE(mobileSet0Sampled, 6u);
            }
        }
    }
}

TEST_F(SceneMaterialResolverProfileSplitTest, AutoProfileResolvesConsistentlyWithTargetPlatform)
{
    const Uuid               litId = Uuid::Create();
    std::map<Uuid, AssetPtr> store{{litId, MakeLitMaterialAsset(litId)}};
    auto                     feeder = CreateTestSceneAssetSource(files, [&store](const Uuid &id) -> AssetPtr {
        const auto it = store.find(id);
        return it == store.end() ? nullptr : it->second;
    });

    VertexSemanticMask posMask;
    posMask.Set(VertexSemantic::POSITION);

    const RendererInfo autoInfo{.backend = API::VULKAN, .pipelineProfile = ScenePipelineProfile::AUTO};
    const auto         res = feeder->ResolveMaterial(litId, autoInfo, posMask, false);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const SceneMaterialResources>>(res));
    const auto mat = std::get<std::shared_ptr<const SceneMaterialResources>>(res);
    ASSERT_NE(mat, nullptr);
    ASSERT_NE(mat->materialData, nullptr);
    ASSERT_FALSE(mat->materialData->techniques.empty());

    const auto &opaque = mat->materialData->techniques.front();
    ASSERT_EQ(opaque.variants.size(), 1u);
    if (ResolveScenePipelineProfile(ScenePipelineProfile::AUTO) == ScenePipelineProfile::MOBILE) {
        ASSERT_EQ(opaque.variants[0].pipeline.entries.size(), 1u);
        EXPECT_EQ(opaque.variants[0].pipeline.entries[0].key, Name("AURORA_MOBILE_PROFILE"));
        EXPECT_EQ(opaque.variants[0].pipeline.entries[0].value, 1u);
    } else {
        EXPECT_TRUE(opaque.variants[0].pipeline.entries.empty());
    }
}
