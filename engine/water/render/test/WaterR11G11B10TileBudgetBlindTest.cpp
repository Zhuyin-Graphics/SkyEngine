//
// Blind TDD tests for WaterRenderFeature R11G11B10_UFLOAT TBDR tile budget and water.scene.copy LoadOp::DONT_CARE.
//

#include <water/render/WaterRenderFeature.h>

#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>
#include <water/WaterSnapshot.h>
#include <water/body/OceanWaterBody.h>
#include <water/body/RiverWaterBody.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/geometry/SimpleMeshGeometry.h>
#include <water/wave/GerstnerWaveSimulator.h>
#include <water/wave/WaveParticleSimulator.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::water;

namespace {
    class WaterTileBudgetBuildContext final : public aurora::FrameGraphBuildContext {
        class PrepareAdapter final : public aurora::FrameFeaturePrepareContext {
        public:
            explicit PrepareAdapter(WaterTileBudgetBuildContext &o) : owner(o)
            {
            }
            aurora::RendererInfo GetRendererInfo() const override
            {
                return owner.info;
            }
            const aurora::FrameBuildInputs &GetInputs() const override
            {
                return owner.inputs;
            }
            std::variant<aurora::FrameError, aurora::ShaderHandle> CreateShader(const aurora::RenderTechniqueData &data) override
            {
                return owner.CreateShader(data);
            }
            aurora::FrameOperationResult DestroyShader(aurora::ShaderHandle handle) override
            {
                return owner.DestroyShader(handle);
            }
            std::shared_ptr<const aurora::ShaderReflection> GetShaderReflection(aurora::ShaderHandle handle) const noexcept override
            {
                return owner.GetShaderReflection(handle);
            }
            std::shared_ptr<const aurora::ShaderParameterTable> GetShaderParameterTable(aurora::ShaderHandle handle) const noexcept override
            {
                return owner.GetShaderParameterTable(handle);
            }

        private:
            WaterTileBudgetBuildContext &owner;
        };

    public:
        WaterTileBudgetBuildContext()
        {
            prepared = std::make_shared<aurora::PreparedFrame>();
            prepared->extensions.push_back(aurora::FrameExtensionPayload{.conservativeRasterVisibility = true});
            inputs.prepared      = prepared;
            target.output        = {{0, 1}, 1, {64, 64}, aurora::PixelFormat::R11G11B10_UFLOAT};
            target.color         = {1, 0};
            view.view.output     = {0, 1};
            view.view.depthMode  = aurora::RenderDepthMode::REVERSE;
            view.view.view       = aurora::RenderIdentityMatrix();
            view.view.projection = aurora::RenderIdentityMatrix();
        }

        operator aurora::FrameFeaturePrepareContext &() noexcept
        {
            return prepareAdapter;
        }

        aurora::BackendCapabilities GetBackendCapabilities() const noexcept override
        {
            return caps;
        }

        std::optional<aurora::Image::Descriptor> GetImageDescriptor(aurora::GraphImageHandle image) const noexcept override
        {
            if (image == target.color && sceneColorDesc)
                return sceneColorDesc;
            if (const auto it = imageDescs.find(image.index); it != imageDescs.end())
                return it->second;
            return {};
        }

        bool IsTransientImage(aurora::GraphImageHandle image) const noexcept override
        {
            return transientImages.contains(image.index);
        }

        const aurora::FrameBuildInputs &GetInputs() const override
        {
            return inputs;
        }

        std::optional<aurora::FrameRenderTarget> GetOutput(aurora::ViewportId id) const override
        {
            return id == target.output.viewport ? std::optional{target} : std::nullopt;
        }

        std::optional<aurora::GraphImageHandle> ResolveViewOutput(aurora::ViewOutputRef) const override
        {
            return {};
        }

        std::optional<aurora::GraphImageHandle> ResolveImage(const aurora::RenderResourceKey &) const override
        {
            return {};
        }

