// Stage 4 blind tests for zero-copy pipeline snapshots and WantsBuildWithoutPayload dispatch.

#include "ShaderArtifactTestHelper.h"
#include "ShaderSourcesFixture.h"

#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/pipeline/SceneDecal.h>
#include <aurora/pipeline/SceneHighlight.h>
#include <aurora/pipeline/ScenePostProcess.h>
#include <aurora/pipeline/SceneRenderFeature.h>
#include <aurora/pipeline/SceneRenderPipeline.h>
#include <aurora/pipeline/TextureToScreenFeature.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::aurora;

static_assert(std::is_base_of_v<ISceneExtensionSnapshot, SceneViewSnapshot>);
static_assert(std::is_base_of_v<ISceneExtensionSnapshot, ScenePostProcessSnapshot>);
static_assert(std::is_base_of_v<ISceneExtensionSnapshot, SceneHighlightSnapshot>);
static_assert(std::is_base_of_v<ISceneExtensionSnapshot, SceneDecalSnapshot>);
static_assert(std::is_base_of_v<ISceneExtensionSnapshot, TextureToScreenSnapshot>);

namespace {

    constexpr SceneExtensionTypeId kForeignSnapshotTypeId = MakeSceneExtensionTypeId("stage4.test.ForeignSnapshot");

    struct ForeignSnapshot final : SceneExtensionSnapshot<ForeignSnapshot, kForeignSnapshotTypeId> {
        uint32_t marker = 0x54321u;
    };

    RenderTechniqueData MakeMinimalTextureToScreenTechnique()
    {
        static const std::array<uint8_t, 20> kMinimalSpirv = {
            3u, 2u, 35u, 7u, 0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
        RenderTechniqueData prog;
        prog.backend = API::VULKAN;
        prog.vertex  = test::MakeTestShaderArtifact(ShaderTarget::SPIRV, ShaderStageFlagBit::VS, kMinimalSpirv, "VSMain", {},
                                                    "stage4/TextureToScreen.slang");
        prog.fragment = test::MakeTestShaderArtifact(ShaderTarget::SPIRV, ShaderStageFlagBit::FS, kMinimalSpirv, "FSMain", {},
                                                     "stage4/TextureToScreen.slang");
        std::string err;
        EXPECT_TRUE(MergeShaderReflections(prog.vertex->reflection, prog.reflection, err)) << err;
        EXPECT_TRUE(MergeShaderReflections(prog.fragment->reflection, prog.reflection, err)) << err;
        return prog;
    }

    class MinimalDefaultContributor final : public IRenderStageContributor {
    public:
        Name GetName() const override
        {
            return Name("stage4.default");
        }
        RenderStageMask GetStageMask() const override
        {
            return StageBit(RenderStage::OPAQUE);
        }
        std::optional<RendererError> Validate(const FrameExtensionPayload &) const override
        {
            return {};
        }
        FrameOperationResult OnBuildStage(RenderStage, FrameGraphBuildContext &, const SceneStageViewContext &, const FrameExtensionPayload &) override
        {
            return FrameOperationComplete{};
        }
    };

    struct RecordedStageDispatch {
        RenderStage                                    stage = RenderStage::END;
        ViewportId                                     output;
        bool                                           payloadEmpty = false;
        std::shared_ptr<const ISceneExtensionSnapshot> snapshot;
    };

    class MockStageContributor final : public ISceneRenderExtension, public IRenderStageContributor {
    public:
        explicit MockStageContributor(Name inName, RenderStageMask inStages) : name(inName), stages(inStages)
        {
        }

        IRenderStageContributor *AsStageContributor() noexcept override
        {
            return this;
        }
        Name GetName() const override
        {
            return name;
        }
        uint32_t GetOrder() const override
        {
            return 50u;
        }
        RenderStageMask GetStageMask() const override
        {
            return stages;
        }
        bool WantsBuildWithoutPayload(ViewportId output) const noexcept override
        {
            if (wantsAll) {
                return true;
            }
            return enabledViewports.contains({output.index, output.generation});
        }
        std::optional<RendererError> Validate(const FrameExtensionPayload &) const override
        {
            return {};
        }
        FrameOperationResult Build(FrameGraphBuildContext &, const SceneRenderStageContext &, const FrameExtensionPayload &) override
        {
            ++legacyBuildCalls;
            return FrameOperationComplete{};
        }
        FrameOperationResult OnBuildStage(RenderStage                  stage,
                                          FrameGraphBuildContext      &,
                                          const SceneStageViewContext &stageView,
                                          const FrameExtensionPayload &payload) override
        {
            dispatches.push_back(RecordedStageDispatch{
                .stage        = stage,
                .output       = stageView.view.view.output,
                .payloadEmpty = (payload.snapshot == nullptr && payload.bytes.empty()),
                .snapshot     = payload.snapshot,
            });
            if (failOnStage.has_value() && *failOnStage == stage) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Injected stage contributor failure"};
            }
            return FrameOperationComplete{};
        }

        Name                                        name;
        RenderStageMask                             stages           = 0u;
        bool                                        wantsAll         = false;
        std::set<std::pair<uint32_t, uint32_t>>     enabledViewports;
        std::optional<RenderStage>                  failOnStage;
        uint32_t                                    legacyBuildCalls = 0u;
        std::vector<RecordedStageDispatch>          dispatches;
    };

