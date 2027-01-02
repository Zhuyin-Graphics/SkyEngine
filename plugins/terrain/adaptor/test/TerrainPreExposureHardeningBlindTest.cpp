//
// Blind TDD tests for TerrainRenderFeature photometric sun normalization, duplicate height-fog
// suppression when Weather medium pass is active, Frame Pre-Exposure propagation, and shader compilation.
//

#include "TerrainPass.h"

#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/SceneViewSettings.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/math/Matrix4.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>
#include <terrain/TerrainRenderSink.h>
#include <terrain/adaptor/TerrainRenderFeature.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::terrain;

namespace {

    constexpr float kPi = 3.14159265358979323846f;

    Matrix4 MakeForwardPerspectiveZeroToOne(float fovyRadians, float aspect, float nearZ, float farZ)
    {
        const float invHalfTan = std::cos(0.5f * fovyRadians) / std::sin(0.5f * fovyRadians);
        Matrix4     ret{};
        ret[0][0] = invHalfTan / aspect;
        ret[1][1] = invHalfTan;
        ret[2][2] = -farZ / (farZ - nearZ);
        ret[2][3] = -1.f;
        ret[3][2] = -(farZ * nearZ) / (farZ - nearZ);
        return ret;
    }

    std::shared_ptr<aurora::ShaderFileSystem> MakeTerrainShaderFiles()
    {
        auto fs = std::make_shared<aurora::ShaderFileSystem>();
        fs->AddSearchPath(AURORA_SHADER_ASSET_DIR);
        fs->AddSearchPath(TERRAIN_SHADER_ASSET_DIR);
        return fs;
    }

    class TerrainPreExposureBuildContext final : public aurora::FrameGraphBuildContext {
        class PrepareAdapter final : public aurora::FrameFeaturePrepareContext {
        public:
            explicit PrepareAdapter(TerrainPreExposureBuildContext &o) : owner(o)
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
            std::variant<aurora::FrameError, aurora::BufferHandle> CreatePersistentBuffer(const aurora::Buffer::Descriptor &desc) override
            {
                const aurora::BufferHandle h{owner.nextBufId++, 1u};
                aurora::BackendBufferDesc  bd{};
                bd.size                       = desc.size;
                bd.usage                      = desc.usage;
                bd.memory                     = desc.memory;
                owner.persistentBufs[h.index] = {bd, std::vector<uint8_t>(static_cast<size_t>(desc.size), 0u)};
                return h;
            }
            aurora::FrameOperationResult DestroyPersistentBuffer(aurora::BufferHandle handle) override
            {
                owner.persistentBufs.erase(handle.index);
                return aurora::FrameOperationComplete{};
            }
            aurora::FrameOperationResult WritePersistentBuffer(aurora::BufferHandle handle, uint64_t offset, std::span<const std::byte> data) override
            {
                const auto it = owner.persistentBufs.find(handle.index);
                if (it == owner.persistentBufs.end() || offset + data.size() > it->second.second.size()) {
                    return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, "Out of bounds persistent write"};
                }
                if (!data.empty()) {
                    std::memcpy(it->second.second.data() + offset, data.data(), data.size());
                }
                return aurora::FrameOperationComplete{};
            }
            std::optional<aurora::BackendBufferDesc> GetBufferDesc(aurora::BufferHandle handle) const noexcept override
            {
                const auto it = owner.persistentBufs.find(handle.index);
                return it == owner.persistentBufs.end() ? std::nullopt : std::optional{it->second.first};
            }

        private:
            TerrainPreExposureBuildContext &owner;
        };

    public:
        TerrainPreExposureBuildContext()
        {
            inputs.prepared = frame;
            inputs.slot     = {0u, 1u};
            target.output   = {{0u, 1u}, 1u, {64u, 64u}, aurora::PixelFormat::RGBA16_SFLOAT};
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
            return aurora::RasterBufferRange{{graphId, nextHandle++}, 0u, bytes.size()};
        }

        std::variant<aurora::FrameError, aurora::RasterUniformBinding>
        WriteUniform(uint32_t set, uint32_t binding, std::span<const std::byte> bytes, aurora::ShaderResourceType) override
        {
            const uint32_t id = nextHandle++;
            uniformBytes[id].assign(bytes.begin(), bytes.end());
            return aurora::RasterUniformBinding{set, binding, {{graphId, id}, 0u, bytes.size()}, 0u};
        }

        uint64_t GetGraphId() const noexcept override
        {
            return graphId;
        }

        std::variant<aurora::FrameError, aurora::GraphBufferHandle> CreateBuffer(const aurora::Buffer::Descriptor &) override
        {
            return aurora::GraphBufferHandle{graphId, nextHandle++};
        }

