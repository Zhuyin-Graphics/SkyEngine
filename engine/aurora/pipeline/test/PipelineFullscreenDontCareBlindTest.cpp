//
// Blind TDD tests for Aurora pipeline fullscreen LoadOp::DONT_CARE & fullCoverage adoption.
//

#include "GpuOcclusionSystem.h"
#include "SceneBloomRenderer.h"
#include "SceneEnvironmentPass.h"
#include "SceneEnvironmentRenderer.h"
#include "SceneGiPass.h"
#include "SceneGiRenderer.h"
#include "SceneHighlightRenderer.h"
#include "ScenePostProcessRenderer.h"
#include "SceneTransparentRenderer.h"
#include "SceneTsaaRenderer.h"
#include "SceneVctRenderer.h"
#include "ShaderArtifactTestHelper.h"
#include "ShaderSourcesFixture.h"
#include "TextureToScreenPass.h"
#include "stages/PostProcessStage.h"

#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/pipeline/SceneBloom.h>
#include <aurora/pipeline/SceneGi.h>
#include <aurora/pipeline/SceneHighlight.h>
#include <aurora/pipeline/SceneMedium.h>
#include <aurora/pipeline/ScenePostProcess.h>
#include <aurora/pipeline/SceneRenderFeature.h>
#include <aurora/pipeline/SceneTsaa.h>
#include <aurora/pipeline/TextureToScreenFeature.h>
#include <aurora/renderer/ISceneGeometryResolver.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/platform/Platform.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {
    struct MockShaderRecord {
        std::shared_ptr<ShaderReflection>     reflection;
        std::shared_ptr<ShaderParameterTable> parameters;
    };

    class EmptySceneGeometryResolver final : public ISceneGeometryResolver {
    public:
        SceneGeometryResult Resolve(std::span<const PreparedDrawPacket>) const override
        {
            return std::vector<ResolvedSceneGeometry>{};
        }
    };

    class PipelineFullscreenBuildContext final : public FrameGraphBuildContext {
        class PrepareAdapter final : public FrameFeaturePrepareContext {
        public:
            explicit PrepareAdapter(PipelineFullscreenBuildContext &o) : owner(o)
            {
            }
            RendererInfo GetRendererInfo() const override
            {
                return owner.info;
            }
            const FrameBuildInputs &GetInputs() const override
            {
                return owner.inputs;
            }
            std::variant<FrameError, ShaderHandle> CreateShader(const RenderTechniqueData &data) override
            {
                return owner.CreateShader(data);
            }
            FrameOperationResult DestroyShader(ShaderHandle handle) override
            {
                return owner.DestroyShader(handle);
            }
            std::shared_ptr<const ShaderReflection> GetShaderReflection(ShaderHandle handle) const noexcept override
            {
                return owner.GetShaderReflection(handle);
            }
            std::shared_ptr<const ShaderParameterTable> GetShaderParameterTable(ShaderHandle handle) const noexcept override
            {
                return owner.GetShaderParameterTable(handle);
            }

        private:
            PipelineFullscreenBuildContext &owner;
        };

    public:
        PipelineFullscreenBuildContext()
        {
            inputs.prepared = frame;
            inputs.slot     = {0, 1};
            target.output   = {{0, 1}, 1, {64, 48}, PixelFormat::RGBA8_UNORM};
            target.color    = {1, 1};
        }

        operator FrameFeaturePrepareContext &() noexcept
        {
            return prepareAdapter;
        }

        const FrameBuildInputs &GetInputs() const override
        {
            return inputs;
        }

        BackendCapabilities GetBackendCapabilities() const noexcept override
        {
            return caps;
        }

        std::optional<Image::Descriptor> GetImageDescriptor(GraphImageHandle image) const noexcept override
        {
            const auto it = imageDescs.find(image.index);
            return it == imageDescs.end() ? std::optional<Image::Descriptor>{} : std::optional{it->second};
        }

        bool IsTransientImage(GraphImageHandle image) const noexcept override
        {
            return transientImages.contains(image.index);
        }

        std::optional<FrameRenderTarget> GetOutput(ViewportId id) const override
        {
            return id == target.output.viewport ? std::optional{target} : std::nullopt;
        }

        std::optional<GraphImageHandle> ResolveViewOutput(ViewOutputRef) const override
        {
            return resolvedViewOutput;
        }

        std::optional<GraphImageHandle> ResolveImage(const RenderResourceKey &) const override
        {
            return resolvedImage;
        }

        std::variant<FrameError, ShaderHandle> CreateShader(const RenderTechniqueData &data) override
        {
            auto        table = std::make_shared<ShaderParameterTable>();
            std::string error;
            if (!BuildShaderParameterTable(data.reflection, 1, {}, *table, error))
                return FrameError{FrameErrorCode::COMPILE_FAILED, std::move(error)};
            const ShaderHandle handle{nextShaderId++, 1u};
            shaders.emplace(handle.index, MockShaderRecord{std::make_shared<ShaderReflection>(data.reflection), std::move(table)});
            return handle;
        }

        FrameOperationResult DestroyShader(ShaderHandle handle) override
        {
            shaders.erase(handle.index);
            return FrameOperationComplete{};
        }

        std::shared_ptr<const ShaderReflection> GetShaderReflection(ShaderHandle handle) const noexcept override
        {
            const auto it = shaders.find(handle.index);
            return it == shaders.end() ? nullptr : it->second.reflection;
        }

        std::shared_ptr<const ShaderParameterTable> GetShaderParameterTable(ShaderHandle handle) const noexcept override
        {
            const auto it = shaders.find(handle.index);
            return it == shaders.end() ? nullptr : it->second.parameters;
        }

        std::variant<FrameError, SamplerHandle> CreateSampler(const Sampler::Descriptor &) override
        {
            return SamplerHandle{nextHandle++, 1u};
        }

        std::variant<FrameError, RasterBufferRange> Upload(std::span<const std::byte> bytes, BufferUsageFlags, uint64_t = 0) override
        {
            return RasterBufferRange{{graphId, nextHandle++}, 0, bytes.size()};
        }

        std::variant<FrameError, RasterUniformBinding>
        WriteUniform(uint32_t set, uint32_t binding, std::span<const std::byte> bytes, ShaderResourceType) override
        {
            return RasterUniformBinding{set, binding, {{graphId, nextHandle++}, 0, bytes.size()}, 0};
        }

        uint64_t GetGraphId() const noexcept override
        {
            return graphId;
        }

        std::variant<FrameError, GraphBufferHandle> CreateBuffer(const Buffer::Descriptor &) override
        {
            return GraphBufferHandle{graphId, nextHandle++};
        }

        std::variant<FrameError, GraphImageHandle> CreateImage(const Image::Descriptor &desc) override
        {
            const uint32_t id = nextHandle++;
            imageDescs[id]    = desc;
            transientImages.insert(id);
            return GraphImageHandle{graphId, id};
        }

        FrameOperationResult CollectImageStatistics(FrameImageStatisticsRequest request) override
        {
            statistics.push_back(std::move(request));
            return FrameOperationComplete{};
        }

        std::variant<FrameError, FramePersistentImage> CreatePersistentImage(const Image::Descriptor &desc) override
        {
            persistentImageDescs.push_back(desc);
            return FramePersistentImage{};
        }

        std::variant<FrameError, FrameImportedImage> ImportPersistentImage(const FramePersistentImage &, ImageLayout) override
        {
            return FrameImportedImage{{graphId, nextHandle++}, importPersistentImagesInitialized};
        }

        std::variant<FrameError, FramePersistentBuffer> CreatePersistentBuffer(const Buffer::Descriptor &desc) override
        {
            persistentBufferDescs.push_back(desc);
            return FramePersistentBuffer{};
        }

        std::variant<FrameError, FrameImportedBuffer> ImportPersistentBuffer(const FramePersistentBuffer &, CopyBufferState) override
        {
            return FrameImportedBuffer{{graphId, nextHandle++}, importPersistentBuffersInitialized};
        }

        FrameOperationResult Copy(BufferCopyPass) override
        {
            ++bufferCopies;
            return FrameOperationComplete{};
        }

        FrameOperationResult Copy(BufferImageCopyPass) override
        {
            return FrameOperationComplete{};
        }

        FrameOperationResult ClearImage(ClearImagePass pass) override
        {
            clearPasses.push_back(std::move(pass));
            return FrameOperationComplete{};
        }

        FrameOperationResult Export(GraphBufferExport) override
        {
            return FrameOperationComplete{};
        }

        FrameOperationResult Export(GraphImageHandle image) override
        {
            exportedImages.push_back(image);
            return FrameOperationComplete{};
        }

        FrameOperationResult Raster(FrameRasterPass pass) override
        {
            rasterPasses.push_back(std::move(pass));
            return FrameOperationComplete{};
        }

        FrameOperationResult Compute(FrameComputePass pass) override
        {
            computePasses.push_back(std::move(pass));
            return FrameOperationComplete{};
        }

        void ClearRecordedPasses()
        {
            rasterPasses.clear();
            computePasses.clear();
            clearPasses.clear();
            exportedImages.clear();
            statistics.clear();
        }

        PrepareAdapter                                  prepareAdapter{*this};
        std::shared_ptr<PreparedFrame>                  frame = std::make_shared<PreparedFrame>();
        FrameBuildInputs                                inputs;
        FrameRenderTarget                               target;
        RendererInfo                                    info{.backend = API::VULKAN, .inflightFrames = 2, .prepareWorkers = 1, .encodeWorkers = 1};
        BackendCapabilities                             caps;
        uint64_t                                        graphId                            = 1u;
        uint32_t                                        nextHandle                         = 10u;
        uint32_t                                        nextShaderId                       = 1u;
        bool                                            importPersistentImagesInitialized  = false;
        bool                                            importPersistentBuffersInitialized = false;
        std::optional<GraphImageHandle>                 resolvedViewOutput;
        std::optional<GraphImageHandle>                 resolvedImage;
        std::unordered_map<uint32_t, MockShaderRecord>  shaders;
        std::unordered_map<uint32_t, Image::Descriptor> imageDescs;
        std::unordered_set<uint32_t>                    transientImages;
        std::vector<Image::Descriptor>                  persistentImageDescs;
        std::vector<Buffer::Descriptor>                 persistentBufferDescs;
        std::vector<FrameRasterPass>                    rasterPasses;
        std::vector<FrameComputePass>                   computePasses;
        std::vector<ClearImagePass>                     clearPasses;
        std::vector<GraphImageHandle>                   exportedImages;
        std::vector<FrameImageStatisticsRequest>        statistics;
        uint32_t                                        bufferCopies = 0u;
    };

    RenderTechniqueData MakeTextureToScreenTechniqueWithReflection()
    {
        static const std::array<uint8_t, 20> kMinimalSpirv = {3u, 2u, 35u, 7u, 0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
        RenderTechniqueData                  prog;
        prog.backend = API::VULKAN;
        prog.vertex =
            test::MakeTestShaderArtifact(ShaderTarget::SPIRV, ShaderStageFlagBit::VS, kMinimalSpirv, "VSMain", {}, "blind/TextureToScreen.slang");
        prog.fragment =
            test::MakeTestShaderArtifact(ShaderTarget::SPIRV, ShaderStageFlagBit::FS, kMinimalSpirv, "FSMain", {}, "blind/TextureToScreen.slang");

        ShaderReflection schema = shared::GetTextureToScreenPassReflection();
        schema.kind             = ShaderReflectionKind::PROGRAM;
        schema.bindingModel     = ShaderBindingModel::VULKAN_DESCRIPTORS;
        schema.complete         = true;
        schema.stages           = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
        for (auto &resource : schema.resources) {
            resource.stages           = ShaderStageFlagBit::FS;
            resource.declarationOwner = "blind/TextureToScreen";
            schema.nativeBindings.push_back({resource.set, resource.binding, ShaderStageFlagBit::FS, resource.binding,
                                             ShaderNativeCategory::DESCRIPTOR, resource.set, resource.count});
        }
        schema.declarations   = schema.resources;
        schema.declaredBlocks = schema.blocks;
        prog.reflection       = std::move(schema);
        return prog;
    }

    std::vector<const FrameRasterPass *> FindPassesByLabel(const std::vector<FrameRasterPass> &passes, std::string_view label)
    {
        std::vector<const FrameRasterPass *> matches;
        for (const auto &pass : passes) {
            if (pass.profileLabel == label)
                matches.push_back(&pass);
        }
        return matches;
    }

    void ExpectFullscreenDontCarePass(const FrameRasterPass &pass, const char *contextLabel)
    {
        SCOPED_TRACE(contextLabel);
        EXPECT_TRUE(pass.fullCoverage);
        ASSERT_EQ(pass.draws.size(), 1u);
        EXPECT_EQ(pass.draws[0].command.vertexCount, 3u);
        EXPECT_EQ(pass.draws[0].command.instanceCount, 1u);
        EXPECT_FALSE(pass.draws[0].blend.blendEn);
        EXPECT_FALSE(pass.draws[0].depth.test);
        if (!pass.colors.empty()) {
            for (size_t i = 0; i < pass.colors.size(); ++i) {
                SCOPED_TRACE(i);
                EXPECT_EQ(pass.colors[i].load, LoadOp::DONT_CARE);
                EXPECT_EQ(pass.colors[i].store, StoreOp::STORE);
            }
        } else {
            EXPECT_EQ(pass.load, LoadOp::DONT_CARE);
            EXPECT_EQ(pass.store, StoreOp::STORE);
        }
    }

    class PipelineFullscreenDontCareTest : public testing::Test {
    protected:
        void SetUp() override
        {
            static ShaderCompilerSlang sharedCompiler;
            previousCompiler = ShaderCompilerFactory::Get().GetCompiler();
            ShaderCompilerFactory::Get().Register(&sharedCompiler);
            sources = TestShaderSources();
            ASSERT_NE(sources, nullptr);
            shaders.mode    = ShaderResourceMode::DEVELOPMENT;
            shaders.sources = sources;

            view.id                  = {0, 1};
            view.view.scene          = {0, 1};
            view.view.output         = ctx.target.output.viewport;
            view.view.view           = RenderIdentityMatrix();
            view.view.projection     = RenderIdentityMatrix();
            view.view.cameraPosition = {0.f, 2.f, 5.f};
            view.view.depthMode      = RenderDepthMode::REVERSE;
        }

        void TearDown() override
        {
            ShaderCompilerFactory::Get().Register(previousCompiler);
        }

        IShaderCompiler                  *previousCompiler = nullptr;
        std::shared_ptr<ShaderFileSystem> sources;
        ShaderResources                   shaders;
        PipelineFullscreenBuildContext    ctx;
        PreparedViewData                  view;
    };
} // namespace