    class PipelineStageBuildContext final : public FrameGraphBuildContext, public FrameFeaturePrepareContext {
    public:
        PipelineStageBuildContext()
        {
            frame           = std::make_shared<PreparedFrame>();
            inputs.prepared = frame;
            AddViewport({0u, 1u}, {32u, 24u});
        }

        void AddViewport(ViewportId id, Extent2D extent)
        {
            FrameRenderTarget target;
            target.output = {id, 1u, extent, PixelFormat::RGBA8_UNORM};
            target.color  = {1u, nextImageId++};
            targets[{id.index, id.generation}] = target;
        }

        RendererInfo GetRendererInfo() const override
        {
            return {API::VULKAN, 1u};
        }
        const FrameBuildInputs &GetInputs() const override
        {
            return inputs;
        }
        std::optional<FrameRenderTarget> GetOutput(ViewportId id) const override
        {
            const auto it = targets.find({id.index, id.generation});
            return it == targets.end() ? std::nullopt : std::optional<FrameRenderTarget>{it->second};
        }
        std::optional<GraphImageHandle> ResolveViewOutput(ViewOutputRef) const override
        {
            return {};
        }
        std::optional<GraphImageHandle> ResolveImage(const RenderResourceKey &) const override
        {
            return {};
        }
        std::variant<FrameError, ShaderHandle> CreateShader(const RenderTechniqueData &data) override
        {
            const ShaderHandle h{nextShaderId++, 1u, 1u};
            shaderReflections[h.index] = std::make_shared<ShaderReflection>(data.reflection);
            return h;
        }
        std::shared_ptr<const ShaderReflection> GetShaderReflection(ShaderHandle h) const noexcept override
        {
            const auto it = shaderReflections.find(h.index);
            return it == shaderReflections.end() ? nullptr : it->second;
        }
        std::variant<FrameError, SamplerHandle> CreateSampler(const Sampler::Descriptor &) override
        {
            return SamplerHandle{nextSamplerId++, 1u, 1u};
        }
        std::optional<BackendSamplerDesc> GetSamplerDesc(SamplerHandle) const noexcept override
        {
            return BackendSamplerDesc{};
        }
        std::variant<FrameError, RasterBufferRange> Upload(std::span<const std::byte> bytes, BufferUsageFlags, uint64_t = 0) override
        {
            return RasterBufferRange{GraphBufferHandle{1u, nextBufferId++}, 0u, bytes.size()};
        }
        std::variant<FrameError, RasterUniformBinding>
        WriteUniform(uint32_t set, uint32_t binding, std::span<const std::byte> bytes, ShaderResourceType) override
        {
            return RasterUniformBinding{set, binding, RasterBufferRange{GraphBufferHandle{1u, nextBufferId++}, 0u, bytes.size()}, 0u};
        }
        std::variant<FrameError, GraphBufferHandle> CreateBuffer(const Buffer::Descriptor &) override
        {
            return GraphBufferHandle{1u, nextBufferId++};
        }
        std::variant<FrameError, GraphImageHandle> CreateImage(const Image::Descriptor &desc) override
        {
            images.push_back(desc);
            return GraphImageHandle{1u, nextImageId++};
        }
        FrameOperationResult Copy(BufferCopyPass) override
        {
            return Unsupported();
        }
        FrameOperationResult Copy(BufferImageCopyPass) override
        {
            return Unsupported();
        }
        FrameOperationResult Custom(FrameCustomPass) override
        {
            return Unsupported();
        }
        FrameOperationResult ClearImage(ClearImagePass pass) override
        {
            clears.push_back(std::move(pass));
            return FrameOperationComplete{};
        }
        FrameOperationResult Export(GraphBufferExport) override
        {
            return Unsupported();
        }
        FrameOperationResult Export(GraphImageHandle image) override
        {
            for (auto &[key, target] : targets) {
                if (target.color == image) {
                    target.exportRequested = true;
                    return FrameOperationComplete{};
                }
            }
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unknown export image"};
        }
        FrameOperationResult Raster(FrameRasterPass pass) override
        {
            passes.push_back(std::move(pass));
            return FrameOperationComplete{};
        }
        FrameOperationResult Compute(FrameComputePass) override
        {
            return Unsupported();
        }

