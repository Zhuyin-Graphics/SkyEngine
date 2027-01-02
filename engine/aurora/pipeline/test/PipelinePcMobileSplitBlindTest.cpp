//
// Blind TDD tests for Aurora Desktop vs Mobile pipeline profile split, budgets,
// GlobalVariantLayout AURORA_MOBILE_PROFILE, ShadowCascadeLimits, Bloom/SceneCopy
// compact HDR, SceneRenderPipeline stage gating, and cross-target Slang GI stripping.
//

#include "GlobalBlock.h"
#include "OpaquePass.h"
#include "SceneBloomRenderer.h"
#include "SceneEnvironmentPass.h"
#include "SceneGiPass.h"
#include "SceneLightingPass.h"
#include "SceneObjectBatch.h"
#include "SceneShadow.h"
#include "SceneTransparentRenderer.h"
#include "ShaderSourcesFixture.h"
#include "ShadowPass.h"
#include "TransparentPass.h"

#include <aurora/backend/BackendTypes.h>
#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/pipeline/SceneBloom.h>
#include <aurora/pipeline/SceneDecal.h>
#include <aurora/pipeline/SceneGi.h>
#include <aurora/pipeline/ScenePostProcess.h>
#include <aurora/pipeline/SceneRenderFeature.h>
#include <aurora/pipeline/SceneRenderPipeline.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/ISceneGeometryResolver.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RendererTypes.h>
#include <aurora/resource/MaterialSchema.h>
#include <aurora/shader/GlobalVariantLayout.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderVariant.h>
#include <core/math/Matrix4.h>
#include <core/math/Vector3.h>
#include <core/name/Name.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    // Compile-time checks for ScenePipelineProfile contract in L0 RendererTypes.h.
    static_assert(std::is_same_v<std::underlying_type_t<ScenePipelineProfile>, uint8_t>);
    static_assert(static_cast<uint8_t>(ScenePipelineProfile::AUTO) == 0u);
    static_assert(static_cast<uint8_t>(ScenePipelineProfile::DESKTOP) == 1u);
    static_assert(static_cast<uint8_t>(ScenePipelineProfile::MOBILE) == 2u);
    static_assert(static_cast<uint8_t>(ScenePipelineProfile::END) == 3u);
    static_assert(IsValidScenePipelineProfile(ScenePipelineProfile::AUTO));
    static_assert(IsValidScenePipelineProfile(ScenePipelineProfile::DESKTOP));
    static_assert(IsValidScenePipelineProfile(ScenePipelineProfile::MOBILE));
    static_assert(!IsValidScenePipelineProfile(ScenePipelineProfile::END));
    static_assert(!IsValidScenePipelineProfile(static_cast<ScenePipelineProfile>(99u)));
    static_assert(ResolveScenePipelineProfile(ScenePipelineProfile::AUTO, false) == ScenePipelineProfile::DESKTOP);
    static_assert(ResolveScenePipelineProfile(ScenePipelineProfile::AUTO, true) == ScenePipelineProfile::MOBILE);
    static_assert(ResolveScenePipelineProfile(ScenePipelineProfile::DESKTOP, true) == ScenePipelineProfile::DESKTOP);
    static_assert(ResolveScenePipelineProfile(ScenePipelineProfile::MOBILE, false) == ScenePipelineProfile::MOBILE);

    constexpr std::array<const char *, 5> kGiResourceNames{
        "gSceneGi", "gGiIrradiance", "gGiDistance", "gGiVctVolume", "gGiSampler",
    };

    Matrix4 MakeLookAtView(const Vector3 &pos, const Vector3 &target, const Vector3 &worldUp = {0.f, 1.f, 0.f})
    {
        Vector3 f = target - pos;
        f.Normalize();
        Vector3 r = f.Cross(worldUp);
        r.Normalize();
        Vector3 u = r.Cross(f);
        u.Normalize();
        return {{r.x, u.x, -f.x, 0.f}, {r.y, u.y, -f.y, 0.f}, {r.z, u.z, -f.z, 0.f}, {-r.Dot(pos), -u.Dot(pos), f.Dot(pos), 1.f}};
    }

    Matrix4 MakePerspectiveStandard(float fovYRad, float aspect, float nearZ, float farZ)
    {
        const float cot   = 1.f / std::tan(fovYRad * 0.5f);
        const float depth = farZ / (nearZ - farZ);
        return {{cot / aspect, 0.f, 0.f, 0.f}, {0.f, cot, 0.f, 0.f}, {0.f, 0.f, depth, -1.f}, {0.f, 0.f, nearZ * depth, 0.f}};
    }

    void AppendReflectionSchema(ShaderReflection &dst, const ShaderReflection &src)
    {
        for (const auto &res : src.resources) {
            const bool dup = std::ranges::any_of(dst.resources, [&](const auto &e) { return e.set == res.set && e.binding == res.binding; });
            if (!dup) {
                dst.resources.push_back(res);
            }
        }
        for (const auto &blk : src.blocks) {
            const bool dup = std::ranges::any_of(dst.blocks, [&](const auto &e) { return e.set == blk.set && e.binding == blk.binding; });
            if (!dup) {
                dst.blocks.push_back(blk);
            }
        }
    }

    class EmptySceneGeometryResolver final : public ISceneGeometryResolver {
    public:
        SceneGeometryResult Resolve(std::span<const PreparedDrawPacket>) const override
        {
            return std::vector<ResolvedSceneGeometry>{};
        }
    };

    struct CreatedShaderRecord {
        std::string vertexPath;
        std::string vertexEntry;
        std::string fragmentPath;
        std::string fragmentEntry;
        std::string computePath;
        std::string computeEntry;
    };

    struct MockShaderEntry {
        std::shared_ptr<ShaderReflection>     reflection;
        std::shared_ptr<ShaderParameterTable> parameters;
    };

    struct RecordedMaterialResolve {
        MaterialInstanceResHandle instance;
        Name                      tag;
        bool                      hasPipelineValues = false;
        ShaderVariant             pipelineValues;
    };

    class PcMobileMockBuildContext final : public FrameGraphBuildContext {
        class PrepareAdapter final : public FrameFeaturePrepareContext {
        public:
            explicit PrepareAdapter(PcMobileMockBuildContext &o) : owner(o)
            {
            }
            RendererInfo GetRendererInfo() const override
            {
                return owner.info;
            }
            BackendCapabilities GetBackendCapabilities() const noexcept override
            {
                return owner.caps;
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
            std::variant<FrameError, BufferHandle> CreatePersistentBuffer(const Buffer::Descriptor &desc) override
            {
                owner.preparePersistentBufferDescs.push_back(desc);
                return BufferHandle{owner.nextHandle++, 1u};
            }

        private:
            PcMobileMockBuildContext &owner;
        };

    public:
        static constexpr MaterialInstanceResHandle kOpaqueMatHandle{1u, 1u};
        static constexpr MaterialInstanceResHandle kRefractiveMatHandle{2u, 1u};
        static constexpr MeshResHandle             kMeshHandle{1u, 1u};

        PcMobileMockBuildContext()
        {
            inputs.prepared = frame;
            inputs.slot     = {0, 1};
            target.output   = {{0, 1}, 1, {512, 512}, PixelFormat::RGBA8_UNORM};
            target.color    = {1, 1};
        }

        operator FrameFeaturePrepareContext &() noexcept
        {
            return prepareAdapter;
        }

        ShaderHandle RegisterSyntheticShader(ShaderReflection reflection)
        {
            reflection.kind         = ShaderReflectionKind::PROGRAM;
            reflection.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
            reflection.complete     = true;
            reflection.stages       = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
            for (auto &resource : reflection.resources) {
                resource.stages           = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
                resource.declarationOwner = "blind/pc-mobile";
                reflection.nativeBindings.push_back({resource.set, resource.binding, ShaderStageFlagBit::VS, resource.binding,
                                                     ShaderNativeCategory::DESCRIPTOR, resource.set, resource.count});
                reflection.nativeBindings.push_back({resource.set, resource.binding, ShaderStageFlagBit::FS, resource.binding,
                                                     ShaderNativeCategory::DESCRIPTOR, resource.set, resource.count});
            }
            if (reflection.declarations.empty())
                reflection.declarations = reflection.resources;
            if (reflection.declaredBlocks.empty())
                reflection.declaredBlocks = reflection.blocks;
            auto        table = std::make_shared<ShaderParameterTable>();
            std::string error;
            EXPECT_TRUE(BuildShaderParameterTable(reflection, 1, {}, *table, error)) << error;
            const ShaderHandle handle{nextShaderId++, 1u};
            shaders.emplace(handle.index, MockShaderEntry{std::make_shared<ShaderReflection>(std::move(reflection)), std::move(table)});
            return handle;
        }

        void SetupMaterialShaders(bool opaqueDeclaresGi)
        {
            ShaderReflection opaqueRefl;
            AppendReflectionSchema(opaqueRefl, shared::GetGlobalBlockReflection());
            AppendReflectionSchema(opaqueRefl, shared::GetOpaquePassReflection());
            AppendReflectionSchema(opaqueRefl, shared::GetSceneLightingPassReflection());
            AppendReflectionSchema(opaqueRefl, shared::GetSceneEnvironmentPassReflection());
            if (opaqueDeclaresGi) {
                AppendReflectionSchema(opaqueRefl, shared::GetSceneGiPassReflection());
            }
            opaqueShader = RegisterSyntheticShader(std::move(opaqueRefl));

            ShaderReflection shadowRefl;
            AppendReflectionSchema(shadowRefl, shared::GetShadowPassReflection());
            shadowShader = RegisterSyntheticShader(std::move(shadowRefl));

            ShaderReflection refractiveRefl;
            AppendReflectionSchema(refractiveRefl, shared::GetGlobalBlockReflection());
            AppendReflectionSchema(refractiveRefl, shared::GetTransparentPassReflection());
            // Keep gSceneColor and gSceneColorSampler, drop gSceneDepth so depth-sampling stays off unless required elsewhere.
            std::erase_if(refractiveRefl.resources, [](const ShaderResource &r) {
                return r.set == shared::TransparentPassBindings::gSceneDepth.set && r.binding == shared::TransparentPassBindings::gSceneDepth.binding;
            });
            refractiveShader = RegisterSyntheticShader(std::move(refractiveRefl));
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
            return {};
        }

        std::optional<GraphImageHandle> ResolveImage(const RenderResourceKey &) const override
        {
            return {};
        }

        std::variant<FrameError, ShaderHandle> CreateShader(const RenderTechniqueData &data) override
        {
            auto        table = std::make_shared<ShaderParameterTable>();
            std::string error;
            if (!BuildShaderParameterTable(data.reflection, 1, {}, *table, error))
                return FrameError{FrameErrorCode::COMPILE_FAILED, std::move(error)};
            CreatedShaderRecord rec;
            if (data.vertex) {
                rec.vertexPath  = data.vertex->identity.sourcePath;
                rec.vertexEntry = data.vertex->identity.sourceEntry;
            }
            if (data.fragment) {
                rec.fragmentPath  = data.fragment->identity.sourcePath;
                rec.fragmentEntry = data.fragment->identity.sourceEntry;
            }
            if (data.compute) {
                rec.computePath  = data.compute->identity.sourcePath;
                rec.computeEntry = data.compute->identity.sourceEntry;
            }
            createdShaders.push_back(std::move(rec));
            const ShaderHandle handle{nextShaderId++, 1u};
            shaders.emplace(handle.index, MockShaderEntry{std::make_shared<ShaderReflection>(data.reflection), std::move(table)});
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

        std::variant<FrameError, SamplerHandle> CreateSampler(const Sampler::Descriptor &desc) override
        {
            const SamplerHandle handle{nextHandle++, 1u};
            samplerDescs[handle.index] = desc;
            return handle;
        }

        std::optional<BackendSamplerDesc> GetSamplerDesc(SamplerHandle) const noexcept override
        {
            return BackendSamplerDesc{};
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

        std::optional<uint16_t> ResolveMeshVertexMask(MeshResHandle mesh, bool /*instanced*/) const noexcept override
        {
            if (mesh == kMeshHandle) {
                VertexSemanticMask mask;
                mask.Set(VertexSemantic::POSITION);
                return mask.mask;
            }
            return std::nullopt;
        }

        std::variant<FrameError, ResolvedMaterialBinding>
        ResolveMaterialBinding(MaterialInstanceResHandle instance, Name tag, uint16_t, bool, const ShaderVariant *pipelineValues) override
        {
            RecordedMaterialResolve rec;
            rec.instance          = instance;
            rec.tag               = tag;
            rec.hasPipelineValues = pipelineValues != nullptr;
            if (pipelineValues) {
                rec.pipelineValues = *pipelineValues;
            }
            materialResolves.push_back(std::move(rec));

            ResolvedMaterialBinding out{};
            out.instanceVersion = 1u;
            out.templateVersion = 1u;
            if (instance == kOpaqueMatHandle) {
                if (tag == Name("opaque")) {
                    out.shader            = opaqueShader;
                    out.renderState.depth = {true, true, CompareOp::LESS_OR_EQUAL};
                } else if (tag == Name("shadow")) {
                    out.shader            = shadowShader;
                    out.renderState.depth = {true, true, CompareOp::LESS_OR_EQUAL};
                }
            } else if (instance == kRefractiveMatHandle) {
                if (tag == Name("transparent")) {
                    out.shader                    = refractiveShader;
                    out.renderState.blend.blendEn = true;
                    out.renderState.depth         = {true, false, CompareOp::LESS_OR_EQUAL};
                }
            }
            return out;
        }

        std::variant<FrameError, ResolvedMeshDraw> ResolveMeshDraw(MeshResHandle, uint32_t, uint32_t, ShaderHandle, uint32_t instanceCount) override
        {
            ResolvedMeshDraw draw{};
            draw.indexed.range   = RasterBufferRange{GraphBufferHandle{graphId, nextHandle++}, 0u, 6u};
            draw.indexed.type    = IndexType::U16;
            draw.indexed.command = {.indexCount = 3u, .instanceCount = instanceCount, .firstIndex = 0u, .vertexOffset = 0, .firstInstance = 0u};
            draw.vertexMask      = 1u;
            return draw;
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
            createdImageDescs.push_back({GraphImageHandle{graphId, id}, desc});
            return GraphImageHandle{graphId, id};
        }

        std::variant<FrameError, FramePersistentImage> CreatePersistentImage(const Image::Descriptor &desc) override
        {
            persistentImageDescs.push_back(desc);
            return FramePersistentImage{};
        }

        std::variant<FrameError, FrameImportedImage> ImportPersistentImage(const FramePersistentImage &, ImageLayout) override
        {
            return FrameImportedImage{{graphId, nextHandle++}, false};
        }

        std::variant<FrameError, FramePersistentBuffer> CreatePersistentBuffer(const Buffer::Descriptor &desc) override
        {
            buildPersistentBufferDescs.push_back(desc);
            return FramePersistentBuffer{};
        }

        std::variant<FrameError, FrameImportedBuffer> ImportPersistentBuffer(const FramePersistentBuffer &, CopyBufferState) override
        {
            return FrameImportedBuffer{{graphId, nextHandle++}, false};
        }

        FrameOperationResult Copy(BufferCopyPass) override
        {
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

        void ResetRecordedWork()
        {
            rasterPasses.clear();
            computePasses.clear();
            clearPasses.clear();
            exportedImages.clear();
            createdImageDescs.clear();
            materialResolves.clear();
        }

        PrepareAdapter                                    prepareAdapter{*this};
        std::shared_ptr<PreparedFrame>                    frame = std::make_shared<PreparedFrame>();
        FrameBuildInputs                                  inputs;
        FrameRenderTarget                                 target;
        RendererInfo                                      info{.backend = API::VULKAN, .inflightFrames = 2, .prepareWorkers = 1, .encodeWorkers = 1};
        BackendCapabilities                               caps{};
        uint64_t                                          graphId      = 1u;
        uint32_t                                          nextHandle   = 10u;
        uint32_t                                          nextShaderId = 1u;
        ShaderHandle                                      opaqueShader;
        ShaderHandle                                      shadowShader;
        ShaderHandle                                      refractiveShader;
        std::unordered_map<uint32_t, MockShaderEntry>     shaders;
        std::unordered_map<uint32_t, Image::Descriptor>   imageDescs;
        std::unordered_map<uint32_t, Sampler::Descriptor> samplerDescs;
        std::unordered_set<uint32_t>                      transientImages;
        std::vector<CreatedShaderRecord>                  createdShaders;
        std::vector<std::pair<GraphImageHandle, Image::Descriptor>> createdImageDescs;
        std::vector<Image::Descriptor>                              persistentImageDescs;
        std::vector<Buffer::Descriptor>                             preparePersistentBufferDescs;
        std::vector<Buffer::Descriptor>                             buildPersistentBufferDescs;
        std::vector<RecordedMaterialResolve>                        materialResolves;
        std::vector<FrameRasterPass>                                rasterPasses;
        std::vector<FrameComputePass>                               computePasses;
        std::vector<ClearImagePass>                                 clearPasses;
        std::vector<GraphImageHandle>                               exportedImages;
    };

    class ProfileProbeContributor final : public IRenderStageContributor {
    public:
        explicit ProfileProbeContributor(Name inName, bool sampleDepth = false) : name(inName), sampleDepth(sampleDepth)
        {
        }

        Name GetName() const override
        {
            return name;
        }

        RenderStageMask GetStageMask() const override
        {
            return StageBit(RenderStage::DEPTH_PREPASS) | StageBit(RenderStage::OPAQUE);
        }

        bool RequiresDepth() const override
        {
            return true;
        }

        bool RequiresSampledDepth() const override
        {
            return sampleDepth;
        }

        bool SupportsReverseDepth() const override
        {
            return true;
        }

        bool WantsBuildWithoutPayload(ViewportId) const noexcept override
        {
            return true;
        }

        std::optional<RendererError> Validate(const FrameExtensionPayload &) const override
        {
            return {};
        }

        FrameOperationResult
        OnBuildStage(RenderStage stage, FrameGraphBuildContext &, const SceneStageViewContext &stageView, const FrameExtensionPayload &) override
        {
            if (stage == RenderStage::DEPTH_PREPASS) {
                ++depthPrepassCalls;
            }
            if (stage == RenderStage::OPAQUE) {
                ++opaqueCalls;
                observedStageProfile     = stageView.pipelineProfile;
                observedTbdrSkipPrepass  = stageView.tbdrSkipDepthPrepass;
                observedSceneDepth       = stageView.depth;
                observedColor            = stageView.color;
                observedShadowAtlas      = stageView.shadow.atlas;
                observedShadowResolution = stageView.shadow.resolution;
                observedShadowCascades   = stageView.shadow.cascadeCount;
            }
            return FrameOperationComplete{};
        }

        Name                 name;
        bool                 sampleDepth             = false;
        uint32_t             depthPrepassCalls       = 0u;
        uint32_t             opaqueCalls             = 0u;
        ScenePipelineProfile observedStageProfile    = ScenePipelineProfile::AUTO;
        bool                 observedTbdrSkipPrepass = false;
        GraphImageHandle     observedSceneDepth{};
        GraphImageHandle     observedColor{};
        GraphImageHandle     observedShadowAtlas{};
        uint32_t             observedShadowResolution = 0u;
        uint32_t             observedShadowCascades   = 0u;
    };

    bool HasRasterPass(const std::vector<FrameRasterPass> &passes, std::string_view label)
    {
        return std::ranges::any_of(passes, [label](const FrameRasterPass &p) { return p.profileLabel == label; });
    }

    bool HasRasterPassWithPrefix(const std::vector<FrameRasterPass> &passes, std::string_view prefix)
    {
        return std::ranges::any_of(passes, [prefix](const FrameRasterPass &p) { return p.profileLabel.starts_with(prefix); });
    }

    bool HasComputePassWithPrefix(const std::vector<FrameComputePass> &passes, std::string_view prefix)
    {
        return std::ranges::any_of(passes, [prefix](const FrameComputePass &p) { return p.profileLabel.starts_with(prefix); });
    }

    uint32_t CountRasterPasses(const std::vector<FrameRasterPass> &passes, std::string_view label)
    {
        return static_cast<uint32_t>(std::ranges::count_if(passes, [label](const FrameRasterPass &p) { return p.profileLabel == label; }));
    }

    const FrameRasterPass *FindFirstRasterPass(const std::vector<FrameRasterPass> &passes, std::string_view label)
    {
        const auto it = std::ranges::find_if(passes, [label](const FrameRasterPass &p) { return p.profileLabel == label; });
        return it == passes.end() ? nullptr : &(*it);
    }

    const ClearImagePass *FindFirstClearPass(const std::vector<ClearImagePass> &clears, std::string_view label)
    {
        const auto it = std::ranges::find_if(clears, [label](const ClearImagePass &c) { return c.profileLabel == label; });
        return it == clears.end() ? nullptr : &(*it);
    }

    bool HasEntryWithValue(const ShaderVariant &variant, const char *key, uint32_t value)
    {
        const Name target(key);
        return std::ranges::any_of(variant.entries, [&](const ShaderVariantEntry &e) { return e.key == target && e.value == value; });
    }

    bool HasEntryKey(const ShaderVariant &variant, const char *key)
    {
        const Name target(key);
        return std::ranges::any_of(variant.entries, [&](const ShaderVariantEntry &e) { return e.key == target; });
    }

    ShaderCompilerSlang &SharedSlangCompiler()
    {
        static ShaderCompilerSlang compiler;
        return compiler;
    }

    class PcMobilePipelineFixture : public testing::Test {
    protected:
        void SetUp() override
        {
            previousCompiler = ShaderCompilerFactory::Get().GetCompiler();
            ShaderCompilerFactory::Get().Register(&SharedSlangCompiler());
            sources = TestShaderSources();
            ASSERT_NE(sources, nullptr);
            shaders.mode    = ShaderResourceMode::DEVELOPMENT;
            shaders.sources = sources;
        }

        void TearDown() override
        {
            ShaderCompilerFactory::Get().Register(previousCompiler);
        }

        PreparedViewData MakeSharedSceneView(ViewportId output, bool addRefractiveTransparent) const
        {
            PreparedViewData view{};
            view.id                  = {0u, 1u};
            view.view.scene          = {0u, 1u};
            view.view.output         = output;
            view.view.cameraPosition = {0.f, 10.f, 20.f};
            view.view.view           = MakeLookAtView(view.view.cameraPosition, {0.f, 0.f, 0.f});
            view.view.projection     = MakePerspectiveStandard(1.0472f, 1.f, 0.25f, 1000.f);
            view.view.depthMode      = RenderDepthMode::FORWARD;

            PreparedObjectData opaqueObj{};
            opaqueObj.entity      = {{0u, 1u}, {1u, 1u}};
            opaqueObj.world       = RenderIdentityMatrix();
            opaqueObj.worldBounds = AABB{{-10.f, 0.f, -10.f}, {10.f, 4.f, 10.f}};
            view.preparedObjects.push_back(opaqueObj);

            PreparedDrawItem opaqueItem{};
            opaqueItem.entityIndex      = 1u;
            opaqueItem.entityGeneration = 1u;
            opaqueItem.mesh             = PcMobileMockBuildContext::kMeshHandle;
            opaqueItem.material         = PcMobileMockBuildContext::kOpaqueMatHandle;
            opaqueItem.objectIndex      = 0u;
            opaqueItem.drawFlags        = PREPARED_DRAW_CAST_SHADOW | PREPARED_DRAW_RECEIVE_SHADOW | PREPARED_DRAW_DEPTH_WRITE;
            view.preparedDraws.push_back(opaqueItem);
            view.preparedShadowCasters.push_back(opaqueItem);

            if (addRefractiveTransparent) {
                PreparedObjectData trnObj{};
                trnObj.entity      = {{0u, 1u}, {2u, 1u}};
                trnObj.world       = RenderIdentityMatrix();
                trnObj.worldBounds = AABB{{-2.f, 0.f, -2.f}, {2.f, 2.f, 2.f}};
                view.preparedObjects.push_back(trnObj);

                PreparedDrawItem trnItem{};
                trnItem.entityIndex      = 2u;
                trnItem.entityGeneration = 1u;
                trnItem.mesh             = PcMobileMockBuildContext::kMeshHandle;
                trnItem.material         = PcMobileMockBuildContext::kRefractiveMatHandle;
                trnItem.objectIndex      = 1u;
                trnItem.drawFlags        = PREPARED_DRAW_TRANSPARENT;
                view.preparedDraws.push_back(trnItem);
            }

            RenderLightDesc sun{};
            sun.kind               = RenderLightKind::DIRECTIONAL;
            sun.color              = {1.f, 0.96f, 0.9f};
            sun.intensity          = 4.f;
            sun.direction          = {0.25f, -0.9f, -0.35f};
            sun.castShadow         = true;
            sun.shadowDistance     = 400.f;
            sun.shadowCascadeCount = 4u;
            sun.shadowResolution   = 2048u;
            view.lights.push_back(PreparedPointLight{.entity = {{0u, 1u}, {9u, 1u}}, .position = {}, .light = sun});
            view.sceneLights = view.lights;
            return view;
        }

        IShaderCompiler                  *previousCompiler = nullptr;
        std::shared_ptr<ShaderFileSystem> sources;
        ShaderResources                   shaders;
    };

    class PcMobileShaderReflectionTest : public testing::TestWithParam<ShaderTarget> {};

} // namespace

// ============================================================================
// 1. L0 / L3 Profile Enum, Platform Resolution, and Exhaustive Budget Matrix
// ============================================================================

TEST(PipelineProfileContractTest, DefaultsAndValidityRejectEndAndOutOfRangeValues)
{
    EXPECT_TRUE(IsValidScenePipelineProfile(ScenePipelineProfile::AUTO));
    EXPECT_TRUE(IsValidScenePipelineProfile(ScenePipelineProfile::DESKTOP));
    EXPECT_TRUE(IsValidScenePipelineProfile(ScenePipelineProfile::MOBILE));
    EXPECT_FALSE(IsValidScenePipelineProfile(ScenePipelineProfile::END));
    EXPECT_FALSE(IsValidScenePipelineProfile(static_cast<ScenePipelineProfile>(4u)));
    EXPECT_FALSE(IsValidScenePipelineProfile(static_cast<ScenePipelineProfile>(99u)));
    EXPECT_FALSE(IsValidScenePipelineProfile(static_cast<ScenePipelineProfile>(255u)));

    EXPECT_EQ(RendererInitInfo{}.pipelineProfile, ScenePipelineProfile::AUTO);
    EXPECT_EQ(RendererInfo{}.pipelineProfile, ScenePipelineProfile::DESKTOP);
    EXPECT_EQ(SceneRenderPipelineConfig{}.profile, ScenePipelineProfile::AUTO);
    EXPECT_EQ(SceneBlackboard{}.pipelineProfile, ScenePipelineProfile::DESKTOP);
    EXPECT_FALSE(BackendCapabilities{}.supportsR11G11B10ColorTarget);

    PreparedViewData      emptyView{};
    SceneStageViewContext defaultStage{.view = emptyView};
    EXPECT_EQ(defaultStage.pipelineProfile, ScenePipelineProfile::DESKTOP);

#if defined(SKY_PLATFORM_ANDROID) || defined(SKY_PLATFORM_IOS) || defined(SKY_PLATFORM_OHOS)
    EXPECT_TRUE(IsMobileTargetPlatform());
#else
    EXPECT_FALSE(IsMobileTargetPlatform());
#endif
}

TEST(PipelineProfileContractTest, ResolveScenePipelineProfileMatrixNeverUsesMemorylessForAuto)
{
    EXPECT_EQ(ResolveScenePipelineProfile(ScenePipelineProfile::AUTO, false), ScenePipelineProfile::DESKTOP);
    EXPECT_EQ(ResolveScenePipelineProfile(ScenePipelineProfile::AUTO, true), ScenePipelineProfile::MOBILE);
    EXPECT_EQ(ResolveScenePipelineProfile(ScenePipelineProfile::DESKTOP, false), ScenePipelineProfile::DESKTOP);
    EXPECT_EQ(ResolveScenePipelineProfile(ScenePipelineProfile::DESKTOP, true), ScenePipelineProfile::DESKTOP);
    EXPECT_EQ(ResolveScenePipelineProfile(ScenePipelineProfile::MOBILE, false), ScenePipelineProfile::MOBILE);
    EXPECT_EQ(ResolveScenePipelineProfile(ScenePipelineProfile::MOBILE, true), ScenePipelineProfile::MOBILE);

    const ScenePipelineProfile expectedDefaultAuto = IsMobileTargetPlatform() ? ScenePipelineProfile::MOBILE : ScenePipelineProfile::DESKTOP;
    EXPECT_EQ(ResolveScenePipelineProfile(ScenePipelineProfile::AUTO), expectedDefaultAuto);
}

TEST(PipelineProfileContractTest, ResolveScenePipelineBudgetsExhaustive48StateMatrix)
{
    constexpr std::array<ScenePipelineProfile, 3> kProfiles{ScenePipelineProfile::AUTO, ScenePipelineProfile::DESKTOP, ScenePipelineProfile::MOBILE};

    for (const ScenePipelineProfile reqProfile : kProfiles) {
        for (const bool supportsMemoryless : {false, true}) {
            for (const bool supportsR11G11B10 : {false, true}) {
                for (const bool requestedPrepass : {false, true}) {
                    for (const bool isMobileOs : {false, true}) {
                        SCOPED_TRACE("profile=" + std::to_string(static_cast<uint32_t>(reqProfile)) +
                                     " memoryless=" + std::to_string(supportsMemoryless) + " r11g11b10=" + std::to_string(supportsR11G11B10) +
                                     " prepass=" + std::to_string(requestedPrepass) + " mobileOs=" + std::to_string(isMobileOs));

                        BackendCapabilities caps{};
                        caps.supportsMemoryless           = supportsMemoryless;
                        caps.supportsR11G11B10ColorTarget = supportsR11G11B10;

                        const ScenePipelineBudgets b        = ResolveScenePipelineBudgets(reqProfile, caps, requestedPrepass, isMobileOs);
                        const ScenePipelineProfile resolved = ResolveScenePipelineProfile(reqProfile, isMobileOs);

                        if (resolved == ScenePipelineProfile::MOBILE) {
                            EXPECT_FALSE(b.enableDepthPrepass);
                            EXPECT_FALSE(b.enableGi);
                            EXPECT_FALSE(b.enableGtao);
                            EXPECT_FALSE(b.enableSsr);
                            EXPECT_FALSE(b.enableAnamorphicBloom);
                            EXPECT_TRUE(b.mobileShaderProfile);
                            EXPECT_EQ(b.maxShadowCascades, 2u);
                            EXPECT_EQ(b.maxShadowResolution, 1024u);
                            EXPECT_EQ(b.maxBloomMips, 4u);
                            EXPECT_EQ(b.hdrFormat, supportsR11G11B10 ? PixelFormat::R11G11B10_UFLOAT : PixelFormat::RGBA16_SFLOAT);
                        } else {
                            EXPECT_EQ(resolved, ScenePipelineProfile::DESKTOP);
                            EXPECT_EQ(b.enableDepthPrepass, requestedPrepass && !supportsMemoryless);
                            EXPECT_TRUE(b.enableGi);
                            EXPECT_TRUE(b.enableGtao);
                            EXPECT_TRUE(b.enableSsr);
                            EXPECT_TRUE(b.enableAnamorphicBloom);
                            EXPECT_FALSE(b.mobileShaderProfile);
                            EXPECT_EQ(b.maxShadowCascades, 4u);
                            EXPECT_EQ(b.maxShadowResolution, 4096u);
                            EXPECT_EQ(b.maxBloomMips, 5u);
                            EXPECT_EQ(b.hdrFormat, PixelFormat::RGBA16_SFLOAT);
                        }
                    }
                }
            }
        }
    }

    // Explicit default-argument sanity check (desktop Apple Silicon / MockRenderBackend with supportsMemoryless=true).
    BackendCapabilities tbdrDesktopCaps{};
    tbdrDesktopCaps.supportsMemoryless           = true;
    tbdrDesktopCaps.supportsR11G11B10ColorTarget = true;
    const auto autoDesktop                       = ResolveScenePipelineBudgets(ScenePipelineProfile::AUTO, tbdrDesktopCaps, true, false);
    EXPECT_FALSE(autoDesktop.mobileShaderProfile);
    EXPECT_TRUE(autoDesktop.enableGi);
    EXPECT_TRUE(autoDesktop.enableGtao);
    EXPECT_TRUE(autoDesktop.enableSsr);
    EXPECT_FALSE(autoDesktop.enableDepthPrepass);
    EXPECT_EQ(autoDesktop.hdrFormat, PixelFormat::RGBA16_SFLOAT);
    EXPECT_EQ(autoDesktop.maxShadowCascades, 4u);
    EXPECT_EQ(autoDesktop.maxShadowResolution, 4096u);
}

TEST(PipelineProfileContractTest, BlackboardMakeStageViewContextForwardsPipelineProfile)
{
    PreparedViewData view{};
    SceneBlackboard  bb{};
    bb.pipelineProfile = ScenePipelineProfile::MOBILE;
    EXPECT_EQ(bb.MakeStageViewContext(view).pipelineProfile, ScenePipelineProfile::MOBILE);
    bb.pipelineProfile = ScenePipelineProfile::DESKTOP;
    EXPECT_EQ(bb.MakeStageViewContext(view).pipelineProfile, ScenePipelineProfile::DESKTOP);
}

// ============================================================================
// 2. GlobalVariantLayout & ScenePipelineRequests
// ============================================================================

TEST(GlobalVariantLayoutMobileProfileTest, RealPipelineVariantsJsonRegistersAuroraMobileProfileWithinReservedBits)
{
    const auto files = TestShaderSources();
    ASSERT_NE(files, nullptr);

    GlobalVariantLayout layout;
    std::string         error;
    ASSERT_TRUE(layout.Load(*files, "aurora/config/pipeline_variants.json", &error)) << error;

    EXPECT_EQ(layout.reservedBits, 16u);
    EXPECT_LE(layout.schema.totalBits, layout.reservedBits);
    EXPECT_GE(layout.schema.totalBits, 3u);

    const auto *mobileEntry = layout.Find(Name("AURORA_MOBILE_PROFILE"));
    ASSERT_NE(mobileEntry, nullptr);
    EXPECT_EQ(mobileEntry->type, ShaderVariantType::BOOL);
    EXPECT_EQ(mobileEntry->defaultValue, 0u);
    EXPECT_EQ(mobileEntry->domain, ShaderVariantDomain::PIPELINE);

    EXPECT_NE(layout.Find(Name("AURORA_TILE_LOCAL_READ")), nullptr);
    EXPECT_NE(layout.Find(Name("AURORA_TILE_DEPTH_LOCAL_READ")), nullptr);
}

TEST(GlobalVariantLayoutMobileProfileTest, AppendPipelineProfileVariantsCoversMobileDesktopAutoUpdateAndMissingKey)
{
    const auto files = TestShaderSources();
    ASSERT_NE(files, nullptr);

    GlobalVariantLayout layout;
    std::string         error;
    ASSERT_TRUE(layout.Load(*files, "aurora/config/pipeline_variants.json", &error)) << error;

    // MOBILE inserts {AURORA_MOBILE_PROFILE, 1, BOOL}.
    ShaderVariant v;
    AppendPipelineProfileVariants(ScenePipelineProfile::MOBILE, layout, v);
    ASSERT_EQ(v.entries.size(), 1u);
    EXPECT_EQ(v.entries[0].key, Name("AURORA_MOBILE_PROFILE"));
    EXPECT_EQ(v.entries[0].value, 1u);
    EXPECT_EQ(v.entries[0].type, ShaderVariantType::BOOL);

    // Updating existing 0 entry in-place avoids duplicates and preserves unrelated keys.
    ShaderVariant withExisting;
    withExisting.entries.push_back({Name("AURORA_TILE_LOCAL_READ"), 1u, ShaderVariantType::BOOL});
    withExisting.entries.push_back({Name("AURORA_MOBILE_PROFILE"), 0u, ShaderVariantType::BOOL});
    AppendPipelineProfileVariants(ScenePipelineProfile::MOBILE, layout, withExisting);
    EXPECT_EQ(withExisting.entries.size(), 2u);
    EXPECT_TRUE(HasEntryWithValue(withExisting, "AURORA_TILE_LOCAL_READ", 1u));
    EXPECT_TRUE(HasEntryWithValue(withExisting, "AURORA_MOBILE_PROFILE", 1u));

    // DESKTOP removes AURORA_MOBILE_PROFILE while preserving unrelated keys.
    AppendPipelineProfileVariants(ScenePipelineProfile::DESKTOP, layout, withExisting);
    EXPECT_EQ(withExisting.entries.size(), 1u);
    EXPECT_TRUE(HasEntryWithValue(withExisting, "AURORA_TILE_LOCAL_READ", 1u));
    EXPECT_FALSE(HasEntryKey(withExisting, "AURORA_MOBILE_PROFILE"));

    // DESKTOP on empty variant remains empty.
    ShaderVariant desktopEmpty;
    AppendPipelineProfileVariants(ScenePipelineProfile::DESKTOP, layout, desktopEmpty);
    EXPECT_TRUE(desktopEmpty.entries.empty());

    // AUTO matches platform resolution.
    ShaderVariant autoVar;
    AppendPipelineProfileVariants(ScenePipelineProfile::AUTO, layout, autoVar);
    if (ResolveScenePipelineProfile(ScenePipelineProfile::AUTO) == ScenePipelineProfile::MOBILE) {
        ASSERT_EQ(autoVar.entries.size(), 1u);
        EXPECT_TRUE(HasEntryWithValue(autoVar, "AURORA_MOBILE_PROFILE", 1u));
    } else {
        EXPECT_TRUE(autoVar.entries.empty());
    }

    // Minimal layout lacking AURORA_MOBILE_PROFILE must be a silent no-op.
    ShaderFileSystem minimalFs;
    minimalFs.AddVirtualFile("minimal_variants.json", R"({
        "reservedBits": 16,
        "variants": [
            { "key": "AURORA_TILE_LOCAL_READ", "type": "bool", "default": false }
        ]
    })");
    GlobalVariantLayout minimalLayout;
    ASSERT_TRUE(minimalLayout.Load(minimalFs, "minimal_variants.json", &error)) << error;
    ShaderVariant minimalVar;
    minimalVar.entries.push_back({Name("AURORA_TILE_LOCAL_READ"), 1u, ShaderVariantType::BOOL});
    AppendPipelineProfileVariants(ScenePipelineProfile::MOBILE, minimalLayout, minimalVar);
    ASSERT_EQ(minimalVar.entries.size(), 1u);
    EXPECT_TRUE(HasEntryWithValue(minimalVar, "AURORA_TILE_LOCAL_READ", 1u));
    EXPECT_FALSE(HasEntryKey(minimalVar, "AURORA_MOBILE_PROFILE"));
}

TEST(GlobalVariantLayoutMobileProfileTest, ScenePipelineRequestsRespectsProfileAndPipelineDomain)
{
    const auto files = TestShaderSources();
    ASSERT_NE(files, nullptr);

    GlobalVariantLayout layout;
    std::string         error;
    ASSERT_TRUE(layout.Load(*files, "aurora/config/pipeline_variants.json", &error)) << error;

    // Default argument -> DESKTOP (empty variant).
    const auto defaultReqs = ScenePipelineRequests(layout.schema);
    ASSERT_EQ(defaultReqs.size(), 1u);
    EXPECT_TRUE(defaultReqs[0].entries.empty());

    // Explicit DESKTOP -> empty variant.
    const auto desktopReqs = ScenePipelineRequests(layout.schema, ScenePipelineProfile::DESKTOP);
    ASSERT_EQ(desktopReqs.size(), 1u);
    EXPECT_TRUE(desktopReqs[0].entries.empty());

    // Explicit MOBILE -> single variant with AURORA_MOBILE_PROFILE=1.
    const auto mobileReqs = ScenePipelineRequests(layout.schema, ScenePipelineProfile::MOBILE);
    ASSERT_EQ(mobileReqs.size(), 1u);
    ASSERT_EQ(mobileReqs[0].entries.size(), 1u);
    EXPECT_EQ(mobileReqs[0].entries[0].key, Name("AURORA_MOBILE_PROFILE"));
    EXPECT_EQ(mobileReqs[0].entries[0].value, 1u);
    EXPECT_EQ(mobileReqs[0].entries[0].type, ShaderVariantType::BOOL);

    // AUTO -> resolves according to host OS platform.
    const auto autoReqs = ScenePipelineRequests(layout.schema, ScenePipelineProfile::AUTO);
    ASSERT_EQ(autoReqs.size(), 1u);
    if (ResolveScenePipelineProfile(ScenePipelineProfile::AUTO) == ScenePipelineProfile::MOBILE) {
        ASSERT_EQ(autoReqs[0].entries.size(), 1u);
        EXPECT_TRUE(HasEntryWithValue(autoReqs[0], "AURORA_MOBILE_PROFILE", 1u));
    } else {
        EXPECT_TRUE(autoReqs[0].entries.empty());
    }

    // Schema lacking AURORA_MOBILE_PROFILE -> empty variant even on MOBILE.
    ShaderVariantSchema emptySchema{};
    const auto          missingReqs = ScenePipelineRequests(emptySchema, ScenePipelineProfile::MOBILE);
    ASSERT_EQ(missingReqs.size(), 1u);
    EXPECT_TRUE(missingReqs[0].entries.empty());

    // Schema declaring AURORA_MOBILE_PROFILE strictly in SHADER domain (not PIPELINE) -> ignored (empty).
    ShaderVariantSchema shaderOnlySchema{};
    shaderOnlySchema.sources.push_back({Name("local"), 0u, 1u});
    shaderOnlySchema.entries.push_back({
        .key          = Name("AURORA_MOBILE_PROFILE"),
        .source       = Name("local"),
        .bitOffset    = 0u,
        .bitWidth     = 1u,
        .defaultValue = 0u,
        .domain       = ShaderVariantDomain::SHADER,
        .type         = ShaderVariantType::BOOL,
    });
    shaderOnlySchema.totalBits = 1u;
    const auto shaderOnlyReqs  = ScenePipelineRequests(shaderOnlySchema, ScenePipelineProfile::MOBILE);
    ASSERT_EQ(shaderOnlyReqs.size(), 1u);
    EXPECT_TRUE(shaderOnlyReqs[0].entries.empty());
}

// ============================================================================
// 3. ShadowCascadeLimits
// ============================================================================

TEST(ShadowCascadeLimitsTest, SanitizeDirectionalShadowConfigClampsAllLimitsAndEdgeCases)
{
    RenderLightDesc highLight{};
    highLight.kind               = RenderLightKind::DIRECTIONAL;
    highLight.castShadow         = true;
    highLight.shadowCascadeCount = 4u;
    highLight.shadowResolution   = 2048u;

    // Mobile limits cap 4 cascades @ 2048 -> 2 cascades @ 1024.
    const auto mobileCfg = SanitizeDirectionalShadowConfig(highLight, ShadowCascadeLimits{.maxCascades = 2u, .maxResolution = 1024u});
    EXPECT_EQ(mobileCfg.cascadeCount, 2u);
    EXPECT_EQ(mobileCfg.resolution, 1024u);

    // Lower light request is never bumped upward by Mobile limits.
    RenderLightDesc lowLight    = highLight;
    lowLight.shadowCascadeCount = 1u;
    lowLight.shadowResolution   = 512u;
    const auto lowMobileCfg     = SanitizeDirectionalShadowConfig(lowLight, ShadowCascadeLimits{.maxCascades = 2u, .maxResolution = 1024u});
    EXPECT_EQ(lowMobileCfg.cascadeCount, 1u);
    EXPECT_EQ(lowMobileCfg.resolution, 512u);

    // Edge case: maxCascades = 0 safely clamps to 1, maxResolution = 123 snaps/clamps to 512.
    const auto zeroLimitCfg = SanitizeDirectionalShadowConfig(highLight, ShadowCascadeLimits{.maxCascades = 0u, .maxResolution = 123u});
    EXPECT_EQ(zeroLimitCfg.cascadeCount, 1u);
    EXPECT_EQ(zeroLimitCfg.resolution, 512u);

    // Edge case: maxCascades > 4 and maxResolution >= 4096 clamp to [1..4] and 4096.
    RenderLightDesc ultraLight    = highLight;
    ultraLight.shadowCascadeCount = 12u;
    ultraLight.shadowResolution   = 8192u;
    const auto ultraCfg           = SanitizeDirectionalShadowConfig(ultraLight, ShadowCascadeLimits{.maxCascades = 16u, .maxResolution = 8192u});
    EXPECT_EQ(ultraCfg.cascadeCount, ShadowCascadePlan::MAX_CASCADES);
    EXPECT_EQ(ultraCfg.resolution, 4096u);
}

TEST(ShadowCascadeLimitsTest, BuildDirectionalShadowCascadesRespectsLimitsAndKeepsUnusedSlotsFinite)
{
    PreparedViewData view{};
    view.view.cameraPosition = {0.f, 30.f, 0.f};
    view.view.view           = MakeLookAtView(view.view.cameraPosition, {0.f, 20.f, -150.f});
    view.view.projection     = MakePerspectiveStandard(1.0472f, 16.f / 9.f, 0.25f, 2000.f);

    PreparedObjectData obj{};
    obj.worldBounds = AABB{{-600.f, 0.f, -600.f}, {600.f, 50.f, 600.f}};
    view.preparedObjects.push_back(obj);
    PreparedDrawItem item{};
    item.objectIndex = 0u;
    view.preparedDraws.push_back(item);
    view.preparedShadowCasters.push_back(item);

    RenderLightDesc sun{};
    sun.kind               = RenderLightKind::DIRECTIONAL;
    sun.direction          = {0.3f, -0.85f, -0.4f};
    sun.castShadow         = true;
    sun.shadowDistance     = 500.f;
    sun.shadowCascadeCount = 4u;
    sun.shadowResolution   = 2048u;

    const auto mobileRes = BuildDirectionalShadowCascades(view, sun, false, ShadowCascadeLimits{.maxCascades = 2u, .maxResolution = 1024u});
    ASSERT_TRUE(std::holds_alternative<ShadowCascadePlan>(mobileRes));
    const auto &mobilePlan = std::get<ShadowCascadePlan>(mobileRes);
    EXPECT_EQ(mobilePlan.cascadeCount, 2u);
    EXPECT_EQ(mobilePlan.resolution, 1024u);
    EXPECT_GT(mobilePlan.splits.x, 0.25f);
    EXPECT_LT(mobilePlan.splits.x, mobilePlan.splits.y);

    for (uint32_t c = 0u; c < ShadowCascadePlan::MAX_CASCADES; ++c) {
        const auto &slot = mobilePlan.cascades[c];
        for (float v : slot.projection.v) {
            EXPECT_TRUE(std::isfinite(v)) << "cascade " << c;
        }
        EXPECT_TRUE(std::isfinite(slot.texelSize));
        EXPECT_TRUE(std::isfinite(slot.depthRange));
        if (c < 2u) {
            EXPECT_GT(slot.texelSize, 0.f);
            EXPECT_GT(slot.depthRange, 0.f);
            EXPECT_LT(slot.splitNear, slot.splitFar);
        } else {
            EXPECT_FALSE(slot.hasCasters);
        }
    }
    EXPECT_TRUE(std::isfinite(mobilePlan.splits.z));
    EXPECT_TRUE(std::isfinite(mobilePlan.splits.w));
    EXPECT_TRUE(std::isfinite(mobilePlan.texelSizes.z));
    EXPECT_TRUE(std::isfinite(mobilePlan.texelSizes.w));
    EXPECT_TRUE(std::isfinite(mobilePlan.depthRanges.z));
    EXPECT_TRUE(std::isfinite(mobilePlan.depthRanges.w));

    // Desktop default limits retain all 4 cascades @ 2048.
    const auto desktopRes = BuildDirectionalShadowCascades(view, sun, false, ShadowCascadeLimits{});
    ASSERT_TRUE(std::holds_alternative<ShadowCascadePlan>(desktopRes));
    EXPECT_EQ(std::get<ShadowCascadePlan>(desktopRes).cascadeCount, 4u);
    EXPECT_EQ(std::get<ShadowCascadePlan>(desktopRes).resolution, 2048u);
}

// ============================================================================
// 4. SceneBloomRenderer & SceneTransparentRenderer Compact HDR
// ============================================================================

TEST_F(PcMobilePipelineFixture, BloomPrepareWithoutAnamorphicCompiles3ShadersAndEnforcesOptions)
{
    PcMobileMockBuildContext ctx;
    SceneBloomRenderer       bloom;

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(bloom.Prepare(ctx, shaders, false)));
    ASSERT_EQ(ctx.createdShaders.size(), 3u);
    std::unordered_set<std::string> fragEntries;
    for (const auto &rec : ctx.createdShaders) {
        EXPECT_EQ(rec.fragmentPath, "aurora/pipeline/Bloom.slang");
        fragEntries.insert(rec.fragmentEntry);
    }
    EXPECT_TRUE(fragEntries.contains("FSPrefilter"));
    EXPECT_TRUE(fragEntries.contains("FSDownsample"));
    EXPECT_TRUE(fragEntries.contains("FSUpsample"));
    EXPECT_FALSE(fragEntries.contains("FSAnamorphicBlur"));
    EXPECT_FALSE(fragEntries.contains("FSAnamorphicCombine"));

    SceneBloomSettings settings{};
    settings.enabled         = true;
    settings.threshold       = 0.8f;
    settings.intensity       = 0.7f;
    settings.scatter         = 0.65f;
    settings.anamorphicRatio = 0.8f;

    const GraphImageHandle hdrSrc{ctx.graphId, 99u};

    // Mobile options: <=4 mips, allowAnamorphic=false, R11G11B10_UFLOAT -> succeeds with 0 anamorphic passes.
    ctx.ResetRecordedWork();
    const SceneBloomApplyOptions mobileOpts{
        .maxMips         = 4u,
        .allowAnamorphic = false,
        .format          = PixelFormat::R11G11B10_UFLOAT,
    };
    const auto mobileRes = bloom.Apply(ctx, hdrSrc, {512u, 512u}, settings, 0.f, mobileOpts);
    ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(mobileRes));
    EXPECT_NE(std::get<GraphImageHandle>(mobileRes).graph, 0u);
    EXPECT_EQ(CountRasterPasses(ctx.rasterPasses, "scene.bloom.prefilter"), 1u);
    EXPECT_EQ(CountRasterPasses(ctx.rasterPasses, "scene.bloom.downsample"), 3u);
    EXPECT_EQ(CountRasterPasses(ctx.rasterPasses, "scene.bloom.upsample"), 3u);
    EXPECT_FALSE(HasRasterPassWithPrefix(ctx.rasterPasses, "scene.bloom.anamorphic."));
    ASSERT_FALSE(ctx.createdImageDescs.empty());
    for (const auto &[handle, desc] : ctx.createdImageDescs) {
        (void)handle;
        EXPECT_EQ(desc.format, PixelFormat::R11G11B10_UFLOAT);
    }

    // Requesting allowAnamorphic=true with anamorphicRatio>0.001 when prepared without anamorphic fails INVALID_STATE.
    ctx.ResetRecordedWork();
    const SceneBloomApplyOptions badAnamorphicOpts{
        .maxMips         = 4u,
        .allowAnamorphic = true,
        .format          = PixelFormat::R11G11B10_UFLOAT,
    };
    const auto invalidStateRes = bloom.Apply(ctx, hdrSrc, {512u, 512u}, settings, 0.f, badAnamorphicOpts);
    ASSERT_TRUE(std::holds_alternative<FrameError>(invalidStateRes));
    EXPECT_EQ(std::get<FrameError>(invalidStateRes).code, FrameErrorCode::INVALID_STATE);

    // Clamping edge cases: maxMips=0 -> 1 mip (0 downsample/upsample), maxMips=10 -> 5 mips.
    ctx.ResetRecordedWork();
    const auto minMipRes = bloom.Apply(ctx, hdrSrc, {512u, 512u}, settings, 0.f,
                                       SceneBloomApplyOptions{.maxMips = 0u, .allowAnamorphic = false, .format = PixelFormat::RGBA16_SFLOAT});
    ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(minMipRes));
    EXPECT_EQ(CountRasterPasses(ctx.rasterPasses, "scene.bloom.prefilter"), 1u);
    EXPECT_EQ(CountRasterPasses(ctx.rasterPasses, "scene.bloom.downsample"), 0u);
    EXPECT_EQ(CountRasterPasses(ctx.rasterPasses, "scene.bloom.upsample"), 0u);

    ctx.ResetRecordedWork();
    const auto maxMipRes = bloom.Apply(ctx, hdrSrc, {512u, 512u}, settings, 0.f,
                                       SceneBloomApplyOptions{.maxMips = 10u, .allowAnamorphic = false, .format = PixelFormat::RGBA16_SFLOAT});
    ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(maxMipRes));
    EXPECT_EQ(CountRasterPasses(ctx.rasterPasses, "scene.bloom.prefilter"), 1u);
    EXPECT_EQ(CountRasterPasses(ctx.rasterPasses, "scene.bloom.downsample"), 4u);
    EXPECT_EQ(CountRasterPasses(ctx.rasterPasses, "scene.bloom.upsample"), 4u);

    // Upgrading Prepare(ctx, shaders, true) compiles the 2 anamorphic shaders and unlocks anamorphic passes.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(bloom.Prepare(ctx, shaders, true)));
    EXPECT_EQ(ctx.createdShaders.size(), 5u);
    ctx.ResetRecordedWork();
    const auto desktopRes = bloom.Apply(ctx, hdrSrc, {512u, 512u}, settings, 0.f, SceneBloomApplyOptions{});
    ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(desktopRes));
    EXPECT_TRUE(HasRasterPass(ctx.rasterPasses, "scene.bloom.anamorphic.blur0"));
    EXPECT_TRUE(HasRasterPass(ctx.rasterPasses, "scene.bloom.anamorphic.blur1"));
    EXPECT_TRUE(HasRasterPass(ctx.rasterPasses, "scene.bloom.anamorphic.combine"));
    for (const auto &[handle, desc] : ctx.createdImageDescs) {
        (void)handle;
        EXPECT_EQ(desc.format, PixelFormat::RGBA16_SFLOAT);
    }
}

