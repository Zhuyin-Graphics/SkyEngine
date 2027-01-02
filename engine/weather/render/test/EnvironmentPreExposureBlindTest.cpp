//
// Blind TDD tests for Weather EnvironmentRenderFeature Frame Pre-Exposure propagation,
// FP32 reduced volume retention, and Environment.slang shader compilation.
//

#include "EnvironmentPass.h"

#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/SceneViewSettings.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <gtest/gtest.h>
#include <weather/render/EnvironmentRenderFeature.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::weather;

namespace {

    class WeatherPreExposureBuildContext final : public aurora::FrameGraphBuildContext {
        class PrepareAdapter final : public aurora::FrameFeaturePrepareContext {
        public:
            explicit PrepareAdapter(WeatherPreExposureBuildContext &o) : owner(o)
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
            WeatherPreExposureBuildContext &owner;
        };

    public:
        WeatherPreExposureBuildContext()
        {
            inputs.prepared = frame;
            inputs.slot     = {0u, 1u};
            target.output   = {{0u, 1u}, 1u, {64u, 48u}, aurora::PixelFormat::RGBA16_SFLOAT};
            target.color    = {1u, 1u};
        }

        operator aurora::FrameFeaturePrepareContext &() noexcept
        {
            return prepareAdapter;
        }

        const aurora::FrameBuildInputs &GetInputs() const override
        {
            return inputs;
        }

        std::optional<aurora::Image::Descriptor> GetImageDescriptor(aurora::GraphImageHandle image) const noexcept override
        {
            const auto it = imageDescs.find(image.index);
            return it == imageDescs.end() ? std::nullopt : std::optional{it->second};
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
            if (!aurora::BuildShaderParameterTable(data.reflection, 1u, {}, *table, error))
                return aurora::FrameError{aurora::FrameErrorCode::COMPILE_FAILED, std::move(error)};
            const aurora::ShaderHandle handle{nextShaderId++, 1u};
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
            return it == shaderReflections.end() ? nullptr : it->second;
        }

        std::shared_ptr<const aurora::ShaderParameterTable> GetShaderParameterTable(aurora::ShaderHandle handle) const noexcept override
        {
            const auto it = shaderTables.find(handle.index);
            return it == shaderTables.end() ? nullptr : it->second;
        }

        std::variant<aurora::FrameError, aurora::SamplerHandle> CreateSampler(const aurora::Sampler::Descriptor &) override
        {
            return aurora::SamplerHandle{nextHandle++, 1u};
        }

        std::variant<aurora::FrameError, aurora::RasterBufferRange>
        Upload(std::span<const std::byte> bytes, aurora::BufferUsageFlags, uint64_t = 0u) override
        {
            return aurora::RasterBufferRange{{1u, nextHandle++}, 0u, bytes.size()};
        }

        std::variant<aurora::FrameError, aurora::RasterUniformBinding>
        WriteUniform(uint32_t set, uint32_t binding, std::span<const std::byte> bytes, aurora::ShaderResourceType) override
        {
            const uint32_t id = nextHandle++;
            uniformBytes[id].assign(bytes.begin(), bytes.end());
            return aurora::RasterUniformBinding{set, binding, {{1u, id}, 0u, bytes.size()}, 0u};
        }

        uint64_t GetGraphId() const noexcept override
        {
            return 1u;
        }

        std::variant<aurora::FrameError, aurora::GraphBufferHandle> CreateBuffer(const aurora::Buffer::Descriptor &) override
        {
            return aurora::GraphBufferHandle{1u, nextHandle++};
        }

        std::variant<aurora::FrameError, aurora::GraphImageHandle> CreateImage(const aurora::Image::Descriptor &desc) override
        {
            const uint32_t id = nextHandle++;
            imageDescs[id]    = desc;
            return aurora::GraphImageHandle{1u, id};
        }

        aurora::FrameOperationResult Copy(aurora::BufferCopyPass) override
        {
            return aurora::FrameOperationComplete{};
        }

        aurora::FrameOperationResult Copy(aurora::BufferImageCopyPass) override
        {
            return aurora::FrameOperationComplete{};
        }