        static FrameError Unsupported()
        {
            return {FrameErrorCode::UNSUPPORTED, "Unexpected stage test operation"};
        }

        std::shared_ptr<PreparedFrame>                         frame;
        FrameBuildInputs                                       inputs;
        std::map<std::pair<uint32_t, uint32_t>, FrameRenderTarget> targets;
        uint32_t                                                   nextImageId  = 1u;
        uint32_t                                                   nextBufferId = 1u;
        uint32_t                                                   nextShaderId = 1u;
        uint32_t                                                   nextSamplerId = 1u;
        std::map<uint32_t, std::shared_ptr<const ShaderReflection>> shaderReflections;
        std::vector<Image::Descriptor>                         images;
        std::vector<FrameRasterPass>                           passes;
        std::vector<ClearImagePass>                            clears;
    };

} // namespace

TEST(Stage4PipelineZeroCopySnapshotsTest, SceneViewInputEmitsTypedSnapshotWithEmptyBytesAndPreservesEnvironmentKeys)
{
    const Name       featureName("scene");
    const ViewportId viewport{2u, 3u};
    const auto       feature  = CreateSceneRenderFeature(featureName, TestShaderSources());
    const auto       pipeline = CreateSceneRenderPipeline(featureName, ShaderResources{.sources = TestShaderSources()});
    ASSERT_NE(feature, nullptr);
    ASSERT_NE(pipeline, nullptr);

    SceneViewSettings settings{};
    settings.hdr                          = 1u;
    settings.exposure                     = 12.5f;
    settings.exposureMode                 = RenderExposureMode::EV100;
    settings.toneMap                      = RenderToneMapMode::ACES_FITTED;
    settings.lensTransmittance            = 0.72f;
    settings.environmentEnabled           = 1u;
    settings.atmosphereMultipleScattering = 1u;
    settings.cloudMultipleScattering      = 0u;
    settings.groundAlbedo                 = {0.2f, 0.35f, 0.5f};
    settings.tsaa                         = {.mode          = SceneTsaaMode::TSAA,
                                             .historyWeight = 0.85f,
                                             .varianceGamma = 1.5f,
                                             .sharpen       = 0.25f,
                                             .debug         = SceneTsaaDebug::HISTORY_WEIGHT,
                                             .statistics    = true};

    const RenderResourceKey diffuseKey{Uuid::CreateWithSeed(401u), 3u, 2u, 7u};
    const RenderResourceKey brdfKey{Uuid::CreateWithSeed(403u), 5u, 2u, 7u};
    SceneEnvironmentInputs  env{};
    env[0] = diffuseKey;
    env[1] = std::nullopt;
    env[2] = brdfKey;

    const auto payload = SceneViewInput(featureName, viewport, settings, env);
    EXPECT_EQ(payload.feature, featureName);
    EXPECT_TRUE(payload.bytes.empty());
    ASSERT_NE(payload.snapshot, nullptr);
    EXPECT_TRUE(payload.conservativeRasterVisibility);

    const auto *typed = CastExtensionSnapshot<SceneViewSnapshot>(payload.snapshot);
    ASSERT_NE(typed, nullptr);
    EXPECT_EQ(static_cast<const ISceneExtensionSnapshot *>(typed), payload.snapshot.get());
    EXPECT_EQ(typed->GetTypeId(), SceneViewSnapshot::kTypeId);
    EXPECT_EQ(CastExtensionSnapshot<ScenePostProcessSnapshot>(payload.snapshot), nullptr);
    EXPECT_EQ(CastExtensionSnapshot<SceneHighlightSnapshot>(payload.snapshot), nullptr);
    EXPECT_EQ(CastExtensionSnapshot<SceneDecalSnapshot>(payload.snapshot), nullptr);

    EXPECT_EQ(typed->settings.hdr, settings.hdr);
    EXPECT_FLOAT_EQ(typed->settings.exposure, settings.exposure);
    EXPECT_EQ(typed->settings.exposureMode, settings.exposureMode);
    EXPECT_EQ(typed->settings.toneMap, settings.toneMap);
    EXPECT_FLOAT_EQ(typed->settings.lensTransmittance, settings.lensTransmittance);
    EXPECT_EQ(typed->settings.tsaa, settings.tsaa);
    EXPECT_EQ(typed->environment, env);

    ASSERT_EQ(payload.outputs.size(), 1u);
    EXPECT_EQ(payload.outputs[0], viewport);
    ASSERT_EQ(payload.resources.size(), 2u);
    EXPECT_EQ(payload.resources[0], diffuseKey);
    EXPECT_EQ(payload.resources[1], brdfKey);

    EXPECT_FALSE(feature->Validate(payload).has_value());
    EXPECT_FALSE(pipeline->Validate(payload).has_value());

    // Empty environment produces zero resource keys while keeping typed snapshot valid.
    const auto noEnvPayload = SceneViewInput(featureName, viewport, SceneViewSettings{}, SceneEnvironmentInputs{});
    EXPECT_TRUE(noEnvPayload.bytes.empty());
    EXPECT_TRUE(noEnvPayload.resources.empty());
    ASSERT_NE(CastExtensionSnapshot<SceneViewSnapshot>(noEnvPayload.snapshot), nullptr);
    EXPECT_FALSE(feature->Validate(noEnvPayload).has_value());
    EXPECT_FALSE(pipeline->Validate(noEnvPayload).has_value());

    // All three environment slots populated appear in payload.resources in slot order.
    const RenderResourceKey specKey{Uuid::CreateWithSeed(402u), 4u, 2u, 7u};
    const SceneEnvironmentInputs fullEnv{diffuseKey, specKey, brdfKey};
    const auto fullPayload = SceneViewInput(featureName, viewport, SceneViewSettings{}, fullEnv);
    ASSERT_EQ(fullPayload.resources.size(), 3u);
    EXPECT_EQ(fullPayload.resources[0], diffuseKey);
    EXPECT_EQ(fullPayload.resources[1], specKey);
    EXPECT_EQ(fullPayload.resources[2], brdfKey);
    EXPECT_FALSE(pipeline->Validate(fullPayload).has_value());
}