TEST_F(PcMobilePipelineFixture, TransparentCopySceneColorPreservesR11G11B10AndUsesRgba16Otherwise)
{
    PcMobileMockBuildContext ctx;
    SceneTransparentRenderer renderer;
    renderer.PrepareSceneCopy(ctx, shaders);

    const GraphImageHandle                                   src{ctx.graphId, 77u};
    const std::array<std::pair<PixelFormat, PixelFormat>, 4> cases{{
        {PixelFormat::R11G11B10_UFLOAT, PixelFormat::R11G11B10_UFLOAT},
        {PixelFormat::RGBA16_SFLOAT, PixelFormat::RGBA16_SFLOAT},
        {PixelFormat::RGBA32_SFLOAT, PixelFormat::RGBA16_SFLOAT},
        {PixelFormat::RGBA8_UNORM, PixelFormat::RGBA16_SFLOAT},
    }};
    for (const auto &[srcFmt, expectedFmt] : cases) {
        ctx.ResetRecordedWork();
        const auto copied = renderer.CopySceneColor(ctx, src, {128u, 64u}, srcFmt);
        ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(copied))
            << (std::holds_alternative<FrameError>(copied) ? std::get<FrameError>(copied).message : "");
        const auto desc = ctx.GetImageDescriptor(std::get<GraphImageHandle>(copied));
        ASSERT_TRUE(desc.has_value());
        EXPECT_EQ(desc->format, expectedFmt);
        EXPECT_EQ(desc->extent.width, 128u);
        EXPECT_EQ(desc->extent.height, 64u);
    }
}