TEST_F(PipelineFullscreenDontCareTest, SceneTsaaRendererEmitsDontCareAndFullCoverageOnResolveStatisticsDebugAndSharpen)
{
    SceneTsaaRenderer renderer;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(renderer.Prepare(ctx, shaders)));

    // Frame 1: resolve (MRT 2 color outputs) + statistics + debug.
    {
        ctx.frame->packetSequence = 1u;
        SceneTsaaSettings settings;
        settings.mode       = SceneTsaaMode::TSAA;
        settings.statistics = true;
        settings.debug      = SceneTsaaDebug::MOTION;
        settings.sharpen    = 0.f;

        auto began = renderer.Begin(ctx, view, ctx.target, settings, PixelFormat::RGBA16_SFLOAT, RenderExposureMode::RELATIVE_STOPS);
        ASSERT_TRUE(std::holds_alternative<SceneTsaaRenderer::Session>(began))
            << (std::holds_alternative<FrameError>(began) ? std::get<FrameError>(began).message : "");
        auto session   = std::get<SceneTsaaRenderer::Session>(std::move(began));
        session.motion = {1, 90};

        ctx.ClearRecordedPasses();
        const auto resolved = renderer.Resolve(ctx, session, {1, 91}, {1, 92}, {1, 93}, false, false);
        ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(resolved))
            << (std::holds_alternative<FrameError>(resolved) ? std::get<FrameError>(resolved).message : "");

        const auto resolvePasses = FindPassesByLabel(ctx.rasterPasses, "scene.tsaa.resolve");
        ASSERT_EQ(resolvePasses.size(), 1u);
        ASSERT_EQ(resolvePasses[0]->colors.size(), 2u);
        ExpectFullscreenDontCarePass(*resolvePasses[0], "scene.tsaa.resolve (frame 1)");

        const auto statsPasses = FindPassesByLabel(ctx.rasterPasses, "scene.tsaa.statistics");
        ASSERT_EQ(statsPasses.size(), 1u);
        ExpectFullscreenDontCarePass(*statsPasses[0], "scene.tsaa.statistics");

        const auto debugPasses = FindPassesByLabel(ctx.rasterPasses, "scene.tsaa.debug");
        ASSERT_EQ(debugPasses.size(), 1u);
        ExpectFullscreenDontCarePass(*debugPasses[0], "scene.tsaa.debug");

        renderer.OnFrameSubmitted(1u);
    }

    // Frame 2: resolve (with valid accepted history) + sharpen.
    {
        ctx.importPersistentImagesInitialized = true;
        ctx.frame->packetSequence             = 2u;
        SceneTsaaSettings settings;
        settings.mode       = SceneTsaaMode::TSAA;
        settings.statistics = false;
        settings.debug      = SceneTsaaDebug::COMPOSITE;
        settings.sharpen    = 0.35f;

        auto began = renderer.Begin(ctx, view, ctx.target, settings, PixelFormat::RGBA16_SFLOAT, RenderExposureMode::RELATIVE_STOPS);
        ASSERT_TRUE(std::holds_alternative<SceneTsaaRenderer::Session>(began))
            << (std::holds_alternative<FrameError>(began) ? std::get<FrameError>(began).message : "");
        auto session   = std::get<SceneTsaaRenderer::Session>(std::move(began));
        session.motion = {1, 94};

        ctx.ClearRecordedPasses();
        const auto resolved = renderer.Resolve(ctx, session, {1, 95}, {1, 96}, {1, 97}, false, false);
        ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(resolved))
            << (std::holds_alternative<FrameError>(resolved) ? std::get<FrameError>(resolved).message : "");

        const auto resolvePasses = FindPassesByLabel(ctx.rasterPasses, "scene.tsaa.resolve");
        ASSERT_EQ(resolvePasses.size(), 1u);
        ASSERT_EQ(resolvePasses[0]->colors.size(), 2u);
        ExpectFullscreenDontCarePass(*resolvePasses[0], "scene.tsaa.resolve (frame 2)");

        const auto sharpenPasses = FindPassesByLabel(ctx.rasterPasses, "scene.tsaa.sharpen");
        ASSERT_EQ(sharpenPasses.size(), 1u);
        ExpectFullscreenDontCarePass(*sharpenPasses[0], "scene.tsaa.sharpen");

        renderer.OnFrameSubmitted(2u);
    }

    // Frame 3: detachDisplayOutput forces sharpen blit even when sharpen == 0.
    {
        ctx.frame->packetSequence = 3u;
        SceneTsaaSettings settings;
        settings.mode       = SceneTsaaMode::TSAA;
        settings.statistics = false;
        settings.debug      = SceneTsaaDebug::COMPOSITE;
        settings.sharpen    = 0.f;

        auto began = renderer.Begin(ctx, view, ctx.target, settings, PixelFormat::RGBA16_SFLOAT, RenderExposureMode::RELATIVE_STOPS);
        ASSERT_TRUE(std::holds_alternative<SceneTsaaRenderer::Session>(began));
        auto session   = std::get<SceneTsaaRenderer::Session>(std::move(began));
        session.motion = {1, 98};

        ctx.ClearRecordedPasses();
        const auto resolved = renderer.Resolve(ctx, session, {1, 99}, {1, 100}, {1, 101}, false, true);
        ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(resolved));

        const auto sharpenPasses = FindPassesByLabel(ctx.rasterPasses, "scene.tsaa.sharpen");
        ASSERT_EQ(sharpenPasses.size(), 1u);
        ExpectFullscreenDontCarePass(*sharpenPasses[0], "scene.tsaa.sharpen (detach)");
    }
}