        aurora::FrameOperationResult ClearImage(aurora::ClearImagePass) override
        {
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

        aurora::FrameOperationResult Raster(aurora::FrameRasterPass pass) override
        {
            rasterPasses.push_back(std::move(pass));
            return aurora::FrameOperationComplete{};
        }

        aurora::FrameOperationResult Compute(aurora::FrameComputePass) override
        {
            return aurora::FrameOperationComplete{};
        }

        std::optional<Vector4> ReadEnvironmentExposure(const aurora::RasterDraw &draw) const noexcept
        {
            if (draw.groups.size() <= 1u || !draw.groups[1u].group)
                return std::nullopt;
            for (const auto &buf : draw.groups[1u].group->GetData().buffers) {
                if (buf.binding != 0u)
                    continue;
                const auto it = uniformBytes.find(buf.range.buffer.index);
                if (it == uniformBytes.end())
                    return std::nullopt;
                const auto &refl = shared::GetEnvironmentPassReflection();
                for (const auto &block : refl.blocks) {
                    if (block.set != 1u || block.binding != 0u)
                        continue;
                    for (const auto &m : block.members) {
                        if (m.name == "exposure" && m.offset + sizeof(Vector4) <= it->second.size()) {
                            Vector4 out{};
                            std::memcpy(&out, it->second.data() + m.offset, sizeof(Vector4));
                            return out;
                        }
                    }
                }
            }
            return std::nullopt;
        }

        PrepareAdapter                                                              prepareAdapter{*this};
        std::shared_ptr<aurora::PreparedFrame>                                      frame = std::make_shared<aurora::PreparedFrame>();
        aurora::FrameBuildInputs                                                    inputs;
        aurora::FrameRenderTarget                                                   target;
        aurora::RendererInfo                                                        info{.backend = aurora::API::VULKAN};
        uint32_t                                                                    nextHandle   = 10u;
        uint32_t                                                                    nextShaderId = 1u;
        std::unordered_map<uint32_t, std::shared_ptr<aurora::ShaderReflection>>     shaderReflections;
        std::unordered_map<uint32_t, std::shared_ptr<aurora::ShaderParameterTable>> shaderTables;
        std::unordered_map<uint32_t, aurora::Image::Descriptor>                     imageDescs;
        std::unordered_map<uint32_t, std::vector<std::byte>>                        uniformBytes;
        std::vector<aurora::FrameRasterPass>                                        rasterPasses;
    };