// ============================================================================
// 5. RegisterScenePass(const SceneRenderPipelineConfig &) Validation
// ============================================================================

TEST(ScenePassRegistrationConfigTest, ValidatesFeatureIdProfileAndEnvironmentFailClosed)
{
    FramePacket packet;
    packet.featureCommands.push_back(SetRenderFeatureEnabled{{9u, 1u}, false});

    // Invalid feature ID rejected.
    {
        SceneRenderPipelineConfig cfg{};
        cfg.profile    = ScenePipelineProfile::MOBILE;
        const auto err = RegisterScenePass(packet, RenderFeatureId{}, ShaderResources{}, cfg);
        ASSERT_TRUE(err.has_value());
        EXPECT_EQ(err->code, RendererErrorCode::INVALID_ARGUMENT);
        EXPECT_EQ(packet.featureCommands.size(), 1u);
    }

    // Invalid profile >= END rejected.
    for (const ScenePipelineProfile badProfile : {ScenePipelineProfile::END, static_cast<ScenePipelineProfile>(77u)}) {
        SceneRenderPipelineConfig cfg{};
        cfg.profile    = badProfile;
        const auto err = RegisterScenePass(packet, RenderFeatureId{3u, 1u}, ShaderResources{}, cfg);
        ASSERT_TRUE(err.has_value());
        EXPECT_EQ(err->code, RendererErrorCode::INVALID_ARGUMENT);
        EXPECT_EQ(packet.featureCommands.size(), 1u);
    }

    // Invalid environment quality rejected even with valid MOBILE profile.
    {
        SceneRenderPipelineConfig cfg{};
        cfg.profile                              = ScenePipelineProfile::MOBILE;
        cfg.environment.medium.resolutionDivisor = 0u;
        const auto err                           = RegisterScenePass(packet, RenderFeatureId{3u, 1u}, ShaderResources{}, cfg);
        ASSERT_TRUE(err.has_value());
        EXPECT_EQ(err->code, RendererErrorCode::INVALID_ARGUMENT);
        EXPECT_EQ(packet.featureCommands.size(), 1u);
    }

    // Valid configs across AUTO, DESKTOP, MOBILE succeed and append RegisterRenderFeature.
    for (const ScenePipelineProfile validProfile : {ScenePipelineProfile::AUTO, ScenePipelineProfile::DESKTOP, ScenePipelineProfile::MOBILE}) {
        FramePacket               okPacket;
        SceneRenderPipelineConfig cfg{};
        cfg.profile            = validProfile;
        cfg.enableDepthPrepass = true;
        const RenderFeatureId id{4u, 1u};
        const auto            err = RegisterScenePass(okPacket, id, ShaderResources{}, cfg);
        ASSERT_FALSE(err.has_value());
        ASSERT_EQ(okPacket.featureCommands.size(), 1u);
        const auto *reg = std::get_if<RegisterRenderFeature>(&okPacket.featureCommands.front());
        ASSERT_NE(reg, nullptr);
        EXPECT_EQ(reg->id, id);
        EXPECT_EQ(reg->name, Name("aurora.scene"));
        ASSERT_NE(reg->feature, nullptr);
    }
}