TEST_F(PipelineFullscreenDontCareTest, SceneBloomRendererEmitsDontCareAndFullCoverageAcrossAllPasses)
{
    SceneBloomRenderer renderer;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(renderer.Prepare(ctx, shaders)));

    // FP16 path with full mip chain + anamorphic streaks returns half-res bloom without scene.bloom.composite.
    {
        SceneBloomSettings settings;
        settings.enabled         = true;
        settings.intensity       = 0.4f;
        settings.anamorphicRatio = 0.5f;

        ctx.ClearRecordedPasses();
        const auto out = renderer.Apply(ctx, {1, 50}, {64, 64}, settings, 0.f);
        ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(out))
            << (std::holds_alternative<FrameError>(out) ? std::get<FrameError>(out).message : "");
        const auto bloomHandle = std::get<GraphImageHandle>(out);
        EXPECT_NE(bloomHandle.graph, 0u);
        const auto bloomDesc = ctx.GetImageDescriptor(bloomHandle);
        ASSERT_TRUE(bloomDesc.has_value());
        EXPECT_EQ(bloomDesc->format, PixelFormat::RGBA16_SFLOAT);
        EXPECT_EQ(bloomDesc->extent.width, 32u);
        EXPECT_EQ(bloomDesc->extent.height, 32u);

        EXPECT_EQ(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.prefilter").size(), 1u);
        EXPECT_GE(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.downsample").size(), 1u);
        EXPECT_GE(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.upsample").size(), 1u);
        EXPECT_EQ(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.anamorphic.blur0").size(), 1u);
        EXPECT_EQ(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.anamorphic.blur1").size(), 1u);
        EXPECT_EQ(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.anamorphic.combine").size(), 1u);
        EXPECT_TRUE(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.composite").empty());
        for (const auto &pass : ctx.rasterPasses) {
            ExpectFullscreenDontCarePass(pass, pass.profileLabel.c_str());
        }
    }

    // Isotropic FP16 path without anamorphic streaks returns half-res bloom and emits no scene.bloom.composite.
    {
        SceneBloomSettings settings;
        settings.enabled         = true;
        settings.intensity       = 0.25f;
        settings.anamorphicRatio = 0.f;

        ctx.ClearRecordedPasses();
        const auto out = renderer.Apply(ctx, {1, 51}, {32, 32}, settings, 0.5f);
        ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(out))
            << (std::holds_alternative<FrameError>(out) ? std::get<FrameError>(out).message : "");
        const auto bloomHandle = std::get<GraphImageHandle>(out);
        EXPECT_NE(bloomHandle.graph, 0u);
        const auto bloomDesc = ctx.GetImageDescriptor(bloomHandle);
        ASSERT_TRUE(bloomDesc.has_value());
        EXPECT_EQ(bloomDesc->format, PixelFormat::RGBA16_SFLOAT);
        EXPECT_EQ(bloomDesc->extent.width, 16u);
        EXPECT_EQ(bloomDesc->extent.height, 16u);

        EXPECT_EQ(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.prefilter").size(), 1u);
        EXPECT_TRUE(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.composite").empty());
        for (const auto &pass : ctx.rasterPasses) {
            ExpectFullscreenDontCarePass(pass, pass.profileLabel.c_str());
        }
    }
}

TEST_F(PipelineFullscreenDontCareTest, PostProcessStageToneMapEmitsDontCareAndFullCoverage)
{
    PostProcessStage   stage;
    GpuOcclusionSystem occlusion;
    ASSERT_TRUE(
        std::holds_alternative<FrameOperationComplete>(stage.Prepare(ctx, shaders, PostProcessStage::Requirements{.hdr = true, .bloom = true})));

    SceneBlackboard blackboard;
    blackboard.hdr                        = true;
    blackboard.extent                     = ctx.target.output.extent;
    blackboard.target                     = ctx.target;
    blackboard.color                      = {1, 60};
    blackboard.viewSettings.bloom.enabled = false;
    blackboard.postSettings.ssr.enabled   = false;

    ctx.ClearRecordedPasses();
    const auto res = stage.BuildPostProcessAndToneMap(ctx, view, occlusion, blackboard);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(res))
        << (std::holds_alternative<FrameError>(res) ? std::get<FrameError>(res).message : "");

    const auto toneMapPasses = FindPassesByLabel(ctx.rasterPasses, "scene.tonemap");
    ASSERT_EQ(toneMapPasses.size(), 1u);
    EXPECT_EQ(toneMapPasses[0]->color, ctx.target.color);
    ExpectFullscreenDontCarePass(*toneMapPasses[0], "scene.tonemap");
    EXPECT_TRUE(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.composite").empty());
    EXPECT_TRUE(std::ranges::any_of(ctx.clearPasses, [](const auto &c) { return c.profileLabel == "scene.tonemap.bloom.fallback"; }));

    // Merged bloom + ToneMap path runs bloom mips and composites inside single-pass scene.tonemap.
    blackboard.color                        = {1, 61};
    blackboard.viewSettings.bloom.enabled   = true;
    blackboard.viewSettings.bloom.intensity = 0.35f;
    ctx.ClearRecordedPasses();
    const auto mergedRes = stage.BuildPostProcessAndToneMap(ctx, view, occlusion, blackboard);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mergedRes))
        << (std::holds_alternative<FrameError>(mergedRes) ? std::get<FrameError>(mergedRes).message : "");
    EXPECT_TRUE(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.composite").empty());
    const auto mergedToneMap = FindPassesByLabel(ctx.rasterPasses, "scene.tonemap");
    ASSERT_EQ(mergedToneMap.size(), 1u);
    ExpectFullscreenDontCarePass(*mergedToneMap[0], "scene.tonemap (bloom merged)");
}

TEST_F(PipelineFullscreenDontCareTest, ScenePostProcessRendererGtaoAndSsrEmitDontCareAndFullCoverage)
{
    ScenePostProcessRenderer postProcess;
    GpuOcclusionSystem       occlusion;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
        postProcess.Prepare(ctx, shaders, ScenePostProcessRenderer::Requirements{.gtao = true, .ssr = true})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(occlusion.Prepare(ctx, shaders, GpuOcclusionSystem::Requirements{.hiZ = true})));

    SceneBlackboard blackboard;
    blackboard.extent = {64, 48};

    // GTAO + GTAO composite.
    {
        SceneGtaoSettings gtao;
        gtao.enabled = true;

        ctx.ClearRecordedPasses();
        const auto out = postProcess.RenderGtao(ctx, {1, 70}, {1, 71}, {64, 48}, PixelFormat::RGBA16_SFLOAT, RenderIdentityMatrix(),
                                                RenderDepthMode::REVERSE, gtao);
        ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(out))
            << (std::holds_alternative<FrameError>(out) ? std::get<FrameError>(out).message : "");

        const auto gtaoPasses = FindPassesByLabel(ctx.rasterPasses, "scene.gtao");
        ASSERT_EQ(gtaoPasses.size(), 1u);
        ExpectFullscreenDontCarePass(*gtaoPasses[0], "scene.gtao");

        const auto compPasses = FindPassesByLabel(ctx.rasterPasses, "scene.gtao.composite");
        ASSERT_EQ(compPasses.size(), 1u);
        ExpectFullscreenDontCarePass(*compPasses[0], "scene.gtao.composite");
    }

    // Hi-Z SSR.
    {
        SceneSsrSettings ssr;
        ssr.enabled = true;

        ctx.ClearRecordedPasses();
        const auto out = postProcess.RenderSsr(ctx, occlusion, blackboard, {1, 72}, {1, 73}, {64, 48}, PixelFormat::RGBA16_SFLOAT,
                                               RenderIdentityMatrix(), {0.f, 2.f, 5.f}, RenderDepthMode::REVERSE, ssr);
        ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(out))
            << (std::holds_alternative<FrameError>(out) ? std::get<FrameError>(out).message : "");

        EXPECT_FALSE(ctx.computePasses.empty());
        const auto ssrPasses = FindPassesByLabel(ctx.rasterPasses, "scene.ssr");
        ASSERT_EQ(ssrPasses.size(), 1u);
        ExpectFullscreenDontCarePass(*ssrPasses[0], "scene.ssr");
    }
}

TEST_F(PipelineFullscreenDontCareTest, SceneTransparentRendererCopySceneColorEmitsDontCareAndFullCoverage)
{
    SceneTransparentRenderer renderer;
    renderer.PrepareSceneCopy(ctx, shaders);

    for (const PixelFormat srcFormat : {PixelFormat::RGBA16_SFLOAT, PixelFormat::RGBA32_SFLOAT}) {
        SCOPED_TRACE(static_cast<uint32_t>(srcFormat));
        ctx.ClearRecordedPasses();
        const auto copied = renderer.CopySceneColor(ctx, {1, 80}, {64, 48}, srcFormat);
        ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(copied))
            << (std::holds_alternative<FrameError>(copied) ? std::get<FrameError>(copied).message : "");

        const auto copyPasses = FindPassesByLabel(ctx.rasterPasses, "scene.color.copy");
        ASSERT_EQ(copyPasses.size(), 1u);
        ExpectFullscreenDontCarePass(*copyPasses[0], "scene.color.copy");
    }
}

TEST_F(PipelineFullscreenDontCareTest, TextureToScreenFeatureEmitsDontCareAndFullCoverage)
{
    const Name ttsName("blind.tts");
    const auto feature = CreateTextureToScreenFeature(ttsName, MakeTextureToScreenTechniqueWithReflection());
    ASSERT_NE(feature, nullptr);

    // ViewOutputRef source path.
    {
        ctx.resolvedViewOutput = GraphImageHandle{1, 120};
        ctx.ClearRecordedPasses();
        const auto payload = TextureToScreenInput(ttsName, ctx.target.output.viewport, ViewOutputRef{{1, 1}, 0u}, {1.f, 0.9f, 0.8f, 1.f});
        const auto res     = feature->BuildFrame(ctx, payload);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(res))
            << (std::holds_alternative<FrameError>(res) ? std::get<FrameError>(res).message : "");

        ASSERT_EQ(ctx.rasterPasses.size(), 1u);
        EXPECT_EQ(ctx.rasterPasses[0].color, ctx.target.color);
        ExpectFullscreenDontCarePass(ctx.rasterPasses[0], "TextureToScreen (ViewOutputRef)");
        ASSERT_EQ(ctx.exportedImages.size(), 1u);
        EXPECT_EQ(ctx.exportedImages[0], ctx.target.color);
    }

    // RenderResourceKey source path.
    {
        ctx.resolvedImage = GraphImageHandle{1, 121};
        ctx.ClearRecordedPasses();
        const auto payload = TextureToScreenInput(ttsName, ctx.target.output.viewport, RenderResourceKey{Uuid::Create(), 1u});
        const auto res     = feature->BuildFrame(ctx, payload);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(res))
            << (std::holds_alternative<FrameError>(res) ? std::get<FrameError>(res).message : "");

        ASSERT_EQ(ctx.rasterPasses.size(), 1u);
        EXPECT_EQ(ctx.rasterPasses[0].color, ctx.target.color);
        ExpectFullscreenDontCarePass(ctx.rasterPasses[0], "TextureToScreen (RenderResourceKey)");
    }
}