        std::variant<aurora::FrameError, aurora::ShaderHandle> CreateShader(const aurora::RenderTechniqueData &data) override
        {
            auto        table = std::make_shared<aurora::ShaderParameterTable>();
            std::string error;
            if (!aurora::BuildShaderParameterTable(data.reflection, 1, {}, *table, error))
                return aurora::FrameError{aurora::FrameErrorCode::COMPILE_FAILED, std::move(error)};
            const aurora::ShaderHandle handle{nextHandle++, 1u};
            shaderReflections[handle.index] = std::make_shared<aurora::ShaderReflection>(data.reflection);
            shaderTables[handle.index]      = std::move(table);
            return handle;
        }

        aurora::FrameOperationResult DestroyShader(aurora::ShaderHandle handle) override
        {
            shaderReflections.erase(handle.index);
            shaderTables.erase(handle.index);
            return aurora::FrameOperationComplete{};
        }

        std::shared_ptr<const aurora::ShaderReflection> GetShaderReflection(aurora::ShaderHandle handle) const noexcept override
        {
            const auto it = shaderReflections.find(handle.index);
            return it != shaderReflections.end() ? it->second : nullptr;
        }

        std::shared_ptr<const aurora::ShaderParameterTable> GetShaderParameterTable(aurora::ShaderHandle handle) const noexcept override
        {
            const auto it = shaderTables.find(handle.index);
            return it != shaderTables.end() ? it->second : nullptr;
        }

        std::variant<aurora::FrameError, aurora::SamplerHandle> CreateSampler(const aurora::Sampler::Descriptor &) override
        {
            return aurora::SamplerHandle{nextHandle++, 1u};
        }

        std::variant<aurora::FrameError, aurora::RasterBufferRange>
        Upload(std::span<const std::byte> bytes, aurora::BufferUsageFlags, uint64_t = 0) override
        {
            return aurora::RasterBufferRange{{1, nextHandle++}, 0, bytes.size()};
        }

        std::variant<aurora::FrameError, aurora::RasterUniformBinding>
        WriteUniform(uint32_t set, uint32_t binding, std::span<const std::byte> bytes, aurora::ShaderResourceType) override
        {
            return aurora::RasterUniformBinding{set, binding, {{1, nextHandle++}, 0, bytes.size()}, 0};
        }

        std::variant<aurora::FrameError, aurora::GraphBufferHandle> CreateBuffer(const aurora::Buffer::Descriptor &) override
        {
            return aurora::FrameError{aurora::FrameErrorCode::UNSUPPORTED};
        }

        std::variant<aurora::FrameError, aurora::GraphImageHandle> CreateImage(const aurora::Image::Descriptor &desc) override
        {
            createdImages.push_back(desc);
            const aurora::GraphImageHandle handle{1, nextHandle++};
            imageDescs[handle.index] = desc;
            transientImages.insert(handle.index);
            return handle;
        }

        aurora::FrameOperationResult Copy(aurora::BufferCopyPass) override
        {
            return aurora::FrameOperationComplete{};
        }
        aurora::FrameOperationResult Copy(aurora::BufferImageCopyPass) override
        {
            return aurora::FrameOperationComplete{};
        }
        aurora::FrameOperationResult Raster(aurora::FrameRasterPass pass) override
        {
            rasterPasses.push_back(std::move(pass));
            return aurora::FrameOperationComplete{};
        }
        aurora::FrameOperationResult Compute(aurora::FrameComputePass pass) override
        {
            computePasses.push_back(std::move(pass));
            return aurora::FrameOperationComplete{};
        }
        aurora::FrameOperationResult ClearImage(aurora::ClearImagePass pass) override
        {
            clearPasses.push_back(std::move(pass));
            return aurora::FrameOperationComplete{};
        }
        aurora::FrameOperationResult Export(aurora::GraphBufferExport) override
        {
            return aurora::FrameOperationComplete{};
        }
        aurora::FrameOperationResult Export(aurora::GraphImageHandle) override
        {
            return aurora::FrameOperationComplete{};
        }

        void ClearFrameOutputs()
        {
            imageDescs.clear();
            transientImages.clear();
            createdImages.clear();
            rasterPasses.clear();
            computePasses.clear();
            clearPasses.clear();
        }