// ============================================================================
// 6. Full SceneRenderPipeline Mock-Context Desktop vs Mobile Execution
// ============================================================================

TEST_F(PcMobilePipelineFixture, PrepareRejectsInvalidConfigAndRendererInfoProfilesFailClosed)
{
    for (const ScenePipelineProfile badProfile : {ScenePipelineProfile::END, static_cast<ScenePipelineProfile>(42u)}) {
        PcMobileMockBuildContext ctx;
        ctx.info.pipelineProfile = ScenePipelineProfile::DESKTOP;
        SceneRenderPipelineConfig cfg{};
        cfg.profile         = badProfile;
        auto       pipeline = CreateSceneRenderPipeline(Name("aurora.scene"), shaders, cfg);
        const auto r        = pipeline->Prepare(ctx);
        ASSERT_TRUE(std::holds_alternative<FrameError>(r));
        EXPECT_EQ(std::get<FrameError>(r).code, FrameErrorCode::INVALID_ARGUMENT);
    }

    for (const ScenePipelineProfile cfgProfile : {ScenePipelineProfile::AUTO, ScenePipelineProfile::DESKTOP, ScenePipelineProfile::MOBILE}) {
        for (const ScenePipelineProfile badInfoProfile : {ScenePipelineProfile::END, static_cast<ScenePipelineProfile>(99u)}) {
            PcMobileMockBuildContext ctx;
            ctx.info.pipelineProfile = badInfoProfile;
            SceneRenderPipelineConfig cfg{};
            cfg.profile         = cfgProfile;
            auto       pipeline = CreateSceneRenderPipeline(Name("aurora.scene"), shaders, cfg);
            const auto r        = pipeline->Prepare(ctx);
            ASSERT_TRUE(std::holds_alternative<FrameError>(r));
            EXPECT_EQ(std::get<FrameError>(r).code, FrameErrorCode::INVALID_ARGUMENT);
        }
    }
}