TEST_F(PipelineFullscreenDontCareTest, SceneEnvironmentRendererLookupsAndDynamicSkyEmitDontCareAndFullCoverage)
{
    SceneEnvironmentQuality quality;
    quality.transmittanceExtent       = {8, 4};
    quality.atmosphereIncidentExtent  = {4, 4};
    quality.cloudOpticalDepthExtent   = {8, 8};
    quality.cloudScatteringExtent     = {4, 4};
    quality.skyExtent                 = {16, 8};
    quality.diffuseExtent             = {8, 4};
    quality.brdfExtent                = {8, 8};
    quality.specularMipLevels         = 3;
    quality.transmittanceSamples      = 4;
    quality.atmosphereIncidentSamples = 4;
    quality.diffuseSamples            = 4;
    quality.specularSamples           = 4;
    quality.brdfSamples               = 4;
    ASSERT_FALSE(ValidateSceneEnvironmentQuality(quality).has_value());

    SceneEnvironmentRenderer renderer(quality);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(renderer.Prepare(ctx, shaders, true, false, true, true)));

    // Inactive medium uses ClearImagePass fallback and emits zero fullscreen raster passes.
    {
        ctx.ClearRecordedPasses();
        const auto inactive = renderer.BuildLightingResources(ctx, std::nullopt);
        ASSERT_TRUE(std::holds_alternative<SceneMediumLightingResources>(inactive));
        EXPECT_TRUE(ctx.rasterPasses.empty());
        EXPECT_EQ(ctx.clearPasses.size(), 4u);
    }

    // Active physical atmosphere + cloud medium emits 4 fullscreen lookup passes with LoadOp::DONT_CARE.
    SceneHeightFog medium;
    medium.volume.steps                        = 8;
    medium.volume.cachedLighting               = true;
    medium.volume.atmosphereMultipleScattering = true;
    medium.volume.rayleigh                     = {5.8e-6f, 13.5e-6f, 33.1e-6f};
    medium.volume.cloudCoverage                = 0.5f;
    medium.volume.cloudExtinction              = 0.002f;
    medium.volume.cloudMultipleScattering      = true;
    medium.volume.sunRadiance                  = {10.f, 10.f, 10.f};
    medium.volume.groundAlbedo                 = {0.2f, 0.2f, 0.2f};

    ctx.ClearRecordedPasses();
    const auto lightingRes = renderer.BuildLightingResources(ctx, medium);
    ASSERT_TRUE(std::holds_alternative<SceneMediumLightingResources>(lightingRes))
        << (std::holds_alternative<FrameError>(lightingRes) ? std::get<FrameError>(lightingRes).message : "");
    const auto lighting = std::get<SceneMediumLightingResources>(lightingRes);

    for (const char *label :
         {"scene.atmosphere.transmittance", "scene.atmosphere.multiple-scattering", "scene.cloud.optical-depth", "scene.cloud.scattering"}) {
        const auto passes = FindPassesByLabel(ctx.rasterPasses, label);
        ASSERT_EQ(passes.size(), 1u) << label;
        ExpectFullscreenDontCarePass(*passes[0], label);
    }

    // Dynamic sky environment emits radiance, diffuse, specular mips, and BRDF LUT.
    ctx.ClearRecordedPasses();
    SceneViewSettings viewSettings;
    viewSettings.environmentEnabled = 1;
    PassResourceBindings envBindings(shared::GetSceneEnvironmentPassReflection());
    const auto           built = renderer.Build(ctx, view, SceneEnvironmentInputs{}, viewSettings, medium, lighting, envBindings);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(built))
        << (std::holds_alternative<FrameError>(built) ? std::get<FrameError>(built).message : "");

    const auto radiancePasses = FindPassesByLabel(ctx.rasterPasses, "scene.sky.radiance");
    ASSERT_EQ(radiancePasses.size(), 1u);
    ExpectFullscreenDontCarePass(*radiancePasses[0], "scene.sky.radiance");

    const auto diffusePasses = FindPassesByLabel(ctx.rasterPasses, "scene.sky.diffuse");
    ASSERT_EQ(diffusePasses.size(), 1u);
    ExpectFullscreenDontCarePass(*diffusePasses[0], "scene.sky.diffuse");

    const auto specularPasses = FindPassesByLabel(ctx.rasterPasses, "scene.sky.specular");
    ASSERT_EQ(specularPasses.size(), quality.specularMipLevels);
    for (uint32_t mip = 0; mip < quality.specularMipLevels; ++mip) {
        EXPECT_EQ(specularPasses[mip]->colorView.mip, mip);
        ExpectFullscreenDontCarePass(*specularPasses[mip], "scene.sky.specular");
    }

    const auto brdfPasses = FindPassesByLabel(ctx.rasterPasses, "scene.sky.brdf");
    ASSERT_EQ(brdfPasses.size(), 1u);
    EXPECT_TRUE(brdfPasses[0]->fullCoverage);
}

