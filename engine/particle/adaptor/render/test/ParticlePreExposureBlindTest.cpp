//
// Blind TDD tests for Particle Sprite, Mesh, and Ribbon Frame Pre-Exposure propagation
// and particle render shader compilation.
//

#include "ParticleMeshPass.h"
#include "ParticleRibbonPass.h"
#include "ParticleSpritePass.h"

#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/SceneViewSettings.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderTechnique.h>
#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>
#include <particle/ParticleCompiler.h>
#include <particle/ParticleRenderTypes.h>
#include <particle/render/ParticleRenderFeature.h>
#include <particle/render/ParticleRenderPayload.h>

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
using namespace sky::particle;

namespace {

    class ParticlePreExposureBuildContext final : public aurora::FrameGraphBuildContext {
        class PrepareAdapter final : public aurora::FrameFeaturePrepareContext {
        public:
            explicit PrepareAdapter(ParticlePreExposureBuildContext &o) : owner(o)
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

        private:
            ParticlePreExposureBuildContext &owner;
        };

    public:
        ParticlePreExposureBuildContext()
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
            return aurora::GraphImageHandle{graphId, 9u};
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

        std::variant<aurora::FrameError, aurora::FramePersistentBuffer>
        CreatePersistentBuffer(const aurora::Buffer::Descriptor &desc) override
        {
            return MakePersistentBuffer(aurora::BufferHandle{nextBufId++, 1u}, desc);
        }