TEST_F(PcMobilePipelineFixture, ExplicitConfigProfileOverridesRendererInfoAndAutoInherits)
{
    struct PrecedenceCase {
        ScenePipelineProfile configProfile;
        ScenePipelineProfile infoProfile;
        ScenePipelineProfile expectedActive;
    };
    const std::array<PrecedenceCase, 4> cases{{
        {ScenePipelineProfile::MOBILE, ScenePipelineProfile::DESKTOP, ScenePipelineProfile::MOBILE},
        {ScenePipelineProfile::DESKTOP, ScenePipelineProfile::MOBILE, ScenePipelineProfile::DESKTOP},
        {ScenePipelineProfile::AUTO, ScenePipelineProfile::MOBILE, ScenePipelineProfile::MOBILE},
        {ScenePipelineProfile::AUTO, ScenePipelineProfile::DESKTOP, ScenePipelineProfile::DESKTOP},
    }};

    for (const auto &tc : cases) {
        PcMobileMockBuildContext ctx;
        ctx.info.pipelineProfile              = tc.infoProfile;
        ctx.caps.supportsR11G11B10ColorTarget = true;
        ctx.SetupMaterialShaders(tc.expectedActive == ScenePipelineProfile::DESKTOP);

        const auto view  = MakeSharedSceneView(ctx.target.output.viewport, false);
        ctx.frame->views = {view};
        SceneViewSettings vs{};
        vs.hdr                = 1u;
        ctx.frame->extensions = {SceneViewInput(Name("aurora.scene"), ctx.target.output.viewport, vs)};

        auto probe = std::make_shared<ProfileProbeContributor>(Name("probe.precedence"));
        ctx.inputs.sceneExtensions.push_back({Name("aurora.scene"), probe});

        SceneRenderPipelineConfig cfg{};
        cfg.profile   = tc.configProfile;
        auto pipeline = CreateSceneRenderPipeline(Name("aurora.scene"), shaders, cfg);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(pipeline->Prepare(ctx)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(pipeline->BuildView(ctx, view)));

        EXPECT_EQ(probe->opaqueCalls, 1u);
        EXPECT_EQ(probe->observedStageProfile, tc.expectedActive);
        ASSERT_FALSE(ctx.materialResolves.empty());
        if (tc.expectedActive == ScenePipelineProfile::MOBILE) {
            EXPECT_TRUE(HasEntryWithValue(ctx.materialResolves.front().pipelineValues, "AURORA_MOBILE_PROFILE", 1u));
        } else {
            EXPECT_TRUE(ctx.materialResolves.front().pipelineValues.entries.empty());
        }
    }
}