        PrepareAdapter                                                              prepareAdapter{*this};
        aurora::RendererInfo                                                        info{aurora::API::METAL, 2, 1, 1};
        aurora::BackendCapabilities                                                 caps;
        std::shared_ptr<aurora::PreparedFrame>                                      prepared;
        aurora::FrameBuildInputs                                                    inputs;
        aurora::FrameRenderTarget                                                   target;
        std::optional<aurora::Image::Descriptor>                                    sceneColorDesc;
        aurora::PreparedViewData                                                    view;
        uint32_t                                                                    nextHandle = 10u;
        std::unordered_map<uint32_t, std::shared_ptr<aurora::ShaderReflection>>     shaderReflections;
        std::unordered_map<uint32_t, std::shared_ptr<aurora::ShaderParameterTable>> shaderTables;
        std::unordered_map<uint32_t, aurora::Image::Descriptor>                     imageDescs;
        std::unordered_set<uint32_t>                                                transientImages;
        std::vector<aurora::Image::Descriptor>                                      createdImages;
        std::vector<aurora::FrameRasterPass>                                        rasterPasses;
        std::vector<aurora::FrameComputePass>                                       computePasses;
        std::vector<aurora::ClearImagePass>                                         clearPasses;
    };

    WaterRenderFrame MakeRiverFrame(WaterDebugView debugView = WaterDebugView::NONE)
    {
        WaterRenderFrame frame;
        frame.enabled                        = true;
        frame.drawCount                      = 1u;
        frame.compositeShading.debugView     = debugView;
        frame.draws[0].bodyType              = WaterBodyType::RIVER;
        frame.draws[0].baseElevation         = 2.f;
        frame.draws[0].bedElevation          = -2.f;
        frame.draws[0].flowVelocity          = {1.f, 0.f};
        frame.draws[0].geometry.type         = WaterGeometryType::SIMPLE_MESH;
        frame.draws[0].geometry.extentX      = 24.f;
        frame.draws[0].geometry.extentZ      = 6.f;
        frame.draws[0].geometry.subdivX      = 4u;
        frame.draws[0].geometry.subdivZ      = 4u;
        frame.draws[0].geometry.followCamera = false;
        return frame;
    }

    WaterRenderFrame MakeOceanAndRiverFrame(WaterDebugView debugView = WaterDebugView::NONE)
    {
        OceanBodyParams oceanParams;
        oceanParams.seaLevel = 1.5f;
        WaterShadingSettings oceanShading;
        oceanShading.debugView = debugView;
        OceanWaterBody ocean(Uuid::Create(), oceanParams, std::make_unique<GerstnerWaveSimulator>(),
                             std::make_unique<InfiniteOceanGeometry>(InfiniteOceanMeshSettings{512.f, 2u, 8u, 2.0f, true}), oceanShading);

        RiverBodyParams riverParams;
        riverParams.surfaceElevation = 4.f;
        riverParams.flowVelocity     = {3.f, 0.f};
        RiverWaterBody river(Uuid::Create(), riverParams, std::make_unique<WaveParticleSimulator>(),
                             std::make_unique<SimpleMeshGeometry>(SimpleMeshSettings{4u, 4u, false}));

        WaterSnapshot snapshot;
        snapshot.wavePhaseSeconds = 2.0;
        snapshot.bodies           = {ocean.CaptureSurface(), river.CaptureSurface()};

        WaterRenderFrame frame;
        frame.compositeShading.debugView = debugView;
        EXPECT_FALSE(snapshot.BuildRenderFrame(nullptr, frame).has_value());
        frame.compositeShading.debugView = debugView;
        return frame;
    }

    const aurora::FrameRasterPass *FindPass(const std::vector<aurora::FrameRasterPass> &passes, std::string_view label)
    {
        for (const auto &pass : passes) {
            if (pass.profileLabel == label)
                return &pass;
        }
        return nullptr;
    }