    std::shared_ptr<aurora::ShaderFileSystem> MakeWeatherShaderFiles()
    {
        auto fs = std::make_shared<aurora::ShaderFileSystem>();
        fs->AddSearchPath(AURORA_SHADER_ASSET_DIR);
        fs->AddSearchPath(WEATHER_SHADER_ASSET_DIR);
        return fs;
    }

} // namespace

TEST(WeatherPreExposureBlindTest, EnvironmentPassDeclaresExposureInStructAndReflection)
{
    shared::EnvironmentParams params{};
    params.exposure = {0.25f, 4.f, 0.f, 0.f};
    EXPECT_FLOAT_EQ(params.exposure.x, 0.25f);
    EXPECT_FLOAT_EQ(params.exposure.y, 4.f);

    const auto &refl  = shared::GetEnvironmentPassReflection();
    bool        found = false;
    for (const auto &block : refl.blocks) {
        if (block.set == 1u && block.binding == 0u) {
            for (const auto &m : block.members) {
                if (m.name == "exposure") {
                    found = true;
                    EXPECT_EQ(m.scalarType, aurora::ShaderScalarType::FLOAT);
                    EXPECT_EQ(m.cols, 4u);
                }
            }
        }
    }
    EXPECT_TRUE(found);
}

TEST(WeatherPreExposureBlindTest, EnvironmentRenderFeaturePopulatesExposureAndRetainsFp32Volumes)
{
    aurora::ShaderCompilerSlang compiler;
    aurora::IShaderCompiler    *previous = aurora::ShaderCompilerFactory::Get().GetCompiler();
    aurora::ShaderCompilerFactory::Get().Register(&compiler);
    struct RestoreCompiler {
        aurora::IShaderCompiler *prev;
        ~RestoreCompiler()
        {
            aurora::ShaderCompilerFactory::Get().Register(prev);
        }
    } restore{previous};

    aurora::ShaderResources shaderRes{};
    shaderRes.mode    = aurora::ShaderResourceMode::DEVELOPMENT;
    shaderRes.sources = MakeWeatherShaderFiles();

    EnvironmentRenderFeature       feature(shaderRes);
    WeatherPreExposureBuildContext ctx;
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnPrepare(ctx)));

    EnvironmentSettings settings{};
    settings.values.fog.extinction         = 0.01f;
    settings.values.physical.steps         = 16u;
    settings.values.physical.volumetricFog = true;
    settings.celestial.enabled             = true;
    settings.celestial.latitude            = 0.f;
    const auto encoded                     = EncodeEnvironment(settings, {0u, 1u}, 0.0);
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto &payload   = std::get<aurora::FrameExtensionPayload>(encoded);
    const auto  described = feature.DescribeMedium(payload);
    ASSERT_TRUE(std::holds_alternative<std::optional<aurora::SceneHeightFog>>(described));

    aurora::PreparedViewData view{};
    view.id                  = {0u, 1u};
    view.view.output         = {0u, 1u};
    view.view.view           = aurora::RenderIdentityMatrix();
    view.view.projection     = aurora::RenderIdentityMatrix();
    view.view.cameraPosition = {0.f, 5.f, 0.f};
    view.view.depthMode      = aurora::RenderDepthMode::REVERSE;

    // Case 1: Blackboard frameExposure drives gEnvironment.exposure; reduced volumes[] stay RGBA32_SFLOAT.
    {
        aurora::SceneViewSettings vs{.hdr = 1u, .exposure = 15.f, .exposureMode = aurora::RenderExposureMode::EV100};
        aurora::SceneBlackboard   bb{};
        bb.hdr                             = true;
        bb.extent                          = {64u, 48u};
        bb.target                          = ctx.target;
        bb.color                           = ctx.target.color;
        bb.sceneDepth                      = {1u, 2u};
        bb.reactiveMask                    = {1u, 3u};
        bb.reverseDepth                    = true;
        bb.frameExposure                   = aurora::ComputeSceneFrameExposure(vs, true);
        bb.medium                          = std::get<std::optional<aurora::SceneHeightFog>>(described);
        bb.mediumQuality.resolutionDivisor = 4u;
        bb.mediumLighting                  = {{1u, 4u}, {1u, 5u}, {1u, 6u}, {1u, 7u}};

        ctx.rasterPasses.clear();
        const auto res = feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, bb.MakeStageViewContext(view), payload);
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(res))
            << (std::holds_alternative<aurora::FrameError>(res) ? std::get<aurora::FrameError>(res).message : "");

        ASSERT_FALSE(ctx.rasterPasses.empty());
        bool sawIntegrate = false;
        for (const auto &pass : ctx.rasterPasses) {
            if (pass.profileLabel == "weather.volume.integrate") {
                sawIntegrate = true;
                ASSERT_EQ(pass.colors.size(), 2u);
                for (const auto &att : pass.colors) {
                    const auto desc = ctx.GetImageDescriptor(att.image);
                    ASSERT_TRUE(desc.has_value());
                    EXPECT_EQ(desc->format, aurora::PixelFormat::RGBA32_SFLOAT);
                }
            }
            for (const auto &draw : pass.draws) {
                const auto expVec = ctx.ReadEnvironmentExposure(draw);
                ASSERT_TRUE(expVec.has_value()) << pass.profileLabel;
                EXPECT_FLOAT_EQ(expVec->x, bb.frameExposure.preExposure) << pass.profileLabel;
                EXPECT_FLOAT_EQ(expVec->y, bb.frameExposure.invPreExposure) << pass.profileLabel;
                EXPECT_FLOAT_EQ(expVec->z, 0.f) << pass.profileLabel;
                EXPECT_FLOAT_EQ(expVec->w, 0.f) << pass.profileLabel;
            }
        }
        EXPECT_TRUE(sawIntegrate);
    }

    // Case 2: Analytic sky/fog via OnBuildStage under clamped RELATIVE_STOPS (-16) populates clamped preExposure.
    {
        EnvironmentSettings analyticSettings{};
        analyticSettings.values.fog.extinction = 0.01f;
        analyticSettings.values.physical.steps = 0u;
        const auto analyticEncoded             = EncodeEnvironment(analyticSettings, {0u, 1u}, 0.0);
        ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(analyticEncoded));

        aurora::SceneViewSettings vs{.hdr = 1u, .exposure = -16.f, .exposureMode = aurora::RenderExposureMode::RELATIVE_STOPS};
        aurora::SceneBlackboard   bb{};
        bb.hdr            = true;
        bb.extent         = {64u, 48u};
        bb.target         = ctx.target;
        bb.color          = ctx.target.color;
        bb.sceneDepth     = {1u, 2u};
        bb.reverseDepth   = true;
        bb.frameExposure  = aurora::ComputeSceneFrameExposure(vs, true);
        bb.mediumLighting = {{1u, 4u}, {1u, 5u}, {1u, 6u}, {1u, 7u}};

        ctx.rasterPasses.clear();
        const auto res = feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, bb.MakeStageViewContext(view),
                                              std::get<aurora::FrameExtensionPayload>(analyticEncoded));
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(res))
            << (std::holds_alternative<aurora::FrameError>(res) ? std::get<aurora::FrameError>(res).message : "");
        ASSERT_FALSE(ctx.rasterPasses.empty());
        for (const auto &pass : ctx.rasterPasses) {
            for (const auto &draw : pass.draws) {
                const auto expVec = ctx.ReadEnvironmentExposure(draw);
                ASSERT_TRUE(expVec.has_value());
                EXPECT_FLOAT_EQ(expVec->x, bb.frameExposure.preExposure);
                EXPECT_FLOAT_EQ(expVec->y, bb.frameExposure.invPreExposure);
                EXPECT_FLOAT_EQ(expVec->z, 0.f);
                EXPECT_FLOAT_EQ(expVec->w, 0.f);
            }
        }
    }

    // Case 3: Legacy Build() path populates gEnvironment.exposure from blackboard frameExposure.
    {
        EnvironmentSettings analyticSettings{};
        analyticSettings.values.fog.extinction = 0.01f;
        analyticSettings.values.physical.steps = 0u;
        const auto analyticEncoded             = EncodeEnvironment(analyticSettings, {0u, 1u}, 0.0);
        ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(analyticEncoded));

        aurora::SceneViewSettings vs{.hdr = 1u, .exposure = 3.f, .exposureMode = aurora::RenderExposureMode::RELATIVE_STOPS};
        aurora::SceneBlackboard   bb{};
        bb.hdr            = true;
        bb.extent         = {64u, 48u};
        bb.target         = ctx.target;
        bb.color          = ctx.target.color;
        bb.sceneDepth     = {1u, 2u};
        bb.frameExposure  = aurora::ComputeSceneFrameExposure(vs, true);
        bb.mediumLighting = {{1u, 4u}, {1u, 5u}, {1u, 6u}, {1u, 7u}};

        aurora::SceneRenderStageContext legacyStage{.view = view};
        legacyStage.color          = ctx.target.color;
        legacyStage.depth          = {1u, 2u};
        legacyStage.extent         = {64u, 48u};
        legacyStage.preExposure    = bb.frameExposure.preExposure;
        legacyStage.invPreExposure = bb.frameExposure.invPreExposure;
        legacyStage.blackboard     = &bb;

        ctx.rasterPasses.clear();
        const auto res = feature.Build(ctx, legacyStage, std::get<aurora::FrameExtensionPayload>(analyticEncoded));
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(res))
            << (std::holds_alternative<aurora::FrameError>(res) ? std::get<aurora::FrameError>(res).message : "");
        ASSERT_FALSE(ctx.rasterPasses.empty());
        for (const auto &pass : ctx.rasterPasses) {
            for (const auto &draw : pass.draws) {
                const auto expVec = ctx.ReadEnvironmentExposure(draw);
                ASSERT_TRUE(expVec.has_value());
                EXPECT_FLOAT_EQ(expVec->x, 8.f);
                EXPECT_FLOAT_EQ(expVec->y, 0.125f);
                EXPECT_FLOAT_EQ(expVec->z, 0.f);
                EXPECT_FLOAT_EQ(expVec->w, 0.f);
            }
        }
    }
}

