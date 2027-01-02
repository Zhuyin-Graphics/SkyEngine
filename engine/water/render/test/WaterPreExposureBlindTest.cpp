//
// Blind TDD tests for WaterRenderFeature Frame Pre-Exposure propagation and WaterSurface.slang compilation.
//

#include "WaterSurfacePass.h"

#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/SceneViewSettings.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderTechnique.h>
#include <core/file/FileSystem.h>
#include <gtest/gtest.h>
#include <water/render/WaterRenderFeature.h>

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
#include <unordered_set>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::water;

namespace {

    class WaterPreExposureBuildContext final : public aurora::FrameGraphBuildContext {
        class PrepareAdapter final : public aurora::FrameFeaturePrepareContext {
        public:
            explicit PrepareAdapter(WaterPreExposureBuildContext &o) : owner(o)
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
            WaterPreExposureBuildContext &owner;
        };

    public:
        WaterPreExposureBuildContext()
        {
            prepared = std::make_shared<aurora::PreparedFrame>();
            prepared->extensions.push_back(aurora::FrameExtensionPayload{.conservativeRasterVisibility = true});
            inputs.prepared      = prepared;
            target.output        = {{0u, 1u}, 1u, {64u, 64u}, aurora::PixelFormat::RGBA16_SFLOAT};
            target.color         = {1u, 1u};
            view.view.output     = {0u, 1u};
            view.view.depthMode  = aurora::RenderDepthMode::REVERSE;
            view.view.view       = aurora::RenderIdentityMatrix();
            view.view.projection = aurora::RenderIdentityMatrix();

            aurora::Image::Descriptor colorDesc{};
            colorDesc.format               = aurora::PixelFormat::RGBA16_SFLOAT;
            colorDesc.extent               = {64u, 64u, 1u};
            colorDesc.usage                = aurora::ImageUsageFlagBit::RENDER_TARGET | aurora::ImageUsageFlagBit::SAMPLED;
            imageDescs[target.color.index] = colorDesc;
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
            const auto it = imageDescs.find(image.index);
            return it == imageDescs.end() ? std::nullopt : std::optional{it->second};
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
            if (!aurora::BuildShaderParameterTable(data.reflection, 1u, {}, *table, error))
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
            return graphId;
        }

        std::variant<aurora::FrameError, aurora::GraphBufferHandle> CreateBuffer(const aurora::Buffer::Descriptor &) override
        {
            return aurora::GraphBufferHandle{graphId, nextHandle++};
        }

        std::variant<aurora::FrameError, aurora::FramePersistentBuffer>
        CreatePersistentBuffer(const aurora::Buffer::Descriptor &desc) override
        {
            return MakePersistentBuffer(aurora::BufferHandle{nextHandle++, 1u}, desc);
        }

        std::variant<aurora::FrameError, aurora::FrameImportedBuffer>
        ImportPersistentBuffer(const aurora::FramePersistentBuffer &, aurora::CopyBufferState) override
        {
            return aurora::FrameImportedBuffer{{graphId, nextHandle++}, false};
        }

        std::variant<aurora::FrameError, aurora::GraphImageHandle> CreateImage(const aurora::Image::Descriptor &desc) override
        {
            const aurora::GraphImageHandle handle{graphId, nextHandle++};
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

        aurora::FrameOperationResult Compute(aurora::FrameComputePass) override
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

        std::optional<Vector4> ReadWaterSurfaceExposure(const aurora::RasterDraw &draw) const noexcept
        {
            if (draw.groups.size() <= 1u || !draw.groups[1u].group)
                return std::nullopt;
            for (const auto &buf : draw.groups[1u].group->GetData().buffers) {
                if (buf.binding != 0u)
                    continue;
                const auto it = uniformBytes.find(buf.range.buffer.index);
                if (it == uniformBytes.end())
                    return std::nullopt;
                const auto &refl = shared::GetWaterSurfacePassReflection();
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
        aurora::RendererInfo                                                        info{aurora::API::VULKAN, 2u, 1u, 1u};
        aurora::BackendCapabilities                                                 caps;
        std::shared_ptr<aurora::PreparedFrame>                                      prepared;
        aurora::FrameBuildInputs                                                    inputs;
        aurora::FrameRenderTarget                                                   target;
        aurora::PreparedViewData                                                    view;
        uint64_t                                                                    graphId    = 1u;
        uint32_t                                                                    nextHandle = 10u;
        std::unordered_map<uint32_t, std::shared_ptr<aurora::ShaderReflection>>     shaderReflections;
        std::unordered_map<uint32_t, std::shared_ptr<aurora::ShaderParameterTable>> shaderTables;
        std::unordered_map<uint32_t, aurora::Image::Descriptor>                     imageDescs;
        std::unordered_set<uint32_t>                                                transientImages;
        std::unordered_map<uint32_t, std::vector<std::byte>>                        uniformBytes;
        std::vector<aurora::FrameRasterPass>                                        rasterPasses;
    };

    WaterRenderFrame MakeMinimalRiverFrame()
    {
        WaterRenderFrame frame{};
        frame.enabled                        = true;
        frame.drawCount                      = 1u;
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

    const aurora::FrameRasterPass *FindPass(const std::vector<aurora::FrameRasterPass> &passes, std::string_view label)
    {
        for (const auto &pass : passes) {
            if (pass.profileLabel == label)
                return &pass;
        }
        return nullptr;
    }

} // namespace

TEST(WaterPreExposureBlindTest, WaterSurfacePassDeclaresExposureInStructAndReflection)
{
    shared::WaterSurfaceParams params{};
    params.exposure = {0.5f, 2.f, 0.f, 0.f};
    EXPECT_FLOAT_EQ(params.exposure.x, 0.5f);
    EXPECT_FLOAT_EQ(params.exposure.y, 2.f);

    const auto &refl  = shared::GetWaterSurfacePassReflection();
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

TEST(WaterPreExposureBlindTest, WaterRenderFeaturePopulatesExposureFromBlackboardAndStageFallback)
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

    NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
    const auto       loaded = aurora::LoadShaderResources(bundle, aurora::API::VULKAN, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);

    WaterPreExposureBuildContext ctx;
    WaterRenderFeature           feature(std::get<aurora::ShaderResources>(loaded));
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnPrepare(ctx)));

    const auto encoded = EncodeWaterFrame(MakeMinimalRiverFrame(), {0u, 1u});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto &payload = std::get<aurora::FrameExtensionPayload>(encoded);

    // Case 1: Computed EV100 preExposure on SceneStageViewContext drives gWaterSurface.exposure.
    {
        aurora::SceneViewSettings vs{.hdr = 1u, .exposure = 15.f, .exposureMode = aurora::RenderExposureMode::EV100};
        const auto                fe = aurora::ComputeSceneFrameExposure(vs, true);

        aurora::SceneStageViewContext stage{.view = ctx.view};
        stage.color          = ctx.target.color;
        stage.depth          = {1u, 2u};
        stage.extent         = {64u, 64u};
        stage.preExposure    = fe.preExposure;
        stage.invPreExposure = fe.invPreExposure;

        ctx.prepared->packetSequence = 1u;
        ctx.graphId                  = 1u;
        ctx.rasterPasses.clear();
        const auto res = feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload);
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(res))
            << (std::holds_alternative<aurora::FrameError>(res) ? std::get<aurora::FrameError>(res).message : "");
        feature.OnFrameCommitted(1u);