    aurora::GraphImageHandle PrimaryColorImage(const aurora::FrameRasterPass &pass)
    {
        return pass.colors.empty() ? pass.color : pass.colors[0].image;
    }

    aurora::LoadOp PrimaryColorLoad(const aurora::FrameRasterPass &pass)
    {
        return pass.colors.empty() ? pass.load : pass.colors[0].load;
    }

    aurora::StoreOp PrimaryColorStore(const aurora::FrameRasterPass &pass)
    {
        return pass.colors.empty() ? pass.store : pass.colors[0].store;
    }

    uint32_t PrimaryColorSlot(const aurora::FrameRasterPass &pass)
    {
        return pass.colors.empty() ? 0u : pass.colors[0].slot;
    }

    bool ShaderHasInputAttachment(const WaterTileBudgetBuildContext &ctx, aurora::ShaderHandle shader)
    {
        const auto refl = ctx.GetShaderReflection(shader);
        if (!refl)
            return false;
        return std::any_of(refl->resources.begin(), refl->resources.end(),
                           [](const aurora::ShaderResource &res) { return res.type == aurora::ShaderResourceType::INPUT_ATTACHMENT; });
    }

    aurora::Image::Descriptor MakeColorDesc(aurora::PixelFormat     format,
                                            aurora::ImageUsageFlags usage = aurora::ImageUsageFlagBit::RENDER_TARGET |
                                                                            aurora::ImageUsageFlagBit::SAMPLED)
    {
        aurora::Image::Descriptor desc;
        desc.format = format;
        desc.extent = {64, 64, 1};
        desc.usage  = usage;
        return desc;
    }

    void ExpectWaterPassLayout(const WaterTileBudgetBuildContext &ctx,
                               bool                               expectTileLocalRead,
                               bool                               expectReactive,
                               bool                               expectSceneCopy,
                               aurora::GraphImageHandle           stageColor,
                               aurora::GraphImageHandle           temporalResponse)
    {
        const auto *copyPass     = FindPass(ctx.rasterPasses, "water.scene.copy");
        const auto *depthPass    = FindPass(ctx.rasterPasses, "water.depth");
        const auto *surfacePass  = FindPass(ctx.rasterPasses, "water.surface");
        const auto *reactivePass = FindPass(ctx.rasterPasses, "water.tsaa.reactive");

        if (expectSceneCopy) {
            ASSERT_NE(copyPass, nullptr);
            EXPECT_EQ(copyPass->load, aurora::LoadOp::DONT_CARE);
            EXPECT_EQ(copyPass->store, aurora::StoreOp::STORE);
            EXPECT_TRUE(copyPass->fullCoverage);
            ASSERT_EQ(copyPass->draws.size(), 1u);
            EXPECT_EQ(copyPass->draws[0].command.vertexCount, 3u);
            EXPECT_EQ(copyPass->draws[0].command.instanceCount, 1u);
            EXPECT_FALSE(copyPass->draws[0].blend.blendEn);
            EXPECT_FALSE(copyPass->draws[0].depth.test);
        } else {
            EXPECT_EQ(copyPass, nullptr);
        }

        ASSERT_NE(depthPass, nullptr);
        ASSERT_EQ(depthPass->colors.size(), 3u);

        ASSERT_NE(surfacePass, nullptr);
        ASSERT_FALSE(surfacePass->draws.empty());
        EXPECT_EQ(PrimaryColorImage(*surfacePass), stageColor);
        EXPECT_EQ(PrimaryColorLoad(*surfacePass), aurora::LoadOp::LOAD);
        EXPECT_EQ(PrimaryColorStore(*surfacePass), aurora::StoreOp::STORE);
        if (expectTileLocalRead) {
            EXPECT_EQ(surfacePass->inputAttachments.size(), 3u);
            ASSERT_EQ(surfacePass->colors.size(), 1u);
            EXPECT_EQ(surfacePass->colors[0].slot, 3u);
            EXPECT_TRUE(ShaderHasInputAttachment(ctx, surfacePass->draws[0].shader));
        } else {
            EXPECT_TRUE(surfacePass->inputAttachments.empty());
            EXPECT_EQ(PrimaryColorSlot(*surfacePass), 0u);
            EXPECT_FALSE(ShaderHasInputAttachment(ctx, surfacePass->draws[0].shader));
        }

        if (expectReactive) {
            ASSERT_NE(reactivePass, nullptr);
            EXPECT_EQ(PrimaryColorImage(*reactivePass), temporalResponse);
            EXPECT_EQ(PrimaryColorLoad(*reactivePass), aurora::LoadOp::LOAD);
            EXPECT_EQ(PrimaryColorStore(*reactivePass), aurora::StoreOp::STORE);
            if (expectTileLocalRead) {
                EXPECT_EQ(reactivePass->inputAttachments.size(), 1u);
                ASSERT_EQ(reactivePass->colors.size(), 1u);
                EXPECT_EQ(reactivePass->colors[0].slot, 4u);
            } else {
                EXPECT_TRUE(reactivePass->inputAttachments.empty());
                EXPECT_EQ(PrimaryColorSlot(*reactivePass), 0u);
            }
        } else {
            EXPECT_EQ(reactivePass, nullptr);
        }
    }