        std::variant<aurora::FrameError, aurora::GraphImageHandle> CreateImage(const aurora::Image::Descriptor &) override
        {
            return aurora::GraphImageHandle{graphId, nextHandle++};
        }

        std::variant<aurora::FrameError, aurora::GraphBufferHandle>
        ImportBuffer(aurora::BufferHandle, aurora::CopyBufferState, aurora::CopyBufferState, bool) override
        {
            return aurora::GraphBufferHandle{graphId, nextHandle++};
        }

        std::variant<aurora::FrameError, aurora::FramePersistentImage> CreatePersistentImage(const aurora::Image::Descriptor &) override
        {
            return aurora::FramePersistentImage{};
        }

        std::variant<aurora::FrameError, aurora::FrameImportedImage> ImportPersistentImage(const aurora::FramePersistentImage &,
                                                                                           aurora::ImageLayout) override
        {
            return aurora::FrameImportedImage{{graphId, nextHandle++}, true};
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

        std::optional<Vector4> ReadTerrainField(const aurora::RasterDraw &draw, std::string_view memberName) const noexcept
        {
            if (draw.groups.size() <= 1u || !draw.groups[1u].group)
                return std::nullopt;
            for (const auto &buf : draw.groups[1u].group->GetData().buffers) {
                if (buf.binding != 0u)
                    continue;
                const auto it = uniformBytes.find(buf.range.buffer.index);
                if (it == uniformBytes.end())
                    return std::nullopt;
                const auto &refl = shared::GetTerrainClipmapPassReflection();
                for (const auto &block : refl.blocks) {
                    if (block.set != 1u || block.binding != 0u)
                        continue;
                    for (const auto &m : block.members) {
                        if (m.name == memberName && m.offset + sizeof(Vector4) <= it->second.size()) {
                            Vector4 out{};
                            std::memcpy(&out, it->second.data() + m.offset, sizeof(Vector4));
                            return out;
                        }
                    }
                }
            }
            return std::nullopt;
        }

        PrepareAdapter                                                                 prepareAdapter{*this};
        std::shared_ptr<aurora::PreparedFrame>                                         frame = std::make_shared<aurora::PreparedFrame>();
        aurora::FrameBuildInputs                                                       inputs;
        aurora::FrameRenderTarget                                                      target;
        aurora::RendererInfo                                                           info{.backend = aurora::API::VULKAN};
        uint64_t                                                                       graphId      = 1u;
        uint32_t                                                                       nextHandle   = 10u;
        uint32_t                                                                       nextShaderId = 1u;
        uint32_t                                                                       nextBufId    = 1u;
        std::unordered_map<uint32_t, std::shared_ptr<aurora::ShaderReflection>>        shaderReflections;
        std::unordered_map<uint32_t, std::shared_ptr<aurora::ShaderParameterTable>>    shaderTables;
        std::map<uint32_t, std::pair<aurora::BackendBufferDesc, std::vector<uint8_t>>> persistentBufs;
        std::unordered_map<uint32_t, std::vector<std::byte>>                           uniformBytes;
        std::vector<aurora::FrameRasterPass>                                           rasterPasses;
    };

    TerrainRenderSnapshot MakeVisibleTerrainSnapshot(const Uuid &worldId)
    {
        TerrainRenderSnapshot snap{};
        snap.worldId                  = worldId;
        snap.revision                 = 1u;
        snap.resetAll                 = true;
        snap.meta.tileSize            = 16u;
        snap.meta.resolution          = 2.f;
        snap.meta.tileCountX          = 1u;
        snap.meta.tileCountY          = 1u;
        snap.meta.layerCount          = 4u;
        snap.meta.lodCount            = 1u;
        snap.meta.origin              = Vector3{-16.f, -4.f, -36.f};
        snap.material.preferGpuDriven = false;

        TerrainRenderTileLodData tile{};
        tile.coord      = TerrainTileCoord{0, 0};
        tile.lod        = 0u;
        tile.vertexSize = snap.meta.GetLodVertexSize(0u);
        tile.minHeight  = 0.f;
        tile.maxHeight  = 4.f;
        tile.heights.assign(static_cast<size_t>(tile.vertexSize) * static_cast<size_t>(tile.vertexSize), 2.f);
        tile.splatRgba.assign(static_cast<size_t>(tile.vertexSize) * static_cast<size_t>(tile.vertexSize) * 4u, 255u);
        snap.addedOrUpdated.push_back(std::move(tile));
        return snap;
    }

} // namespace