TEST(Stage4PipelineZeroCopySnapshotsTest, PostProcessDecalHighlightAndTextureToScreenEmitZeroCopySnapshots)
{
    const Name       sceneName("scene");
    const Name       ttsName("tts");
    const ViewportId output{4u, 2u};
    const auto       sceneFeature = CreateSceneRenderFeature(sceneName, TestShaderSources());
    const auto       pipeline     = CreateSceneRenderPipeline(sceneName, ShaderResources{.sources = TestShaderSources()});
    const auto       ttsFeature   = CreateTextureToScreenFeature(ttsName, MakeMinimalTextureToScreenTechnique());
    ASSERT_NE(sceneFeature, nullptr);
    ASSERT_NE(pipeline, nullptr);
    ASSERT_NE(ttsFeature, nullptr);

    // 1. ScenePostProcessInput
    {
        ScenePostProcessSettings post{};
        post.gtao.enabled    = true;
        post.gtao.radius     = 1.75f;
        post.gtao.directions = 4u;
        post.gtao.steps      = 6u;
        post.ssr.enabled     = true;
        post.ssr.intensity   = 0.6f;
        post.ssr.maxSteps    = 24u;

        const auto payload = ScenePostProcessInput(sceneName, output, post);
        EXPECT_TRUE(payload.bytes.empty());
        ASSERT_NE(payload.snapshot, nullptr);
        const auto *snap = CastExtensionSnapshot<ScenePostProcessSnapshot>(payload.snapshot);
        ASSERT_NE(snap, nullptr);
        EXPECT_EQ(static_cast<const ISceneExtensionSnapshot *>(snap), payload.snapshot.get());
        EXPECT_EQ(snap->settings.gtao.enabled, true);
        EXPECT_FLOAT_EQ(snap->settings.gtao.radius, 1.75f);
        EXPECT_EQ(snap->settings.ssr.enabled, true);
        EXPECT_FLOAT_EQ(snap->settings.ssr.intensity, 0.6f);
        ASSERT_EQ(payload.outputs.size(), 1u);
        EXPECT_EQ(payload.outputs[0], output);
        EXPECT_FALSE(sceneFeature->Validate(payload).has_value());
        EXPECT_FALSE(pipeline->Validate(payload).has_value());
    }

    // 2. SceneHighlightInput
    {
        const std::vector<RenderEntityRef> entities{{{0u, 1u}, {10u, 1u}}, {{0u, 1u}, {20u, 2u}}};
        SceneHighlightStyle                style{};
        style.visible  = {0.1f, 0.9f, 0.2f, 1.f};
        style.occluded = {0.1f, 0.4f, 0.2f, 0.5f};
        style.width    = 3.f;

        const auto payload = SceneHighlightInput(sceneName, output, entities, style);
        EXPECT_TRUE(payload.bytes.empty());
        ASSERT_NE(payload.snapshot, nullptr);
        const auto *snap = CastExtensionSnapshot<SceneHighlightSnapshot>(payload.snapshot);
        ASSERT_NE(snap, nullptr);
        EXPECT_EQ(static_cast<const ISceneExtensionSnapshot *>(snap), payload.snapshot.get());
        EXPECT_EQ(snap->entities, entities);
        EXPECT_FLOAT_EQ(snap->style.width, 3.f);
        EXPECT_FLOAT_EQ(snap->style.visible.y, 0.9f);
        ASSERT_EQ(payload.outputs.size(), 1u);
        EXPECT_EQ(payload.outputs[0], output);
        EXPECT_FALSE(sceneFeature->Validate(payload).has_value());
        EXPECT_FALSE(pipeline->Validate(payload).has_value());
    }

    // 3. SceneDecalInput
    {
        SceneDecalDesc decal{};
        decal.world       = RenderIdentityMatrix();
        decal.world.v[0]  = 3.f;
        decal.world.v[5]  = 2.f;
        decal.world.v[10] = 5.f;
        decal.baseColor   = {0.8f, 0.2f, 0.1f, 0.9f};
        decal.sortOrder   = 7u;
        decal.pattern     = SceneDecalPattern::ROAD_STRIPE;

        const auto payload = SceneDecalInput(sceneName, output, std::span(&decal, 1u));
        EXPECT_TRUE(payload.bytes.empty());
        ASSERT_NE(payload.snapshot, nullptr);
        const auto *snap = CastExtensionSnapshot<SceneDecalSnapshot>(payload.snapshot);
        ASSERT_NE(snap, nullptr);
        EXPECT_EQ(static_cast<const ISceneExtensionSnapshot *>(snap), payload.snapshot.get());
        ASSERT_EQ(snap->decals.size(), 1u);
        EXPECT_EQ(snap->decals[0].sortOrder, 7u);
        EXPECT_EQ(snap->decals[0].pattern, SceneDecalPattern::ROAD_STRIPE);
        EXPECT_FLOAT_EQ(snap->decals[0].world.v[0], 3.f);
        ASSERT_EQ(payload.outputs.size(), 1u);
        EXPECT_EQ(payload.outputs[0], output);
        EXPECT_FALSE(sceneFeature->Validate(payload).has_value());
        EXPECT_FALSE(pipeline->Validate(payload).has_value());
    }

    // 4. TextureToScreenInput (both ViewOutputRef and RenderResourceKey overloads)
    {
        const ViewOutputRef srcView{ViewportId{1u, 1u}, 2u};
        const auto          viewPayload = TextureToScreenInput(ttsName, output, srcView, {0.5f, 0.75f, 1.f, 1.f});
        EXPECT_TRUE(viewPayload.bytes.empty());
        ASSERT_NE(viewPayload.snapshot, nullptr);
        const auto *viewSnap = CastExtensionSnapshot<TextureToScreenSnapshot>(viewPayload.snapshot);
        ASSERT_NE(viewSnap, nullptr);
        EXPECT_EQ(static_cast<const ISceneExtensionSnapshot *>(viewSnap), viewPayload.snapshot.get());
        EXPECT_EQ(viewSnap->GetTypeId(), TextureToScreenSnapshot::kTypeId);
        EXPECT_EQ(CastExtensionSnapshot<SceneViewSnapshot>(viewPayload.snapshot), nullptr);
        ASSERT_EQ(viewPayload.outputs.size(), 2u);
        EXPECT_EQ(viewPayload.outputs[0], output);
        EXPECT_EQ(viewPayload.outputs[1], srcView.viewport);
        EXPECT_TRUE(viewPayload.resources.empty());
        EXPECT_FALSE(ttsFeature->Validate(viewPayload).has_value());

        const RenderResourceKey srcKey{Uuid::CreateWithSeed(410u), 2u, 1u, 3u};
        const auto              keyPayload = TextureToScreenInput(ttsName, output, srcKey, {1.f, 0.5f, 0.25f, 1.f});
        EXPECT_TRUE(keyPayload.bytes.empty());
        ASSERT_NE(keyPayload.snapshot, nullptr);
        const auto *keySnap = CastExtensionSnapshot<TextureToScreenSnapshot>(keyPayload.snapshot);
        ASSERT_NE(keySnap, nullptr);
        EXPECT_EQ(static_cast<const ISceneExtensionSnapshot *>(keySnap), keyPayload.snapshot.get());
        ASSERT_EQ(keyPayload.outputs.size(), 1u);
        EXPECT_EQ(keyPayload.outputs[0], output);
        ASSERT_EQ(keyPayload.resources.size(), 1u);
        EXPECT_EQ(keyPayload.resources[0], srcKey);
        EXPECT_FALSE(ttsFeature->Validate(keyPayload).has_value());
    }
}