    struct PreparedWaterBackend {
        WaterTileBudgetBuildContext         ctx;
        std::unique_ptr<WaterRenderFeature> feature;
    };

    class WaterR11G11B10TileBudgetTest : public testing::Test {
    protected:
        static void SetUpTestSuite()
        {
            static aurora::ShaderCompilerSlang sharedCompiler;
            previousCompiler = aurora::ShaderCompilerFactory::Get().GetCompiler();
            aurora::ShaderCompilerFactory::Get().Register(&sharedCompiler);
        }

        static void TearDownTestSuite()
        {
            for (auto *slot : {&metalSession, &vulkanSession}) {
                if (*slot && (*slot)->feature) {
                    (*slot)->feature->OnRetired();
                }
                slot->reset();
            }
            aurora::ShaderCompilerFactory::Get().Register(previousCompiler);
            previousCompiler = nullptr;
        }

        // Compile and prepare Water shaders once per backend across the suite to stay well under Debug CI budgets.
        static PreparedWaterBackend *AcquireBackend(aurora::API backend)
        {
            auto &slot = backend == aurora::API::METAL ? metalSession : vulkanSession;
            if (!slot) {
                NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
                auto             loaded = aurora::LoadShaderResources(bundle, backend, aurora::ShaderResourceMode::DEVELOPMENT);
                EXPECT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded))
                    << (std::holds_alternative<std::string>(loaded) ? std::get<std::string>(loaded) : "");
                if (!std::holds_alternative<aurora::ShaderResources>(loaded)) {
                    return nullptr;
                }
                auto created              = std::make_unique<PreparedWaterBackend>();
                created->ctx.info.backend = backend;
                created->feature          = std::make_unique<WaterRenderFeature>(std::get<aurora::ShaderResources>(std::move(loaded)));
                const auto prep           = created->feature->OnPrepare(created->ctx);
                EXPECT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(prep))
                    << (std::holds_alternative<aurora::FrameError>(prep) ? std::get<aurora::FrameError>(prep).message : "");
                if (!std::holds_alternative<aurora::FrameOperationComplete>(prep)) {
                    return nullptr;
                }
                slot = std::move(created);
            }
            return slot.get();
        }

        void ConfigureTbdrCaps(WaterTileBudgetBuildContext &ctx, aurora::API backend, uint32_t maxTileColorBytes) const
        {
            ctx.info.backend                           = backend;
            ctx.caps                                   = {};
            ctx.caps.supportsMemoryless                = true;
            ctx.caps.supportsTileLocalRead             = true;
            ctx.caps.supportsDepthTileLocalRead        = false;
            ctx.caps.tileLocalReadRequiresAlignedSlots = true;
            ctx.caps.maxTileColorBytesPerPixel         = maxTileColorBytes;
        }

        inline static aurora::IShaderCompiler              *previousCompiler = nullptr;
        inline static std::unique_ptr<PreparedWaterBackend> metalSession;
        inline static std::unique_ptr<PreparedWaterBackend> vulkanSession;
    };
} // namespace