TEST_F(PcMobilePipelineFixture, SharedSceneMobileProfileSkipsDesktopStagesBoundsTargetsAndOmitSampledDepth)
{
    for (const bool supportsCompactHdr : {true, false}) {
        SCOPED_TRACE(supportsCompactHdr ? "mobile-r11g11b10" : "mobile-rgba16f-fallback");
        PcMobileMockBuildContext ctx;
        ctx.info.pipelineProfile              = ScenePipelineProfile::MOBILE;
        ctx.caps.supportsMemoryless           = true;
        ctx.caps.supportsR11G11B10ColorTarget = supportsCompactHdr;
        ctx.SetupMaterialShaders(/*opaqueDeclaresGi=*/false);

        const auto view  = MakeSharedSceneView(ctx.target.output.viewport, /*addRefractiveTransparent=*/true);
        ctx.frame->views = {view};

        SceneViewSettings vs{};
        vs.hdr                   = 1u;
        vs.gi.enabled            = 1u;
        vs.gi.method             = SceneGiMethod::PROBES;
        vs.bloom.enabled         = true;
        vs.bloom.intensity       = 0.7f;
        vs.bloom.anamorphicRatio = 0.6f;

        ScenePostProcessSettings pp{};
        pp.gtao.enabled = true;
        pp.ssr.enabled  = true;

        ctx.frame->extensions = {
            SceneViewInput(Name("aurora.scene"), ctx.target.output.viewport, vs),
            ScenePostProcessInput(Name("aurora.scene"), ctx.target.output.viewport, pp),
        };
        // Note: intentionally omit inputs.sceneGeometry to prove Mobile skips GI geometry prep completely.

        auto probe = std::make_shared<ProfileProbeContributor>(Name("probe.mobile"));
        ctx.inputs.sceneExtensions.push_back({Name("aurora.scene"), probe});

        SceneRenderPipelineConfig cfg{};
        cfg.profile            = ScenePipelineProfile::MOBILE;
        cfg.enableDepthPrepass = true;

        auto       pipeline = CreateSceneRenderPipeline(Name("aurora.scene"), shaders, cfg);
        const auto prepRes  = pipeline->Prepare(ctx);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(prepRes))
            << (std::holds_alternative<FrameError>(prepRes) ? std::get<FrameError>(prepRes).message : "");

        // Zero GI/VCT/GTAO/SSR/Hi-Z/anamorphic shaders prepared.
        for (const auto &rec : ctx.createdShaders) {
            EXPECT_NE(rec.fragmentPath, "aurora/pipeline/SceneGi.slang");
            EXPECT_NE(rec.fragmentPath, "aurora/pipeline/SceneVct.slang");
            EXPECT_NE(rec.fragmentPath, "aurora/pipeline/Gtao.slang");
            EXPECT_NE(rec.fragmentPath, "aurora/pipeline/Ssr.slang");
            EXPECT_NE(rec.computePath, "aurora/pipeline/HiZDownsample.slang");
            EXPECT_NE(rec.fragmentEntry, "FSAnamorphicBlur");
            EXPECT_NE(rec.fragmentEntry, "FSAnamorphicCombine");
        }
        EXPECT_TRUE(ctx.preparePersistentBufferDescs.empty());

        const auto buildRes = pipeline->BuildView(ctx, view);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(buildRes))
            << (std::holds_alternative<FrameError>(buildRes) ? std::get<FrameError>(buildRes).message : "");

        // Zero desktop-only passes emitted.
        EXPECT_FALSE(HasRasterPass(ctx.rasterPasses, "scene.depth.prepass"));
        EXPECT_FALSE(HasRasterPassWithPrefix(ctx.rasterPasses, "scene.gi."));
        EXPECT_FALSE(HasRasterPassWithPrefix(ctx.rasterPasses, "scene.vct."));
        EXPECT_FALSE(HasRasterPassWithPrefix(ctx.rasterPasses, "scene.gtao"));
        EXPECT_FALSE(HasRasterPass(ctx.rasterPasses, "scene.ssr"));
        EXPECT_FALSE(HasComputePassWithPrefix(ctx.computePasses, "scene.hiz."));
        EXPECT_FALSE(HasRasterPassWithPrefix(ctx.rasterPasses, "scene.bloom.anamorphic."));
        EXPECT_TRUE(ctx.buildPersistentBufferDescs.empty());

        // Stage contributor skipped DEPTH_PREPASS, ran OPAQUE with MOBILE profile & budgets.
        EXPECT_EQ(probe->depthPrepassCalls, 0u);
        EXPECT_EQ(probe->opaqueCalls, 1u);
        EXPECT_EQ(probe->observedStageProfile, ScenePipelineProfile::MOBILE);
        EXPECT_TRUE(probe->observedTbdrSkipPrepass);

        const PixelFormat expectedHdr = supportsCompactHdr ? PixelFormat::R11G11B10_UFLOAT : PixelFormat::RGBA16_SFLOAT;

        // Material resolves received {AURORA_MOBILE_PROFILE=1}.
        ASSERT_FALSE(ctx.materialResolves.empty());
        for (const auto &res : ctx.materialResolves) {
            EXPECT_TRUE(res.hasPipelineValues);
            EXPECT_TRUE(HasEntryWithValue(res.pipelineValues, "AURORA_MOBILE_PROFILE", 1u));
        }

        // HDR scene color, bloom mips (<=4), and refractive sceneColorCopy all use expectedHdr.
        const auto colorDesc = ctx.GetImageDescriptor(probe->observedColor);
        ASSERT_TRUE(colorDesc.has_value());
        EXPECT_EQ(colorDesc->format, expectedHdr);

        EXPECT_EQ(CountRasterPasses(ctx.rasterPasses, "scene.bloom.prefilter"), 1u);
        EXPECT_LE(CountRasterPasses(ctx.rasterPasses, "scene.bloom.downsample"), 3u);
        EXPECT_LE(CountRasterPasses(ctx.rasterPasses, "scene.bloom.upsample"), 3u);
        for (const auto &pass : ctx.rasterPasses) {
            if (pass.profileLabel.starts_with("scene.bloom.") || pass.profileLabel == "scene.color.copy") {
                const auto dstDesc = ctx.GetImageDescriptor(pass.color);
                ASSERT_TRUE(dstDesc.has_value()) << pass.profileLabel;
                EXPECT_EQ(dstDesc->format, expectedHdr) << pass.profileLabel;
            }
        }
        EXPECT_TRUE(HasRasterPass(ctx.rasterPasses, "scene.color.copy"));

        // Shadow atlas capped to <= 2 layers at <= 1024.
        const auto shadowDesc = ctx.GetImageDescriptor(probe->observedShadowAtlas);
        ASSERT_TRUE(shadowDesc.has_value());
        EXPECT_EQ(shadowDesc->format, PixelFormat::D32);
        EXPECT_LE(shadowDesc->arrayLayers, 2u);
        EXPECT_LE(shadowDesc->extent.width, 1024u);
        EXPECT_LE(shadowDesc->extent.height, 1024u);
        EXPECT_LE(probe->observedShadowCascades, 2u);
        EXPECT_LE(probe->observedShadowResolution, 1024u);

        // sceneDepth omits SAMPLED even though postSettings.{gtao,ssr}.enabled == true.
        const auto depthDesc = ctx.GetImageDescriptor(probe->observedSceneDepth);
        ASSERT_TRUE(depthDesc.has_value());
        EXPECT_EQ(depthDesc->format, PixelFormat::D32);
        EXPECT_FALSE(depthDesc->usage.TestBit(ImageUsageFlagBit::SAMPLED));
    }

    // Bloom disabled on Mobile: 1x1 bloom fallback allocated in R11G11B10_UFLOAT (or RGBA16_SFLOAT when unsupported).
    for (const bool supportsCompactHdr : {true, false}) {
        PcMobileMockBuildContext ctx;
        ctx.info.pipelineProfile              = ScenePipelineProfile::MOBILE;
        ctx.caps.supportsR11G11B10ColorTarget = supportsCompactHdr;
        ctx.SetupMaterialShaders(/*opaqueDeclaresGi=*/false);

        const auto view  = MakeSharedSceneView(ctx.target.output.viewport, false);
        ctx.frame->views = {view};
        SceneViewSettings vs{};
        vs.hdr                = 1u;
        vs.bloom.enabled      = false;
        vs.gi.enabled         = 1u;
        vs.gi.method          = SceneGiMethod::VCT;
        ctx.frame->extensions = {SceneViewInput(Name("aurora.scene"), ctx.target.output.viewport, vs)};

        SceneRenderPipelineConfig cfg{};
        cfg.profile   = ScenePipelineProfile::MOBILE;
        auto pipeline = CreateSceneRenderPipeline(Name("aurora.scene"), shaders, cfg);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(pipeline->Prepare(ctx)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(pipeline->BuildView(ctx, view)));

        EXPECT_FALSE(HasRasterPassWithPrefix(ctx.rasterPasses, "scene.vct."));
        const auto *fallbackClear = FindFirstClearPass(ctx.clearPasses, "scene.tonemap.bloom.fallback");
        ASSERT_NE(fallbackClear, nullptr);
        const auto fbDesc = ctx.GetImageDescriptor(fallbackClear->image);
        ASSERT_TRUE(fbDesc.has_value());
        EXPECT_EQ(fbDesc->format, supportsCompactHdr ? PixelFormat::R11G11B10_UFLOAT : PixelFormat::RGBA16_SFLOAT);
    }

    // Mobile still adds ImageUsageFlagBit::SAMPLED to sceneDepth when decals or a depth-sampling extension require it.
    for (const bool useDecals : {true, false}) {
        PcMobileMockBuildContext ctx;
        ctx.info.pipelineProfile              = ScenePipelineProfile::MOBILE;
        ctx.caps.supportsR11G11B10ColorTarget = true;
        ctx.SetupMaterialShaders(/*opaqueDeclaresGi=*/false);

        const auto view  = MakeSharedSceneView(ctx.target.output.viewport, false);
        ctx.frame->views = {view};
        SceneViewSettings vs{.hdr = 1u};
        ctx.frame->extensions = {SceneViewInput(Name("aurora.scene"), ctx.target.output.viewport, vs)};
        if (useDecals) {
            SceneDecalDesc decal{};
            decal.world = RenderIdentityMatrix();
            ctx.frame->extensions.push_back(SceneDecalInput(Name("aurora.scene"), ctx.target.output.viewport, std::span{&decal, 1u}));
        }
        auto probe = std::make_shared<ProfileProbeContributor>(Name("probe.sampled.depth"), /*sampleDepth=*/!useDecals);
        ctx.inputs.sceneExtensions.push_back({Name("aurora.scene"), probe});

        SceneRenderPipelineConfig cfg{};
        cfg.profile   = ScenePipelineProfile::MOBILE;
        auto pipeline = CreateSceneRenderPipeline(Name("aurora.scene"), shaders, cfg);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(pipeline->Prepare(ctx)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(pipeline->BuildView(ctx, view)));

        const auto depthDesc = ctx.GetImageDescriptor(probe->observedSceneDepth);
        ASSERT_TRUE(depthDesc.has_value());
        EXPECT_TRUE(depthDesc->usage.TestBit(ImageUsageFlagBit::SAMPLED)) << (useDecals ? "decals" : "depth-sampling extension");
    }

    // Custom shader ignoring AURORA_MOBILE_PROFILE and still declaring gSceneGi fails closed on Mobile.
    {
        PcMobileMockBuildContext ctx;
        ctx.info.pipelineProfile = ScenePipelineProfile::MOBILE;
        ctx.SetupMaterialShaders(/*opaqueDeclaresGi=*/true);

        const auto view  = MakeSharedSceneView(ctx.target.output.viewport, false);
        ctx.frame->views = {view};
        SceneViewSettings vs{.hdr = 1u};
        ctx.frame->extensions = {SceneViewInput(Name("aurora.scene"), ctx.target.output.viewport, vs)};

        SceneRenderPipelineConfig cfg{};
        cfg.profile   = ScenePipelineProfile::MOBILE;
        auto pipeline = CreateSceneRenderPipeline(Name("aurora.scene"), shaders, cfg);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(pipeline->Prepare(ctx)));
        const auto buildRes = pipeline->BuildView(ctx, view);
        EXPECT_TRUE(std::holds_alternative<FrameError>(buildRes));
    }
}