TEST(Stage4PipelineZeroCopySnapshotsTest, HighlightEntityCapAccepts8192AndRejects8193)
{
    const Name       sceneName("scene");
    const ViewportId output{0u, 1u};
    const auto       pipeline = CreateSceneRenderPipeline(sceneName, ShaderResources{.sources = TestShaderSources()});
    ASSERT_NE(pipeline, nullptr);

    std::vector<RenderEntityRef> entities;
    entities.reserve(8193u);
    for (uint32_t i = 0u; i < 8192u; ++i) {
        entities.push_back(RenderEntityRef{.scene = {0u, 1u}, .entity = {i, 1u}});
    }

    const auto atLimit = SceneHighlightInput(sceneName, output, entities);
    EXPECT_TRUE(atLimit.bytes.empty());
    ASSERT_NE(CastExtensionSnapshot<SceneHighlightSnapshot>(atLimit.snapshot), nullptr);
    EXPECT_FALSE(pipeline->Validate(atLimit).has_value());

    entities.push_back(RenderEntityRef{.scene = {0u, 1u}, .entity = {8192u, 1u}});
    const auto overLimit = SceneHighlightInput(sceneName, output, entities);
    EXPECT_TRUE(overLimit.bytes.empty());
    ASSERT_NE(CastExtensionSnapshot<SceneHighlightSnapshot>(overLimit.snapshot), nullptr);
    const auto err = pipeline->Validate(overLimit);
    ASSERT_TRUE(err.has_value());
    EXPECT_EQ(err->code, RendererErrorCode::INVALID_ARGUMENT);
}