TEST_F(WaterR11G11B10TileBudgetTest, Budget32BytesEnablesR11G11B10AndRgba16FAndRejectsRgba32FAndUnknownFormats)
{
    const auto encoded = EncodeWaterFrame(MakeRiverFrame(WaterDebugView::NONE), {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto &payload = std::get<aurora::FrameExtensionPayload>(encoded);

    for (const aurora::API backend : {aurora::API::METAL, aurora::API::VULKAN}) {
        SCOPED_TRACE(static_cast<uint32_t>(backend));
        auto *session = AcquireBackend(backend);
        ASSERT_NE(session, nullptr);
        auto &ctx     = session->ctx;
        auto &feature = *session->feature;
        ConfigureTbdrCaps(ctx, backend, 32u);

        aurora::SceneStageViewContext stage{ctx.view};
        stage.color            = {1, 0};
        stage.depth            = {1, 1};
        stage.extent           = {64, 64};
        stage.temporalResponse = {1, 2};

        struct FormatCase {
            const char                              *name;
            std::optional<aurora::Image::Descriptor> desc;
            bool                                     expectTileLocalRead;
            bool                                     expectSceneCopy;
        };
        const std::vector<FormatCase> cases{
            {"R11G11B10_UFLOAT_24B", MakeColorDesc(aurora::PixelFormat::R11G11B10_UFLOAT), true, true},
            {"RGBA8_UNORM_24B", MakeColorDesc(aurora::PixelFormat::RGBA8_UNORM), true, true},
            {"RGBA16_SFLOAT_28B", MakeColorDesc(aurora::PixelFormat::RGBA16_SFLOAT), true, true},
            {"RGBA32_SFLOAT_36B", MakeColorDesc(aurora::PixelFormat::RGBA32_SFLOAT), false, true},
            {"MissingSceneColorDesc_Fallback36B", std::nullopt, false, false},
            {"UndefinedFormat_Fallback36B", MakeColorDesc(aurora::PixelFormat::UNDEFINED), false, true},
        };

        for (const auto &c : cases) {
            SCOPED_TRACE(c.name);
            ctx.sceneColorDesc = c.desc;
            ctx.ClearFrameOutputs();
            const auto res = feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload);
            ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(res))
                << (std::holds_alternative<aurora::FrameError>(res) ? std::get<aurora::FrameError>(res).message : "");
            ExpectWaterPassLayout(ctx, c.expectTileLocalRead, true, c.expectSceneCopy, stage.color, stage.temporalResponse);
        }
    }
}