        const auto *surfacePass = FindPass(ctx.rasterPasses, "water.surface");
        ASSERT_NE(surfacePass, nullptr);
        ASSERT_FALSE(surfacePass->draws.empty());
        const auto expVec = ctx.ReadWaterSurfaceExposure(surfacePass->draws[0]);
        ASSERT_TRUE(expVec.has_value());
        EXPECT_FLOAT_EQ(expVec->x, fe.preExposure);
        EXPECT_FLOAT_EQ(expVec->y, fe.invPreExposure);
        EXPECT_FLOAT_EQ(expVec->z, 0.f);
        EXPECT_FLOAT_EQ(expVec->w, 0.f);
    }

    // Case 2: Explicit stage.preExposure / stage.invPreExposure override propagates identically.
    {
        aurora::SceneStageViewContext stage{.view = ctx.view};
        stage.color          = ctx.target.color;
        stage.depth          = {2u, 2u};
        stage.extent         = {64u, 64u};
        stage.preExposure    = 0.0625f;
        stage.invPreExposure = 16.f;

        ctx.prepared->packetSequence = 2u;
        ctx.graphId                  = 2u;
        ctx.rasterPasses.clear();
        const auto res = feature.OnBuildStage(aurora::RenderStage::SKY_AND_MEDIUM, ctx, stage, payload);
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(res))
            << (std::holds_alternative<aurora::FrameError>(res) ? std::get<aurora::FrameError>(res).message : "");
        feature.OnFrameCommitted(2u);

        const auto *surfacePass = FindPass(ctx.rasterPasses, "water.surface");
        ASSERT_NE(surfacePass, nullptr);
        ASSERT_FALSE(surfacePass->draws.empty());
        const auto expVec = ctx.ReadWaterSurfaceExposure(surfacePass->draws[0]);
        ASSERT_TRUE(expVec.has_value());
        EXPECT_FLOAT_EQ(expVec->x, 0.0625f);
        EXPECT_FLOAT_EQ(expVec->y, 16.f);
        EXPECT_FLOAT_EQ(expVec->z, 0.f);
        EXPECT_FLOAT_EQ(expVec->w, 0.f);
    }

    feature.OnRetired();
}

TEST(WaterPreExposureBlindTest, WaterSurfaceShaderCompilesForTileLocalReadZeroAndOne)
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

    NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
    const auto       loaded = aurora::LoadShaderResources(bundle, aurora::API::VULKAN, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);
    const auto &resources = std::get<aurora::ShaderResources>(loaded);

    for (const uint32_t tileLocalRead : {0u, 1u}) {
        SCOPED_TRACE(tileLocalRead);
        aurora::ShaderTechnique tech{.vertex = {"water/WaterSurface.slang", "VSMain"}, .fragment = {"water/WaterSurface.slang", "FSMain"}};
        tech.variant.entries.push_back({Name("AURORA_TILE_LOCAL_READ"), tileLocalRead, aurora::ShaderVariantType::BOOL});
        tech.variant.entries.push_back({Name("WATER_DEBUG_VIEW"), 0u, aurora::ShaderVariantType::BOOL});
        const auto compiled = aurora::CompileShaderTechnique(resources, aurora::API::VULKAN, tech);
        ASSERT_TRUE(std::holds_alternative<aurora::RenderTechniqueData>(compiled)) << std::get<aurora::RendererError>(compiled).message;
        const auto &prog = std::get<aurora::RenderTechniqueData>(compiled);
        EXPECT_TRUE(prog.vertex && prog.fragment);
    }
}