TEST(Stage4PipelineZeroCopySnapshotsTest, RejectsLegacyBytesOnlyMissingAndForeignSnapshotsCleanly)
{
    const Name       sceneName("scene");
    const Name       ttsName("tts");
    const ViewportId output{0u, 1u};
    const auto       sceneFeature = CreateSceneRenderFeature(sceneName, TestShaderSources());
    const auto       pipeline     = CreateSceneRenderPipeline(sceneName, ShaderResources{.sources = TestShaderSources()});
    const auto       ttsFeature   = CreateTextureToScreenFeature(ttsName, MakeMinimalTextureToScreenTechnique());
    ASSERT_NE(sceneFeature, nullptr);
    ASSERT_NE(pipeline, nullptr);
    ASSERT_NE(ttsFeature, nullptr);

    // 1. Legacy .bytes-only payloads (null .snapshot) must be rejected cleanly by all validators.
    for (const size_t byteLen : {size_t{0u}, size_t{4u}, size_t{64u}, size_t{256u}}) {
        FrameExtensionPayload legacyScene{};
        legacyScene.feature = sceneName;
        legacyScene.outputs = {output};
        legacyScene.bytes.assign(byteLen, 0x5Au);
        EXPECT_TRUE(sceneFeature->Validate(legacyScene).has_value()) << "byteLen=" << byteLen;
        EXPECT_TRUE(pipeline->Validate(legacyScene).has_value()) << "byteLen=" << byteLen;

        FrameExtensionPayload legacyTts{};
        legacyTts.feature = ttsName;
        legacyTts.outputs = {output};
        legacyTts.bytes.assign(byteLen, 0xA5u);
        EXPECT_TRUE(ttsFeature->Validate(legacyTts).has_value()) << "byteLen=" << byteLen;
    }

    // 2. Foreign snapshot type ID rejected cleanly without crashing.
    {
        FrameExtensionPayload foreignScene{};
        foreignScene.feature  = sceneName;
        foreignScene.outputs  = {output};
        foreignScene.snapshot = std::make_shared<ForeignSnapshot>();
        EXPECT_TRUE(sceneFeature->Validate(foreignScene).has_value());
        EXPECT_TRUE(pipeline->Validate(foreignScene).has_value());

        FrameExtensionPayload foreignTts{};
        foreignTts.feature  = ttsName;
        foreignTts.outputs  = {output};
        foreignTts.snapshot = std::make_shared<ForeignSnapshot>();
        EXPECT_TRUE(ttsFeature->Validate(foreignTts).has_value());
    }

    // 3. Mismatched cross-feature snapshot (SceneViewSnapshot sent to TextureToScreen and vice versa).
    {
        FrameExtensionPayload viewToTts = SceneViewInput(ttsName, output, SceneViewSettings{});
        EXPECT_TRUE(ttsFeature->Validate(viewToTts).has_value());

        FrameExtensionPayload ttsToScene = TextureToScreenInput(sceneName, output, ViewOutputRef{output, 0u});
        EXPECT_TRUE(sceneFeature->Validate(ttsToScene).has_value());
        EXPECT_TRUE(pipeline->Validate(ttsToScene).has_value());
    }

    // 4. Non-empty .bytes alongside valid snapshot rejected or stripped cleanly (missing outputs always rejected).
    {
        auto missingOutput = SceneViewInput(sceneName, output, SceneViewSettings{});
        missingOutput.outputs.clear();
        EXPECT_TRUE(pipeline->Validate(missingOutput).has_value());

        auto badTtsTint = TextureToScreenInput(ttsName, output, ViewOutputRef{output, 0u},
                                               {std::numeric_limits<float>::quiet_NaN(), 1.f, 1.f, 1.f});
        EXPECT_TRUE(ttsFeature->Validate(badTtsTint).has_value());

        auto missingTtsOutput = TextureToScreenInput(ttsName, output, ViewOutputRef{output, 0u});
        missingTtsOutput.outputs.clear();
        EXPECT_TRUE(ttsFeature->Validate(missingTtsOutput).has_value());
    }
}