        std::variant<aurora::FrameError, aurora::FrameImportedBuffer>
        ImportPersistentBuffer(const aurora::FramePersistentBuffer &, aurora::CopyBufferState) override
        {
            return aurora::FrameImportedBuffer{{graphId, nextHandle++}, false};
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

        std::optional<std::pair<std::string, Vector4>> ReadDrawBlockExposure(const aurora::RasterDraw &draw) const noexcept
        {
            const auto refl = GetShaderReflection(draw.shader);
            if (!refl || draw.groups.size() <= 1u || !draw.groups[1u].group)
                return std::nullopt;
            for (const auto &buf : draw.groups[1u].group->GetData().buffers) {
                if (buf.binding != 0u)
                    continue;
                const auto it = uniformBytes.find(buf.range.buffer.index);
                if (it == uniformBytes.end())
                    return std::nullopt;
                for (const auto &block : refl->blocks) {
                    if (block.set != 1u || block.binding != 0u)
                        continue;
                    for (const auto &m : block.members) {
                        if (m.name == "exposure" && m.offset + sizeof(Vector4) <= it->second.size()) {
                            Vector4 out{};
                            std::memcpy(&out, it->second.data() + m.offset, sizeof(Vector4));
                            return std::pair{block.name, out};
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
        uint32_t                                                                       nextHandle   = 20u;
        uint32_t                                                                       nextShaderId = 1u;
        uint32_t                                                                       nextBufId    = 1u;
        std::unordered_map<uint32_t, std::shared_ptr<aurora::ShaderReflection>>        shaderReflections;
        std::unordered_map<uint32_t, std::shared_ptr<aurora::ShaderParameterTable>>    shaderTables;
        std::map<uint32_t, std::pair<aurora::BackendBufferDesc, std::vector<uint8_t>>> persistentBufs;
        std::unordered_map<uint32_t, std::vector<std::byte>>                           uniformBytes;
        std::vector<aurora::FrameRasterPass>                                           rasterPasses;
    };

    aurora::FrameExtensionPayload MakeAllThreeRenderersPayload(aurora::ViewportId vp)
    {
        const Uuid texId = Uuid::Create();

        ParticleRenderFrame frame{};
        frame.world    = Uuid::Create();
        frame.revision = 1u;

        CpuParticleSimFrame cpu{};
        cpu.instanceId = Uuid::Create();
        for (uint32_t i = 0u; i < 4u; ++i) {
            ParticleState p{};
            p.position = {static_cast<float>(i), 1.f, -5.f};
            p.velocity = {1.f, 0.f, 0.f};
            p.age      = 0.1f * static_cast<float>(i + 1u);
            p.lifetime = 2.f;
            p.size     = 0.5f;
            p.color    = {1.f, 0.8f, 0.4f, 1.f};
            cpu.states.push_back(p);
        }

        // 1. Sprite renderer
        {
            CompiledRenderer sprite{};
            sprite.name    = Name("sprite");
            sprite.type    = ParticleRendererType::SPRITE;
            sprite.blend   = ParticleBlendMode::ALPHA;
            sprite.texture = texId;
            GpuSpriteRenderParams sp{};
            AppendGpuParamBlock(sprite.paramBlock, sp);
            cpu.renderers.push_back(std::move(sprite));
        }

        // 2. Mesh renderer (procedural CUBE primitive)
        {
            CompiledRenderer mesh{};
            mesh.name    = Name("mesh");
            mesh.type    = ParticleRendererType::MESH;
            mesh.blend   = ParticleBlendMode::ALPHA;
            mesh.texture = texId;
            GpuMeshRenderParams mp{};
            mp.flags.x = static_cast<float>(ParticleMeshPrimitive::CUBE);
            AppendGpuParamBlock(mesh.paramBlock, mp);
            cpu.renderers.push_back(std::move(mesh));
        }

        // 3. Ribbon renderer
        {
            CompiledRenderer ribbon{};
            ribbon.name    = Name("ribbon");
            ribbon.type    = ParticleRendererType::RIBBON;
            ribbon.blend   = ParticleBlendMode::ALPHA;
            ribbon.texture = texId;
            GpuRibbonRenderParams rp{{0.25f, 1.f, 1.f, 0.f}};
            AppendGpuParamBlock(ribbon.paramBlock, rp);
            cpu.renderers.push_back(std::move(ribbon));
        }

        frame.cpuFrames.push_back(std::move(cpu));

        const std::array<ParticleRenderTexture, 1> textures{{{texId, {texId, 1u, 3u}}}};
        const auto                                 encoded = EncodeParticleRenderSnapshot(frame, vp, textures);
        EXPECT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
        return std::get<aurora::FrameExtensionPayload>(encoded);
    }

    bool ReflectionHasFloat4Member(const aurora::ShaderReflection &refl, uint32_t set, uint32_t binding, std::string_view name)
    {
        for (const auto &block : refl.blocks) {
            if (block.set != set || block.binding != binding)
                continue;
            for (const auto &m : block.members) {
                if (m.name == name && m.scalarType == aurora::ShaderScalarType::FLOAT && m.cols == 4u)
                    return true;
            }
        }
        return false;
    }

} // namespace

TEST(ParticlePreExposureBlindTest, AllThreePassHeadersDeclareExposureInStructAndReflection)
{
    shared::ParticleSpriteParams sp{};
    sp.exposure = {0.5f, 2.f, 0.f, 0.f};
    EXPECT_FLOAT_EQ(sp.exposure.x, 0.5f);

    shared::ParticleMeshParams mp{};
    mp.exposure = {0.25f, 4.f, 0.f, 0.f};
    EXPECT_FLOAT_EQ(mp.exposure.x, 0.25f);

    shared::ParticleRibbonParams rp{};
    rp.exposure = {0.125f, 8.f, 0.f, 0.f};
    EXPECT_FLOAT_EQ(rp.exposure.x, 0.125f);

    EXPECT_TRUE(ReflectionHasFloat4Member(shared::GetParticleSpritePassReflection(), 1u, 0u, "exposure"));
    EXPECT_TRUE(ReflectionHasFloat4Member(shared::GetParticleMeshPassReflection(), 1u, 0u, "exposure"));
    EXPECT_TRUE(ReflectionHasFloat4Member(shared::GetParticleRibbonPassReflection(), 1u, 0u, "exposure"));
}

#ifdef PARTICLE_TEST_BUNDLE
TEST(ParticlePreExposureBlindTest, SpriteMeshAndRibbonBackendsPopulateExposureFromBlackboardAndCompile)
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

    NativeFileSystem bundle{FilePath(PARTICLE_TEST_BUNDLE)};
    const auto       loaded = aurora::LoadShaderResources(bundle, aurora::API::VULKAN, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);
    const auto &resources = std::get<aurora::ShaderResources>(loaded);

    // 1. Verify all 3 particle render shaders compile cleanly and reflect exposure in their uniform blocks.
    const std::array<std::pair<const char *, const char *>, 3> shaderChecks{{
        {"particle/ParticleSpriteRender.slang", "gParticleSprite"},
        {"particle/ParticleMeshRender.slang", "gParticleMesh"},
        {"particle/ParticleRibbonRender.slang", "gParticleRibbon"},
    }};
    for (const auto &[path, blockName] : shaderChecks) {
        for (const char *frag : {"FSMain", "FSReactive"}) {
            SCOPED_TRACE(std::string(path) + "::" + frag);
            aurora::ShaderTechnique tech{.vertex = {path, "VSMain"}, .fragment = {path, frag}};
            const auto              compiled = aurora::CompileShaderTechnique(resources, aurora::API::VULKAN, tech);
            ASSERT_TRUE(std::holds_alternative<aurora::RenderTechniqueData>(compiled)) << std::get<aurora::RendererError>(compiled).message;
            const auto &prog = std::get<aurora::RenderTechniqueData>(compiled);
            EXPECT_TRUE(prog.vertex && prog.fragment);
            if (std::string_view(frag) == "FSMain") {
                EXPECT_TRUE(ReflectionHasFloat4Member(prog.reflection, 1u, 0u, "exposure")) << blockName;
            }
        }
    }

    // 2. Drive ParticleRenderFeature with Sprite + Mesh + Ribbon renderers and assert exposure on all 3 draws.
    ParticlePreExposureBuildContext ctx;
    ParticleRenderFeature           feature(resources);
    const aurora::ViewportId        vp{0u, 1u};
    const auto                      payload = MakeAllThreeRenderersPayload(vp);

    aurora::PreparedViewData view{};
    view.id                  = {0u, 1u};
    view.view.scene          = {0u, 1u};
    view.view.output         = vp;
    view.view.view           = aurora::RenderIdentityMatrix();
    view.view.projection     = aurora::RenderIdentityMatrix();
    view.view.cameraPosition = {0.f, 0.f, 0.f};

    ctx.frame->packetSequence = 1u;
    ctx.frame->views          = {view};
    ctx.frame->extensions     = {payload};
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.OnPrepare(ctx)));

    const auto checkAllThreeDraws = [&](float expectedPre, float expectedInv, const char *caseLabel) {
        SCOPED_TRACE(caseLabel);
        bool sawSprite = false;
        bool sawMesh   = false;
        bool sawRibbon = false;
        for (const auto &pass : ctx.rasterPasses) {
            for (const auto &draw : pass.draws) {
                const auto entry = ctx.ReadDrawBlockExposure(draw);
                if (!entry)
                    continue;
                if (entry->first == "gParticleSprite") {
                    sawSprite = true;
                } else if (entry->first == "gParticleMesh") {
                    sawMesh = true;
                } else if (entry->first == "gParticleRibbon") {
                    sawRibbon = true;
                } else {
                    continue;
                }
                EXPECT_FLOAT_EQ(entry->second.x, expectedPre) << entry->first;
                EXPECT_FLOAT_EQ(entry->second.y, expectedInv) << entry->first;
                EXPECT_FLOAT_EQ(entry->second.z, 0.f) << entry->first;
                EXPECT_FLOAT_EQ(entry->second.w, 0.f) << entry->first;
            }
        }
        EXPECT_TRUE(sawSprite);
        EXPECT_TRUE(sawMesh);
        EXPECT_TRUE(sawRibbon);
    };

    // Case A: OnBuildStage with EV100 = 15 preExposure.
    {
        aurora::SceneViewSettings     vs{.hdr = 1u, .exposure = 15.f, .exposureMode = aurora::RenderExposureMode::EV100};
        const auto                    fe = aurora::ComputeSceneFrameExposure(vs, true);
        aurora::SceneStageSlotTable   slots;
        aurora::SceneStageViewContext stageView{.view = view};
        stageView.extent                 = {64u, 64u};
        stageView.color                  = ctx.target.color;
        stageView.depth                  = {1u, 2u};
        stageView.jitteredViewProjection = aurora::RenderIdentityMatrix();
        stageView.stableViewProjection   = aurora::RenderIdentityMatrix();
        stageView.preExposure            = fe.preExposure;
        stageView.invPreExposure         = fe.invPreExposure;
        stageView.medium.lighting        = {{1u, 4u}, {1u, 5u}, {1u, 6u}, {1u, 7u}};
        stageView.slots                  = &slots;

        ctx.rasterPasses.clear();
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
            feature.OnBuildStage(aurora::RenderStage::PRE_VIEW_COMPUTE, ctx, stageView, payload)));
        ASSERT_TRUE(
            std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::TRANSPARENT, ctx, stageView, payload)));
        feature.OnFrameCommitted(1u);