TEST(WeatherPreExposureBlindTest, EnvironmentShaderEntriesCompileCleanlyAcrossTargets)
{
    const auto                  files = MakeWeatherShaderFiles();
    aurora::ShaderCompilerSlang compiler;
    std::string                 source;
    ASSERT_TRUE(files->ReadFile("weather/Environment.slang", source));

#if defined(_WIN32)
    constexpr aurora::ShaderTarget kTargets[] = {aurora::ShaderTarget::SPIRV, aurora::ShaderTarget::DXIL, aurora::ShaderTarget::MSL};
#else
    constexpr aurora::ShaderTarget kTargets[] = {aurora::ShaderTarget::SPIRV, aurora::ShaderTarget::MSL};
#endif
    const std::array<std::pair<const char *, aurora::ShaderStageFlagBit>, 5> entries{{
        {"VSMain", aurora::ShaderStageFlagBit::VS},
        {"FSMain", aurora::ShaderStageFlagBit::FS},
        {"FSIntegrate", aurora::ShaderStageFlagBit::FS},
        {"FSResolve", aurora::ShaderStageFlagBit::FS},
        {"FSReactive", aurora::ShaderStageFlagBit::FS},
    }};
    for (const aurora::ShaderTarget target : kTargets) {
        for (const auto &[entry, stage] : entries) {
            SCOPED_TRACE(entry);
            aurora::ShaderCompileDesc desc{};
            desc.source     = source;
            desc.sourcePath = "weather/Environment.slang";
            desc.entry      = entry;
            desc.stage      = stage;
            desc.target     = target;
            desc.fileSystem = files.get();
            aurora::ShaderCompileResult out{};
            EXPECT_TRUE(compiler.Compile(desc, out)) << out.errorInfo;
        }
    }
}