TEST_F(PcMobilePipelineFixture, SharedSceneDesktopProfileRetainsGiGtaoSsrPrepass4Cascades5MipAnamorphicAndRgba16F)
{
    for (const bool supportsMemoryless : {false, true}) {
        SCOPED_TRACE(supportsMemoryless ? "desktop-tbdr-memoryless" : "desktop-discrete");
        PcMobileMockBuildContext ctx;
        ctx.info.pipelineProfile              = ScenePipelineProfile::DESKTOP;
        ctx.caps.supportsMemoryless           = supportsMemoryless;
        ctx.caps.supportsR11G11B10ColorTarget = true;
        ctx.inputs.sceneGeometry              = std::make_shared<EmptySceneGeometryResolver>();
        ctx.SetupMaterialShaders(/*opaqueDeclaresGi=*/true);

        const auto view  = MakeSharedSceneView(ctx.target.output.viewport, /*addRefractiveTransparent=*/true);
        ctx.frame->views = {view};

        SceneViewSettings vs{};
        vs.hdr                   = 1u;
        vs.gi.enabled            = 1u;
        vs.gi.method             = SceneGiMethod::PROBES;
        vs.gi.countX             = 2u;
        vs.gi.countY             = 2u;
        vs.gi.countZ             = 2u;
        vs.gi.raysPerProbe       = 64u;
        vs.gi.probesPerFrame     = 8u;
        vs.bloom.enabled         = true;
        vs.bloom.intensity       = 0.7f;
        vs.bloom.anamorphicRatio = 0.6f;

        ScenePostProcessSettings pp{};
        pp.gtao.enabled = true;
        pp.ssr.enabled  = true;

        ctx.frame->extensions = {
            SceneViewInput(Name("aurora.scene"), ctx.target.output.viewport, vs),
            ScenePostProcessInput(Name("aurora.scene"), ctx.target.output.viewport, pp),
        };

        auto probe = std::make_shared<ProfileProbeContributor>(Name("probe.desktop"));
        ctx.inputs.sceneExtensions.push_back({Name("aurora.scene"), probe});

        SceneRenderPipelineConfig cfg{};
        cfg.profile            = ScenePipelineProfile::DESKTOP;
        cfg.enableDepthPrepass = true;

        auto       pipeline = CreateSceneRenderPipeline(Name("aurora.scene"), shaders, cfg);
        const auto prepRes  = pipeline->Prepare(ctx);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(prepRes))
            << (std::holds_alternative<FrameError>(prepRes) ? std::get<FrameError>(prepRes).message : "");

        const auto hasShaderPath = [&](std::string_view p) {
            return std::ranges::any_of(ctx.createdShaders, [p](const CreatedShaderRecord &r) { return r.fragmentPath == p || r.computePath == p; });
        };
        const auto hasFragEntry = [&](std::string_view e) {
            return std::ranges::any_of(ctx.createdShaders, [e](const CreatedShaderRecord &r) { return r.fragmentEntry == e; });
        };
        EXPECT_TRUE(hasShaderPath("aurora/pipeline/SceneGi.slang"));
        EXPECT_TRUE(hasShaderPath("aurora/pipeline/Gtao.slang"));
        EXPECT_TRUE(hasShaderPath("aurora/pipeline/Ssr.slang"));
        EXPECT_TRUE(hasShaderPath("aurora/pipeline/HiZDownsample.slang"));
        EXPECT_TRUE(hasFragEntry("FSAnamorphicBlur"));
        EXPECT_TRUE(hasFragEntry("FSAnamorphicCombine"));

        const auto buildRes = pipeline->BuildView(ctx, view);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(buildRes))
            << (std::holds_alternative<FrameError>(buildRes) ? std::get<FrameError>(buildRes).message : "");

        // Depth prepass runs when !supportsMemoryless and skips when supportsMemoryless.
        EXPECT_EQ(HasRasterPass(ctx.rasterPasses, "scene.depth.prepass"), !supportsMemoryless);
        EXPECT_EQ(probe->depthPrepassCalls, supportsMemoryless ? 0u : 1u);
        EXPECT_EQ(probe->opaqueCalls, 1u);
        EXPECT_EQ(probe->observedStageProfile, ScenePipelineProfile::DESKTOP);
        EXPECT_EQ(probe->observedTbdrSkipPrepass, supportsMemoryless);

        // Desktop passes retained.
        EXPECT_TRUE(HasRasterPassWithPrefix(ctx.rasterPasses, "scene.gi."));
        EXPECT_TRUE(HasRasterPass(ctx.rasterPasses, "scene.gtao"));
        EXPECT_TRUE(HasRasterPass(ctx.rasterPasses, "scene.gtao.composite"));
        EXPECT_TRUE(HasComputePassWithPrefix(ctx.computePasses, "scene.hiz."));
        EXPECT_TRUE(HasRasterPass(ctx.rasterPasses, "scene.ssr"));
        EXPECT_TRUE(HasRasterPass(ctx.rasterPasses, "scene.bloom.anamorphic.blur0"));
        EXPECT_TRUE(HasRasterPass(ctx.rasterPasses, "scene.bloom.anamorphic.combine"));
        EXPECT_EQ(CountRasterPasses(ctx.rasterPasses, "scene.bloom.downsample"), 4u);

        // Empty pipelineValues on Desktop.
        ASSERT_FALSE(ctx.materialResolves.empty());
        for (const auto &res : ctx.materialResolves) {
            EXPECT_TRUE(res.pipelineValues.entries.empty());
        }

        // RGBA16_SFLOAT retained for HDR color, bloom, and sceneColorCopy even when R11G11B10 is supported.
        const auto colorDesc = ctx.GetImageDescriptor(probe->observedColor);
        ASSERT_TRUE(colorDesc.has_value());
        EXPECT_EQ(colorDesc->format, PixelFormat::RGBA16_SFLOAT);
        const auto *copyPass = FindFirstRasterPass(ctx.rasterPasses, "scene.color.copy");
        ASSERT_NE(copyPass, nullptr);
        const auto copyDesc = ctx.GetImageDescriptor(copyPass->color);
        ASSERT_TRUE(copyDesc.has_value());
        EXPECT_EQ(copyDesc->format, PixelFormat::RGBA16_SFLOAT);

        // 4-cascade 2048px shadow atlas retained.
        const auto shadowDesc = ctx.GetImageDescriptor(probe->observedShadowAtlas);
        ASSERT_TRUE(shadowDesc.has_value());
        EXPECT_EQ(shadowDesc->arrayLayers, 4u);
        EXPECT_EQ(shadowDesc->extent.width, 2048u);
        EXPECT_EQ(shadowDesc->extent.height, 2048u);

        // sceneDepth has SAMPLED usage on Desktop (GTAO + SSR active).
        const auto depthDesc = ctx.GetImageDescriptor(probe->observedSceneDepth);
        ASSERT_TRUE(depthDesc.has_value());
        EXPECT_TRUE(depthDesc->usage.TestBit(ImageUsageFlagBit::SAMPLED));
    }
}