TEST(TerrainPreExposureHardeningBlindTest, TerrainPassDeclaresExposureInStructAndReflection)
{
    shared::TerrainPassParams params{};
    params.exposure = {0.25f, 4.f, 0.f, 0.f};
    EXPECT_FLOAT_EQ(params.exposure.x, 0.25f);
    EXPECT_FLOAT_EQ(params.exposure.y, 4.f);

    const auto &refl  = shared::GetTerrainClipmapPassReflection();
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

TEST(TerrainPreExposureHardeningBlindTest, NormalizesPhotometricSunSuppressesDuplicateFogAndPopulatesExposure)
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
    shaderRes.sources = MakeTerrainShaderFiles();

    const aurora::ViewportId vp{0u, 1u};
    const auto               encoded = EncodeTerrainRenderSnapshot(MakeVisibleTerrainSnapshot(Uuid::Create()), vp);
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto &payload = std::get<aurora::FrameExtensionPayload>(encoded);

    TerrainPreExposureBuildContext ctx;
    TerrainRenderFeature           feature(shaderRes);

    aurora::PreparedViewData view{};
    view.id                  = {0u, 1u};
    view.view.scene          = {0u, 1u};
    view.view.output         = vp;
    view.view.view           = aurora::RenderIdentityMatrix();
    view.view.projection     = MakeForwardPerspectiveZeroToOne(kPi * 0.5f, 1.f, 0.1f, 200.f);
    view.view.cameraPosition = Vector3{0.f, 0.f, 0.f};

    ctx.frame->packetSequence = 1u;
    ctx.frame->views          = {view};
    ctx.frame->extensions     = {payload};
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnPrepare(ctx)));

    const auto runOpaquePass = [&](const aurora::SceneStageViewContext &stageView, uint64_t seq) {
        ctx.frame->packetSequence = seq;
        ctx.graphId               = seq;
        ctx.rasterPasses.clear();
        const auto pre = feature.OnBuildStage(aurora::RenderStage::PRE_VIEW_COMPUTE, ctx, stageView, payload);
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(pre))
            << (std::holds_alternative<aurora::FrameError>(pre) ? std::get<aurora::FrameError>(pre).message : "");
        const auto opq = feature.OnBuildStage(aurora::RenderStage::OPAQUE, ctx, stageView, payload);
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(opq))
            << (std::holds_alternative<aurora::FrameError>(opq) ? std::get<aurora::FrameError>(opq).message : "");
        feature.OnFrameCommitted(seq);
    };

    // Case 1: PHOTOMETRIC 120,000 lux sun + sceneMediumPassActive = true + EV100 pre-exposure.
    {
        aurora::PreparedPointLight sun{};
        sun.light.kind      = aurora::RenderLightKind::DIRECTIONAL;
        sun.light.unit      = aurora::RenderLightUnit::PHOTOMETRIC;
        sun.light.color     = {1.f, 0.95f, 0.9f};
        sun.light.intensity = 120000.f;
        sun.light.direction = {0.f, -1.f, 0.f};
        view.lights         = {sun};

        aurora::SceneViewSettings vs{.hdr = 1u, .exposure = 15.f, .exposureMode = aurora::RenderExposureMode::EV100};
        aurora::SceneHeightFog    fog{};
        fog.extinction = 0.02f;

        aurora::SceneBlackboard bb{};
        bb.hdr                    = true;
        bb.extent                 = {64u, 64u};
        bb.color                  = ctx.target.color;
        bb.sceneDepth             = {1u, 2u};
        bb.jitteredViewProjection = view.view.projection * view.view.view;
        bb.stableViewProjection   = bb.jitteredViewProjection;
        bb.frameExposure          = aurora::ComputeSceneFrameExposure(vs, true);
        bb.medium                 = fog;
        bb.sceneMediumPassActive  = true;

        runOpaquePass(bb.MakeStageViewContext(view), 1u);
        ASSERT_FALSE(ctx.rasterPasses.empty());
        ASSERT_FALSE(ctx.rasterPasses.back().draws.empty());

        const auto &draw   = ctx.rasterPasses.back().draws[0];
        const auto  sunDir = ctx.ReadTerrainField(draw, "sunDirection");
        const auto  med    = ctx.ReadTerrainField(draw, "medium");
        const auto  expVec = ctx.ReadTerrainField(draw, "exposure");
        ASSERT_TRUE(sunDir.has_value() && med.has_value() && expVec.has_value());

        EXPECT_NEAR(sunDir->w, 120000.f / aurora::PHYSICAL_LUMINANCE_SCALE, 1e-4f);
        EXPECT_FLOAT_EQ(med->x, 0.f);
        EXPECT_FLOAT_EQ(expVec->x, bb.frameExposure.preExposure);
        EXPECT_FLOAT_EQ(expVec->y, bb.frameExposure.invPreExposure);
        EXPECT_FLOAT_EQ(expVec->z, 0.f);
        EXPECT_FLOAT_EQ(expVec->w, 0.f);
    }

    // Case 2: LEGACY_RELATIVE directional sun is NOT scaled by 1/PHYSICAL_LUMINANCE_SCALE; fog preserved when sceneMediumPassActive == false.
    {
        aurora::PreparedPointLight sun{};
        sun.light.kind      = aurora::RenderLightKind::DIRECTIONAL;
        sun.light.unit      = aurora::RenderLightUnit::LEGACY_RELATIVE;
        sun.light.color     = {1.f, 1.f, 1.f};
        sun.light.intensity = 3.5f;
        sun.light.direction = {0.f, -1.f, 0.f};
        view.lights         = {sun};

        aurora::SceneHeightFog fog{};
        fog.extinction = 0.02f;

        aurora::SceneBlackboard bb{};
        bb.hdr                    = true;
        bb.extent                 = {64u, 64u};
        bb.color                  = ctx.target.color;
        bb.sceneDepth             = {2u, 2u};
        bb.jitteredViewProjection = view.view.projection * view.view.view;
        bb.stableViewProjection   = bb.jitteredViewProjection;
        bb.medium                 = fog;
        bb.sceneMediumPassActive  = false;

        runOpaquePass(bb.MakeStageViewContext(view), 2u);
        ASSERT_FALSE(ctx.rasterPasses.empty());
        ASSERT_FALSE(ctx.rasterPasses.back().draws.empty());

        const auto &draw   = ctx.rasterPasses.back().draws[0];
        const auto  sunDir = ctx.ReadTerrainField(draw, "sunDirection");
        const auto  med    = ctx.ReadTerrainField(draw, "medium");
        ASSERT_TRUE(sunDir.has_value() && med.has_value());

        EXPECT_FLOAT_EQ(sunDir->w, 3.5f);
        EXPECT_FLOAT_EQ(med->x, 0.02f);
    }

    // Case 3: Null blackboard falls back to viewStage.preExposure / invPreExposure / sceneMediumPassActive.
    {
        aurora::SceneStageViewContext stageView{.view = view};
        stageView.color                  = ctx.target.color;
        stageView.depth                  = {3u, 2u};
        stageView.extent                 = {64u, 64u};
        stageView.jitteredViewProjection = view.view.projection * view.view.view;
        stageView.stableViewProjection   = stageView.jitteredViewProjection;
        stageView.preExposure            = 0.125f;
        stageView.invPreExposure         = 8.f;
        stageView.sceneMediumPassActive  = true;
        stageView.blackboard             = nullptr;

        runOpaquePass(stageView, 3u);
        ASSERT_FALSE(ctx.rasterPasses.empty());
        ASSERT_FALSE(ctx.rasterPasses.back().draws.empty());

        const auto &draw   = ctx.rasterPasses.back().draws[0];
        const auto  med    = ctx.ReadTerrainField(draw, "medium");
        const auto  expVec = ctx.ReadTerrainField(draw, "exposure");
        ASSERT_TRUE(med.has_value() && expVec.has_value());
        EXPECT_FLOAT_EQ(med->x, 0.f);
        EXPECT_FLOAT_EQ(expVec->x, 0.125f);
        EXPECT_FLOAT_EQ(expVec->y, 8.f);
    }

    feature.OnRetired();
}