TEST_F(WaterR11G11B10TileBudgetTest, Budget24BytesAcceptsR11G11B10FourBytesAndRejectsRgba16FEightBytes)
{
    const auto encoded = EncodeWaterFrame(MakeRiverFrame(WaterDebugView::NONE), {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto &payload = std::get<aurora::FrameExtensionPayload>(encoded);

    for (const aurora::API backend : {aurora::API::METAL, aurora::API::VULKAN}) {
        SCOPED_TRACE(static_cast<uint32_t>(backend));
        auto *session = AcquireBackend(backend);
        ASSERT_NE(session, nullptr);
        auto &ctx     = session->ctx;
        auto &feature = *session->feature;
        ConfigureTbdrCaps(ctx, backend, 24u);

        aurora::SceneStageViewContext stage{ctx.view};
        stage.color            = {1, 0};
        stage.depth            = {1, 1};
        stage.extent           = {64, 64};
        stage.temporalResponse = {1, 2};

        // At 24 B/px budget with temporalResponse (+4 B/px) and 16 B/px water G-buffer:
        // R11G11B10_UFLOAT (4 B/px -> 24 B/px) fits; RGBA16_SFLOAT (8 B/px -> 28 B/px) spills.
        ctx.sceneColorDesc = MakeColorDesc(aurora::PixelFormat::R11G11B10_UFLOAT);
        ctx.ClearFrameOutputs();
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload)));
        ExpectWaterPassLayout(ctx, true, true, true, stage.color, stage.temporalResponse);

        ctx.sceneColorDesc = MakeColorDesc(aurora::PixelFormat::RGBA8_UNORM);
        ctx.ClearFrameOutputs();
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload)));
        ExpectWaterPassLayout(ctx, true, true, true, stage.color, stage.temporalResponse);

        ctx.sceneColorDesc = MakeColorDesc(aurora::PixelFormat::RGBA16_SFLOAT);
        ctx.ClearFrameOutputs();
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload)));
        ExpectWaterPassLayout(ctx, false, true, true, stage.color, stage.temporalResponse);

        ctx.sceneColorDesc = MakeColorDesc(aurora::PixelFormat::RGBA32_SFLOAT);
        ctx.ClearFrameOutputs();
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload)));
        ExpectWaterPassLayout(ctx, false, true, true, stage.color, stage.temporalResponse);

        // One byte below 24 B/px forces even R11G11B10_UFLOAT off tile local read.
        ctx.caps.maxTileColorBytesPerPixel = 23u;
        ctx.sceneColorDesc                 = MakeColorDesc(aurora::PixelFormat::R11G11B10_UFLOAT);
        ctx.ClearFrameOutputs();
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload)));
        ExpectWaterPassLayout(ctx, false, true, true, stage.color, stage.temporalResponse);
    }
}

TEST_F(WaterR11G11B10TileBudgetTest, InactiveTemporalResponseReducesRequiredTileBudgetByFourBytes)
{
    auto *session = AcquireBackend(aurora::API::VULKAN);
    ASSERT_NE(session, nullptr);
    auto &ctx     = session->ctx;
    auto &feature = *session->feature;
    ConfigureTbdrCaps(ctx, aurora::API::VULKAN, 20u);

    const auto encoded = EncodeWaterFrame(MakeRiverFrame(WaterDebugView::NONE), {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto &payload = std::get<aurora::FrameExtensionPayload>(encoded);

    aurora::SceneStageViewContext stage{ctx.view};
    stage.color            = {1, 0};
    stage.depth            = {1, 1};
    stage.extent           = {64, 64};
    stage.temporalResponse = {};

    // Without temporalResponse: 16 B/px water G-buffer + 4 B/px R11G11B10 = 20 B/px <= 20.
    ctx.sceneColorDesc = MakeColorDesc(aurora::PixelFormat::R11G11B10_UFLOAT);
    ctx.ClearFrameOutputs();
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload)));
    ExpectWaterPassLayout(ctx, true, false, true, stage.color, stage.temporalResponse);

    // RGBA16_SFLOAT needs 16 + 8 = 24 B/px > 20.
    ctx.sceneColorDesc = MakeColorDesc(aurora::PixelFormat::RGBA16_SFLOAT);
    ctx.ClearFrameOutputs();
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload)));
    ExpectWaterPassLayout(ctx, false, false, true, stage.color, stage.temporalResponse);

    // 19 B/px rejects even R11G11B10_UFLOAT without temporalResponse.
    ctx.caps.maxTileColorBytesPerPixel = 19u;
    ctx.sceneColorDesc                 = MakeColorDesc(aurora::PixelFormat::R11G11B10_UFLOAT);
    ctx.ClearFrameOutputs();
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload)));
    ExpectWaterPassLayout(ctx, false, false, true, stage.color, stage.temporalResponse);
}