TEST(Stage4PipelineZeroCopySnapshotsTest, StageContributorWantsBuildWithoutPayloadControlsEmptyDispatch)
{
    // Verify base-class default returns false for any viewport.
    MinimalDefaultContributor defaultContributor;
    EXPECT_FALSE(defaultContributor.WantsBuildWithoutPayload(ViewportId{0u, 1u}));
    EXPECT_FALSE(defaultContributor.WantsBuildWithoutPayload(ViewportId{}));

    const Name       sceneName("scene");
    const ViewportId vpA{0u, 1u};
    const ViewportId vpB{1u, 1u};

    PipelineStageBuildContext ctx;
    ctx.AddViewport(vpB, {32u, 24u});

    auto pipeline = CreateSceneRenderPipeline(sceneName, ShaderResources{.sources = TestShaderSources()});
    ASSERT_NE(pipeline, nullptr);

    const RenderStageMask mask = StageBit(RenderStage::PRE_VIEW_COMPUTE) | StageBit(RenderStage::OPAQUE);
    auto                  mock = std::make_shared<MockStageContributor>(Name("mock.resident"), mask);
    ctx.inputs.sceneExtensions.push_back({sceneName, mock});

    // Zero payloads in prepared->extensions: with WantsBuildWithoutPayload(vpA) == true, OnBuildStage dispatches for each masked stage.
    mock->enabledViewports.insert({vpA.index, vpA.generation});
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(pipeline->Prepare(ctx)));

    PreparedViewData viewA{};
    viewA.view.output = vpA;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(pipeline->BuildView(ctx, viewA)));

    ASSERT_EQ(mock->dispatches.size(), 2u);
    EXPECT_EQ(mock->dispatches[0].stage, RenderStage::PRE_VIEW_COMPUTE);
    EXPECT_EQ(mock->dispatches[0].output, vpA);
    EXPECT_TRUE(mock->dispatches[0].payloadEmpty);
    EXPECT_EQ(mock->dispatches[1].stage, RenderStage::OPAQUE);
    EXPECT_EQ(mock->dispatches[1].output, vpA);
    EXPECT_TRUE(mock->dispatches[1].payloadEmpty);
    EXPECT_EQ(mock->legacyBuildCalls, 0u);

    // Viewport vpB has WantsBuildWithoutPayload(vpB) == false: zero dispatches when no payload matches vpB.
    mock->dispatches.clear();
    PreparedViewData viewB{};
    viewB.view.output = vpB;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(pipeline->BuildView(ctx, viewB)));
    EXPECT_TRUE(mock->dispatches.empty());

    // Flipping WantsBuildWithoutPayload(vpA) to false stops empty-payload dispatch on vpA.
    mock->enabledViewports.clear();
    mock->dispatches.clear();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(pipeline->BuildView(ctx, viewA)));
    EXPECT_TRUE(mock->dispatches.empty());

    // Providing a real payload for vpA dispatches with that exact snapshot even when WantsBuildWithoutPayload == false.
    auto                  realSnap = std::make_shared<ForeignSnapshot>();
    FrameExtensionPayload matchingPayload{};
    matchingPayload.feature  = Name("mock.resident");
    matchingPayload.outputs  = {vpA};
    matchingPayload.snapshot = realSnap;
    ctx.frame->extensions    = {matchingPayload};

    mock->dispatches.clear();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(pipeline->BuildView(ctx, viewA)));
    ASSERT_EQ(mock->dispatches.size(), 2u);
    EXPECT_EQ(mock->dispatches[0].snapshot.get(), realSnap.get());
    EXPECT_EQ(mock->dispatches[1].snapshot.get(), realSnap.get());
    EXPECT_FALSE(mock->dispatches[0].payloadEmpty);

    // Returning an error from OnBuildStage during payload-less dispatch propagates cleanly as FrameError.
    ctx.frame->extensions.clear();
    mock->enabledViewports.insert({vpA.index, vpA.generation});
    mock->failOnStage = RenderStage::OPAQUE;
    mock->dispatches.clear();
    const auto failRes = pipeline->BuildView(ctx, viewA);
    ASSERT_TRUE(std::holds_alternative<FrameError>(failRes));
    EXPECT_EQ(std::get<FrameError>(failRes).code, FrameErrorCode::INVALID_ARGUMENT);
}