// ============================================================================
// 7. Cross-Target Slang Reflection Verification (Sharded under ShaderTargets/*)
// ============================================================================

namespace {

    void VerifyMobileVsDesktopShaderReflection(
        ShaderTarget target, const char *shaderPath, const char *fsEntry, bool supportsSkinned, bool expectDesktopGiBindings)
    {
        const auto files = TestShaderSources();
        ASSERT_NE(files, nullptr);

        std::string source;
        ASSERT_TRUE(files->ReadFile(shaderPath, source)) << shaderPath;

        ShaderCompilerSlang &compiler = SharedSlangCompiler();

        const auto compileStage = [&](ShaderStageFlagBit stage, const char *entry, bool skinned, bool instanced, bool mobile,
                                      ShaderCompileResult &out) {
            ShaderVariant variant;
            if (skinned) {
                variant.entries.push_back({Name("SKINNED"), 1u, ShaderVariantType::UINT32});
            }
            if (instanced) {
                variant.entries.push_back({Name("INSTANCED"), 1u, ShaderVariantType::UINT32});
            }
            variant.entries.push_back({Name("AURORA_MOBILE_PROFILE"), mobile ? 1u : 0u, ShaderVariantType::BOOL});

            ShaderCompileDesc desc{};
            desc.sourcePath = shaderPath;
            desc.source     = source;
            desc.entry      = entry;
            desc.stage      = stage;
            desc.target     = target;
            desc.fileSystem = files.get();
            desc.variant    = &variant;
            ASSERT_TRUE(compiler.Compile(desc, out)) << shaderPath << " entry=" << entry << " mobile=" << mobile << " err=" << out.errorInfo;
        };

        const auto hasResourceNamed = [](const std::vector<ShaderResource> &list, std::string_view name) {
            return std::ranges::any_of(list, [name](const ShaderResource &r) { return r.name == name; });
        };

        const std::array<std::pair<bool, bool>, 3> modes{{
            {false, false},
            {true, false},
            {false, true},
        }};

        for (const auto &[skinned, instanced] : modes) {
            if (skinned && !supportsSkinned) {
                continue;
            }
            SCOPED_TRACE(std::string(shaderPath) + " skinned=" + std::to_string(skinned) + " instanced=" + std::to_string(instanced));

            // Vertex stage compiles cleanly under both Mobile and Desktop.
            ShaderCompileResult vsMobile;
            ShaderCompileResult vsDesktop;
            compileStage(ShaderStageFlagBit::VS, "VSMain", skinned, instanced, true, vsMobile);
            compileStage(ShaderStageFlagBit::VS, "VSMain", skinned, instanced, false, vsDesktop);
            EXPECT_EQ(vsMobile.reflection.vertexInputs, vsDesktop.reflection.vertexInputs);

            // Fragment stage reflection comparison.
            ShaderCompileResult fsMobile;
            ShaderCompileResult fsDesktop;
            compileStage(ShaderStageFlagBit::FS, fsEntry, skinned, instanced, true, fsMobile);
            compileStage(ShaderStageFlagBit::FS, fsEntry, skinned, instanced, false, fsDesktop);

            // Mobile MUST strip all 5 GI bindings from both resources and declarations.
            for (const char *giName : kGiResourceNames) {
                EXPECT_FALSE(hasResourceNamed(fsMobile.reflection.resources, giName)) << giName;
                EXPECT_FALSE(hasResourceNamed(fsMobile.reflection.declarations, giName)) << giName;
                if (expectDesktopGiBindings) {
                    EXPECT_TRUE(hasResourceNamed(fsDesktop.reflection.resources, giName)) << giName;
                }
            }

            // Mobile Set 0 SAMPLED_IMAGE count MUST be <= 6.
            const size_t mobileSet0Sampled = static_cast<size_t>(std::ranges::count_if(
                fsMobile.reflection.resources, [](const ShaderResource &r) { return r.set == 0u && r.type == ShaderResourceType::SAMPLED_IMAGE; }));
            EXPECT_LE(mobileSet0Sampled, 6u);

            // Set 2 resources, blocks, and MaterialSet2Layout fingerprint MUST match identically across Desktop and Mobile.
            MaterialSet2Layout mobileSet2{};
            MaterialSet2Layout desktopSet2{};
            std::string        layoutErr;
            ASSERT_TRUE(BuildMaterialSet2Layout(fsMobile.reflection, mobileSet2, layoutErr)) << layoutErr;
            ASSERT_TRUE(BuildMaterialSet2Layout(fsDesktop.reflection, desktopSet2, layoutErr)) << layoutErr;
            EXPECT_EQ(mobileSet2, desktopSet2);
            EXPECT_EQ(mobileSet2.layoutFingerprint, desktopSet2.layoutFingerprint);

            std::vector<ShaderResource> mobileSet2Res;
            std::vector<ShaderResource> desktopSet2Res;
            for (const auto &r : fsMobile.reflection.resources) {
                if (r.set == 2u) {
                    mobileSet2Res.push_back(r);
                }
            }
            for (const auto &r : fsDesktop.reflection.resources) {
                if (r.set == 2u) {
                    desktopSet2Res.push_back(r);
                }
            }
            const auto byBinding = [](const auto &a, const auto &b) { return a.binding < b.binding; };
            std::ranges::sort(mobileSet2Res, byBinding);
            std::ranges::sort(desktopSet2Res, byBinding);
            ASSERT_EQ(mobileSet2Res.size(), desktopSet2Res.size());
            for (size_t i = 0; i < mobileSet2Res.size(); ++i) {
                EXPECT_EQ(mobileSet2Res[i].name, desktopSet2Res[i].name);
                EXPECT_EQ(mobileSet2Res[i].type, desktopSet2Res[i].type);
                EXPECT_EQ(mobileSet2Res[i].binding, desktopSet2Res[i].binding);
                EXPECT_EQ(mobileSet2Res[i].count, desktopSet2Res[i].count);
            }

            std::vector<ShaderBlockLayout> mobileSet2Blocks;
            std::vector<ShaderBlockLayout> desktopSet2Blocks;
            for (const auto &b : fsMobile.reflection.blocks) {
                if (b.set == 2u) {
                    mobileSet2Blocks.push_back(b);
                }
            }
            for (const auto &b : fsDesktop.reflection.blocks) {
                if (b.set == 2u) {
                    desktopSet2Blocks.push_back(b);
                }
            }
            std::ranges::sort(mobileSet2Blocks, byBinding);
            std::ranges::sort(desktopSet2Blocks, byBinding);
            ASSERT_EQ(mobileSet2Blocks.size(), desktopSet2Blocks.size());
            for (size_t i = 0; i < mobileSet2Blocks.size(); ++i) {
                EXPECT_EQ(mobileSet2Blocks[i].name, desktopSet2Blocks[i].name);
                EXPECT_EQ(mobileSet2Blocks[i].binding, desktopSet2Blocks[i].binding);
                EXPECT_EQ(mobileSet2Blocks[i].size, desktopSet2Blocks[i].size);
                EXPECT_EQ(mobileSet2Blocks[i].members, desktopSet2Blocks[i].members);
            }
        }
    }

} // namespace

TEST_P(PcMobileShaderReflectionTest, LitShaderStripsGiOnMobileAndPreservesSet2)
{
    VerifyMobileVsDesktopShaderReflection(GetParam(), "aurora/materials/Lit.slang", "FSMain", /*supportsSkinned=*/true,
                                          /*expectDesktopGiBindings=*/true);
}

TEST_P(PcMobileShaderReflectionTest, LitPbrShaderStripsGiOnMobileAndPreservesSet2)
{
    VerifyMobileVsDesktopShaderReflection(GetParam(), "aurora/materials/LitPbr.slang", "FSMain", /*supportsSkinned=*/true,
                                          /*expectDesktopGiBindings=*/true);
}

TEST_P(PcMobileShaderReflectionTest, TransparentShaderStripsGiOnMobileAndPreservesSet2)
{
    VerifyMobileVsDesktopShaderReflection(GetParam(), "aurora/materials/Transparent.slang", "FSTransparent", /*supportsSkinned=*/true,
                                          /*expectDesktopGiBindings=*/true);
}

TEST_P(PcMobileShaderReflectionTest, BuildingFacadeShaderStripsGiOnMobileAndPreservesSet2)
{
    VerifyMobileVsDesktopShaderReflection(GetParam(), "aurora/materials/BuildingFacade.slang", "FSMain", /*supportsSkinned=*/false,
                                          /*expectDesktopGiBindings=*/false);
}

#if defined(_WIN32)
INSTANTIATE_TEST_SUITE_P(ShaderTargets, PcMobileShaderReflectionTest, testing::Values(ShaderTarget::SPIRV, ShaderTarget::MSL, ShaderTarget::DXIL));
#else
INSTANTIATE_TEST_SUITE_P(ShaderTargets, PcMobileShaderReflectionTest, testing::Values(ShaderTarget::SPIRV, ShaderTarget::MSL));
#endif