TEST(TerrainPreExposureHardeningBlindTest, TerrainClipmapShaderCompilesAcrossTargets)
{
    const auto                  files = MakeTerrainShaderFiles();
    aurora::ShaderCompilerSlang compiler;
    std::string                 source;
    ASSERT_TRUE(files->ReadFile("terrain/TerrainClipmap.slang", source));

#if defined(_WIN32)
    constexpr aurora::ShaderTarget kTargets[] = {aurora::ShaderTarget::SPIRV, aurora::ShaderTarget::DXIL, aurora::ShaderTarget::MSL};
#else
    constexpr aurora::ShaderTarget kTargets[] = {aurora::ShaderTarget::SPIRV, aurora::ShaderTarget::MSL};
#endif
    const std::array<std::pair<const char *, aurora::ShaderStageFlagBit>, 3> entries{{
        {"VSMain", aurora::ShaderStageFlagBit::VS},
        {"FSMain", aurora::ShaderStageFlagBit::FS},
        {"FSDepth", aurora::ShaderStageFlagBit::FS},
    }};
    for (const aurora::ShaderTarget target : kTargets) {
        for (const auto &[entry, stage] : entries) {
            SCOPED_TRACE(entry);
            aurora::ShaderCompileDesc desc{};
            desc.source     = source;
            desc.sourcePath = "terrain/TerrainClipmap.slang";
            desc.entry      = entry;
            desc.stage      = stage;
            desc.target     = target;
            desc.fileSystem = files.get();
            aurora::ShaderCompileResult out{};
            EXPECT_TRUE(compiler.Compile(desc, out)) << out.errorInfo;
        }
    }
}