TEST_F(WaterR11G11B10TileBudgetTest, TileLocalReadCapabilityAndZeroUnlimitedCapControls)
{
    auto *session = AcquireBackend(aurora::API::METAL);
    ASSERT_NE(session, nullptr);
    auto &ctx     = session->ctx;
    auto &feature = *session->feature;
    ConfigureTbdrCaps(ctx, aurora::API::METAL, 64u);

    const auto encoded = EncodeWaterFrame(MakeRiverFrame(WaterDebugView::NONE), {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto &payload = std::get<aurora::FrameExtensionPayload>(encoded);

    aurora::SceneStageViewContext stage{ctx.view};
    stage.color            = {1, 0};
    stage.depth            = {1, 1};
    stage.extent           = {64, 64};
    stage.temporalResponse = {1, 2};

    // Disabling supportsTileLocalRead forces off tile local read even with generous budget and R11G11B10_UFLOAT.
    ctx.caps.supportsTileLocalRead = false;
    ctx.sceneColorDesc             = MakeColorDesc(aurora::PixelFormat::R11G11B10_UFLOAT);
    ctx.ClearFrameOutputs();
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload)));
    ExpectWaterPassLayout(ctx, false, true, true, stage.color, stage.temporalResponse);

    // Zero maxTileColorBytesPerPixel means uncapped; RGBA32_SFLOAT stays on tile local read.
    ctx.caps.supportsTileLocalRead     = true;
    ctx.caps.maxTileColorBytesPerPixel = 0u;
    ctx.sceneColorDesc                 = MakeColorDesc(aurora::PixelFormat::RGBA32_SFLOAT);
    ctx.ClearFrameOutputs();
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload)));
    ExpectWaterPassLayout(ctx, true, true, true, stage.color, stage.temporalResponse);
}

TEST_F(WaterR11G11B10TileBudgetTest, WaterSceneCopyUsesDontCareAndFullCoverageInMultiBodyTbdrAndNonTbdrFrames)
{
    auto *session = AcquireBackend(aurora::API::VULKAN);
    ASSERT_NE(session, nullptr);
    auto &ctx     = session->ctx;
    auto &feature = *session->feature;
    ConfigureTbdrCaps(ctx, aurora::API::VULKAN, 32u);

    const auto encodedNone = EncodeWaterFrame(MakeOceanAndRiverFrame(WaterDebugView::NONE), {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encodedNone));
    const auto &payloadNone = std::get<aurora::FrameExtensionPayload>(encodedNone);

    aurora::SceneStageViewContext stage{ctx.view};
    stage.color            = {1, 0};
    stage.depth            = {1, 1};
    stage.extent           = {64, 64};
    stage.temporalResponse = {1, 2};

    // TBDR + R11G11B10_UFLOAT multi-body frame.
    ctx.sceneColorDesc = MakeColorDesc(aurora::PixelFormat::R11G11B10_UFLOAT);
    ctx.ClearFrameOutputs();
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payloadNone)));
    ExpectWaterPassLayout(ctx, true, true, true, stage.color, stage.temporalResponse);

    // Non-TBDR + RGBA16_SFLOAT multi-body frame.
    ctx.caps.supportsTileLocalRead = false;
    ctx.sceneColorDesc             = MakeColorDesc(aurora::PixelFormat::RGBA16_SFLOAT);
    ctx.ClearFrameOutputs();
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payloadNone)));
    ExpectWaterPassLayout(ctx, false, true, true, stage.color, stage.temporalResponse);

    // Without SAMPLED usage on stage.color, water.scene.copy is omitted.
    ctx.sceneColorDesc = MakeColorDesc(aurora::PixelFormat::R11G11B10_UFLOAT, aurora::ImageUsageFlagBit::RENDER_TARGET);
    ctx.ClearFrameOutputs();
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payloadNone)));
    ExpectWaterPassLayout(ctx, false, true, false, stage.color, stage.temporalResponse);

    // Non-NONE debug view omits water.scene.copy while keeping surface/reactive on LoadOp::LOAD.
    const auto encodedDebug = EncodeWaterFrame(MakeOceanAndRiverFrame(WaterDebugView::WATER_DEPTH), {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encodedDebug));
    ctx.caps.supportsTileLocalRead = true;
    ctx.sceneColorDesc             = MakeColorDesc(aurora::PixelFormat::R11G11B10_UFLOAT);
    ctx.ClearFrameOutputs();
    ASSERT_TRUE(
        std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, std::get<aurora::FrameExtensionPayload>(encodedDebug))));
    ExpectWaterPassLayout(ctx, true, true, false, stage.color, stage.temporalResponse);
}