#if !defined(SKY_PLATFORM_ANDROID) && !defined(SKY_PLATFORM_OHOS) && !defined(SKY_PLATFORM_IOS)
TEST_F(PipelineFullscreenDontCareTest, SceneGiAndVctRenderersUseDontCareOnFullscreenPassesAndRetainClearOnSparsePasses)
{
    ctx.inputs.sceneGeometry  = std::make_shared<EmptySceneGeometryResolver>();
    ctx.frame->packetSequence = 1u;
    ctx.frame->views          = {view};

    const std::array<ViewportId, 1> outputs{ctx.target.output.viewport};

    // VCT_PROBES exercises VCT (voxelize, relight, 6x filter, pack) + GI (trace, cache, MRT integrate).
    {
        SceneGiRenderer renderer;
        const auto prepared = renderer.Prepare(ctx, shaders, outputs, SceneGiRenderer::Requirements{.probes = true, .vct = true, .cachedVct = true});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(prepared))
            << (std::holds_alternative<FrameError>(prepared) ? std::get<FrameError>(prepared).message : "");

        SceneGiSettings settings;
        settings.enabled        = 1u;
        settings.method         = SceneGiMethod::VCT_PROBES;
        settings.countX         = 2u;
        settings.countY         = 2u;
        settings.countZ         = 2u;
        settings.raysPerProbe   = 64u;
        settings.probesPerFrame = 8u;
        settings.vctResolution  = 32u;
        ASSERT_FALSE(ValidateSceneGi(settings).has_value());

        ctx.ClearRecordedPasses();
        PassResourceBindings giBindings(shared::GetSceneGiPassReflection());
        const auto           built = renderer.Build(ctx, view, settings, GraphImageHandle{1, 130}, giBindings, true);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(built))
            << (std::holds_alternative<FrameError>(built) ? std::get<FrameError>(built).message : "");

        // Initial voxelize and multi-rect atlas pack must preserve CLEAR and non-fullCoverage.
        const auto voxelizePasses = FindPassesByLabel(ctx.rasterPasses, "scene.vct.voxelize");
        ASSERT_EQ(voxelizePasses.size(), 1u);
        EXPECT_EQ(voxelizePasses[0]->load, LoadOp::CLEAR);
        EXPECT_FALSE(voxelizePasses[0]->fullCoverage);

        const auto packPasses = FindPassesByLabel(ctx.rasterPasses, "scene.vct.pack");
        ASSERT_EQ(packPasses.size(), 1u);
        EXPECT_EQ(packPasses[0]->load, LoadOp::CLEAR);
        EXPECT_FALSE(packPasses[0]->fullCoverage);
        EXPECT_EQ(packPasses[0]->draws.size(), SceneVctRenderer::LEVEL_COUNT);

        // Full-extent relight and filter passes must emit LoadOp::DONT_CARE + fullCoverage.
        const auto relightPasses = FindPassesByLabel(ctx.rasterPasses, "scene.vct.relight");
        ASSERT_EQ(relightPasses.size(), 1u);
        ExpectFullscreenDontCarePass(*relightPasses[0], "scene.vct.relight");

        const auto filterPasses = FindPassesByLabel(ctx.rasterPasses, "scene.vct.filter");
        ASSERT_EQ(filterPasses.size(), SceneVctRenderer::LEVEL_COUNT - 1u);
        for (const auto *filterPass : filterPasses) {
            ExpectFullscreenDontCarePass(*filterPass, "scene.vct.filter");
        }

        // Probe trace, cache, and MRT integrate passes must emit LoadOp::DONT_CARE + fullCoverage.
        const auto tracePasses = FindPassesByLabel(ctx.rasterPasses, "scene.gi.trace");
        ASSERT_EQ(tracePasses.size(), 1u);
        ExpectFullscreenDontCarePass(*tracePasses[0], "scene.gi.trace (VCT_PROBES)");

        const auto cachePasses = FindPassesByLabel(ctx.rasterPasses, "scene.gi.cache");
        ASSERT_EQ(cachePasses.size(), 1u);
        ExpectFullscreenDontCarePass(*cachePasses[0], "scene.gi.cache");

        const auto integratePasses = FindPassesByLabel(ctx.rasterPasses, "scene.gi.integrate");
        ASSERT_EQ(integratePasses.size(), 1u);
        ASSERT_EQ(integratePasses[0]->colors.size(), 2u);
        ExpectFullscreenDontCarePass(*integratePasses[0], "scene.gi.integrate (VCT_PROBES)");
    }

    // PROBES-only method exercises direct trace + MRT integrate.
    {
        ctx.frame->packetSequence = 2u;
        SceneGiRenderer renderer;
        const auto      prepared = renderer.Prepare(ctx, shaders, outputs, SceneGiRenderer::Requirements{.probes = true});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(prepared))
            << (std::holds_alternative<FrameError>(prepared) ? std::get<FrameError>(prepared).message : "");

        SceneGiSettings settings;
        settings.enabled        = 1u;
        settings.method         = SceneGiMethod::PROBES;
        settings.countX         = 2u;
        settings.countY         = 2u;
        settings.countZ         = 2u;
        settings.raysPerProbe   = 64u;
        settings.probesPerFrame = 8u;
        ASSERT_FALSE(ValidateSceneGi(settings).has_value());

        ctx.ClearRecordedPasses();
        PassResourceBindings giBindings(shared::GetSceneGiPassReflection());
        const auto           built = renderer.Build(ctx, view, settings, GraphImageHandle{1, 131}, giBindings, true);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(built))
            << (std::holds_alternative<FrameError>(built) ? std::get<FrameError>(built).message : "");

        const auto tracePasses = FindPassesByLabel(ctx.rasterPasses, "scene.gi.trace");
        ASSERT_EQ(tracePasses.size(), 1u);
        ExpectFullscreenDontCarePass(*tracePasses[0], "scene.gi.trace (PROBES)");

        const auto integratePasses = FindPassesByLabel(ctx.rasterPasses, "scene.gi.integrate");
        ASSERT_EQ(integratePasses.size(), 1u);
        ASSERT_EQ(integratePasses[0]->colors.size(), 2u);
        ExpectFullscreenDontCarePass(*integratePasses[0], "scene.gi.integrate (PROBES)");
    }
}
#endif