        checkAllThreeDraws(fe.preExposure, fe.invPreExposure, "ev15-stage");
    }

    // Case B: OnBuildStage with clamped RELATIVE_STOPS = -16 preExposure.
    {
        aurora::SceneViewSettings     vs{.hdr = 1u, .exposure = -16.f, .exposureMode = aurora::RenderExposureMode::RELATIVE_STOPS};
        const auto                    fe = aurora::ComputeSceneFrameExposure(vs, true);
        aurora::SceneStageSlotTable   slots;
        aurora::SceneStageViewContext stageView{.view = view};
        stageView.extent                 = {64u, 64u};
        stageView.color                  = ctx.target.color;
        stageView.depth                  = {2u, 2u};
        stageView.jitteredViewProjection = aurora::RenderIdentityMatrix();
        stageView.stableViewProjection   = aurora::RenderIdentityMatrix();
        stageView.preExposure            = fe.preExposure;
        stageView.invPreExposure         = fe.invPreExposure;
        stageView.medium.lighting        = {{2u, 4u}, {2u, 5u}, {2u, 6u}, {2u, 7u}};
        stageView.slots                  = &slots;

        ctx.frame->packetSequence = 2u;
        ctx.graphId               = 2u;
        ctx.rasterPasses.clear();
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
            feature.OnBuildStage(aurora::RenderStage::PRE_VIEW_COMPUTE, ctx, stageView, payload)));
        ASSERT_TRUE(
            std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::TRANSPARENT, ctx, stageView, payload)));
        feature.OnFrameCommitted(2u);

        checkAllThreeDraws(std::exp2(-12.f), std::exp2(12.f), "stops-neg16-stage");
    }

    // Case C: OnBuildStage with RELATIVE_STOPS = +3 preExposure.
    {
        aurora::SceneViewSettings     vs{.hdr = 1u, .exposure = 3.f, .exposureMode = aurora::RenderExposureMode::RELATIVE_STOPS};
        const auto                    fe = aurora::ComputeSceneFrameExposure(vs, true);
        aurora::SceneStageSlotTable   slots;
        aurora::SceneStageViewContext stageView{.view = view};
        stageView.extent                 = {64u, 64u};
        stageView.color                  = ctx.target.color;
        stageView.depth                  = {3u, 2u};
        stageView.jitteredViewProjection = aurora::RenderIdentityMatrix();
        stageView.stableViewProjection   = aurora::RenderIdentityMatrix();
        stageView.preExposure            = fe.preExposure;
        stageView.invPreExposure         = fe.invPreExposure;
        stageView.medium.lighting        = {{3u, 4u}, {3u, 5u}, {3u, 6u}, {3u, 7u}};
        stageView.slots                  = &slots;

        ctx.frame->packetSequence = 3u;
        ctx.graphId               = 3u;
        ctx.rasterPasses.clear();
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
            feature.OnBuildStage(aurora::RenderStage::PRE_VIEW_COMPUTE, ctx, stageView, payload)));
        ASSERT_TRUE(
            std::holds_alternative<aurora::FrameOperationComplete>(feature.OnBuildStage(aurora::RenderStage::TRANSPARENT, ctx, stageView, payload)));
        feature.OnFrameCommitted(3u);

        checkAllThreeDraws(8.f, 0.125f, "stops-plus3-stage");
    }

    feature.OnRetired();
}
#endif