TEST_F(PipelineFullscreenDontCareTest, SceneHighlightRendererPreservesLoadOnBlendedOutlineAndClearOnMask)
{
    SceneHighlightRenderer renderer;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(renderer.Prepare(ctx, shaders)));

    PipelineSceneDraw selected;
    selected.entity          = {{0, 1}, {1, 1}};
    selected.world           = RenderIdentityMatrix();
    selected.scissor         = {{0, 0}, ctx.target.output.extent};
    selected.mesh.vertices   = {RasterVertexStream{.range = {{1, 140}, 0u, 36u}, .stride = 12u}};
    selected.mesh.attributes = {
        RasterVertexAttribute{.location = 0, .binding = 0, .offset = 0, .format = Format::F_RGB32, .semantic = "POSITION", .semanticIndex = 0}};
    selected.mesh.indexed.range                 = {{1, 141}, 0u, 12u};
    selected.mesh.indexed.command.indexCount    = 3u;
    selected.mesh.indexed.command.instanceCount = 1u;

    SceneHighlightStyle style;
    ctx.ClearRecordedPasses();
    const auto rendered = renderer.Render(ctx, ctx.target, RenderIdentityMatrix(), GraphImageHandle{1, 142}, RenderDepthMode::REVERSE, style,
                                          std::span<const PipelineSceneDraw>{&selected, 1});
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(rendered))
        << (std::holds_alternative<FrameError>(rendered) ? std::get<FrameError>(rendered).message : "");

    const auto maskPasses = FindPassesByLabel(ctx.rasterPasses, "scene.highlight.mask");
    ASSERT_EQ(maskPasses.size(), 1u);
    EXPECT_EQ(maskPasses[0]->load, LoadOp::CLEAR);
    EXPECT_FALSE(maskPasses[0]->fullCoverage);

    // Blended outline must retain LoadOp::LOAD over target.color even though submitted via Fullscreen.
    const auto outlinePasses = FindPassesByLabel(ctx.rasterPasses, "scene.highlight.outline");
    ASSERT_EQ(outlinePasses.size(), 1u);
    EXPECT_EQ(outlinePasses[0]->color, ctx.target.color);
    EXPECT_EQ(outlinePasses[0]->load, LoadOp::LOAD);
    EXPECT_TRUE(outlinePasses[0]->fullCoverage);
    ASSERT_EQ(outlinePasses[0]->draws.size(), 1u);
    EXPECT_TRUE(outlinePasses[0]->draws[0].blend.blendEn);
}
