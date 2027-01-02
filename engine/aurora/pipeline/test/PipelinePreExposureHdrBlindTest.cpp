//
// Blind TDD tests for Aurora Frame Pre-Exposure, RGBA16_SFLOAT scene HDR, TSAA exposure tracking,
// Bloom retirement + merged ToneMap, GI/VCT FP16 target migration, dynamic Sky IBL caching, and Decals.
//

#include "BloomPass.h"
#include "GlobalBlock.h"
#include "GpuOcclusionSystem.h"
#include "SceneBloomRenderer.h"
#include "SceneDecalPass.h"
#include "SceneDecalRenderer.h"
#include "SceneEnvironmentPass.h"
#include "SceneEnvironmentRenderer.h"
#include "SceneGiPass.h"
#include "SceneGiRenderer.h"
#include "SceneTsaaRenderer.h"
#include "SceneVctRenderer.h"
#include "ShaderSourcesFixture.h"
#include "ToneMapPass.h"
#include "TsaaPass.h"
#include "stages/DecalStage.h"
#include "stages/DrawBindingContext.h"
#include "stages/PostProcessStage.h"

#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/pipeline/SceneBloom.h>
#include <aurora/pipeline/SceneDecal.h>
#include <aurora/pipeline/SceneGi.h>
#include <aurora/pipeline/SceneMedium.h>
#include <aurora/pipeline/SceneRenderFeature.h>
#include <aurora/pipeline/SceneRenderPipeline.h>
#include <aurora/pipeline/SceneTsaa.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/ISceneGeometryResolver.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/renderer/SceneViewSettings.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <core/math/Matrix4.h>
#include <core/math/Vector3.h>
#include <core/math/Vector4.h>
#include <core/name/Name.h>
#include <core/platform/Platform.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {
    // Compile-time guard verifying SceneBlackboard retired fullPrecision.
    template <class T>
    concept HasFullPrecisionField = requires(T &value) { value.fullPrecision; };
    static_assert(!HasFullPrecisionField<SceneBlackboard>);

    // Supports any Spec-conformant DrawBindingContext::SetFrameExposure overload while failing cleanly if absent.
    template <class T>
    void InvokeSetFrameExposure(T &ctx, const SceneFrameExposure &fe, float prevPreExposure)
    {
        if constexpr (requires { ctx.SetFrameExposure(fe, prevPreExposure); }) {
            ctx.SetFrameExposure(fe, prevPreExposure);
        } else if constexpr (requires {
                                 ctx.SetFrameExposure(Vector4{fe.preExposure, fe.invPreExposure, prevPreExposure, fe.residualExposureLog2});
                             }) {
            ctx.SetFrameExposure(Vector4{fe.preExposure, fe.invPreExposure, prevPreExposure, fe.residualExposureLog2});
        } else {
            ctx.SetFrameExposure(fe.preExposure, fe.invPreExposure, prevPreExposure, fe.residualExposureLog2);
        }
    }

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

    class PreExposureBuildContext final : public FrameGraphBuildContext {
        class PrepareAdapter final : public FrameFeaturePrepareContext {
        public:
            explicit PrepareAdapter(PreExposureBuildContext &o) : owner(o)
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
            PreExposureBuildContext &owner;
        };

    public:
        PreExposureBuildContext()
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

        ShaderHandle RegisterReflectionShader(ShaderReflection reflection)
        {
            reflection.kind         = ShaderReflectionKind::PROGRAM;
            reflection.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
            reflection.complete     = true;
            reflection.stages       = ShaderStageFlagBit::FS;
            for (auto &resource : reflection.resources) {
                resource.stages           = ShaderStageFlagBit::FS;
                resource.declarationOwner = "blind/pre-exposure";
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
            shaders.emplace(handle.index, MockShaderRecord{std::make_shared<ShaderReflection>(std::move(reflection)), std::move(table)});
            return handle;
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
            const uint32_t id = nextHandle++;
            uniformBytes[id].assign(bytes.begin(), bytes.end());
            return RasterUniformBinding{set, binding, {{graphId, id}, 0, bytes.size()}, 0};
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
            createdImageDescs.push_back(desc);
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
            ++pendingFreshPersistentImages;
            return FramePersistentImage{};
        }

        std::variant<FrameError, FrameImportedImage> ImportPersistentImage(const FramePersistentImage &, ImageLayout) override
        {
            bool initialized = importPersistentImagesInitialized;
            if (autoTrackPersistentInit) {
                if (pendingFreshPersistentImages > 0u) {
                    --pendingFreshPersistentImages;
                    initialized = false;
                } else {
                    initialized = true;
                }
            }
            return FrameImportedImage{{graphId, nextHandle++}, initialized};
        }

        std::variant<FrameError, FramePersistentBuffer> CreatePersistentBuffer(const Buffer::Descriptor &desc) override
        {
            persistentBufferDescs.push_back(desc);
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

        void ClearRecordedPasses()
        {
            rasterPasses.clear();
            computePasses.clear();
            clearPasses.clear();
            exportedImages.clear();
            statistics.clear();
        }

        std::optional<std::span<const std::byte>> FindDrawUniformBytes(const RasterDraw &draw, uint32_t set, uint32_t binding) const noexcept
        {
            if (set >= draw.groups.size() || !draw.groups[set].group)
                return std::nullopt;
            for (const auto &buf : draw.groups[set].group->GetData().buffers) {
                if (buf.binding == binding) {
                    const auto it = uniformBytes.find(buf.range.buffer.index);
                    if (it != uniformBytes.end())
                        return std::span<const std::byte>{it->second};
                }
            }
            return std::nullopt;
        }

        std::optional<GraphImageHandle> FindDrawImage(const RasterDraw &draw, uint32_t set, uint32_t binding) const noexcept
        {
            if (set >= draw.groups.size() || !draw.groups[set].group)
                return std::nullopt;
            for (const auto &img : draw.groups[set].group->GetData().images) {
                if (img.binding == binding)
                    return img.image;
            }
            return std::nullopt;
        }

        std::optional<SamplerHandle> FindDrawSampler(const RasterDraw &draw, uint32_t set, uint32_t binding) const noexcept
        {
            if (set >= draw.groups.size() || !draw.groups[set].group)
                return std::nullopt;
            for (const auto &smp : draw.groups[set].group->GetData().samplers) {
                if (smp.binding == binding)
                    return smp.sampler;
            }
            return std::nullopt;
        }

        PrepareAdapter                                    prepareAdapter{*this};
        std::shared_ptr<PreparedFrame>                    frame = std::make_shared<PreparedFrame>();
        FrameBuildInputs                                  inputs;
        FrameRenderTarget                                 target;
        RendererInfo                                      info{.backend = API::VULKAN, .inflightFrames = 2, .prepareWorkers = 1, .encodeWorkers = 1};
        BackendCapabilities                               caps;
        uint64_t                                          graphId                           = 1u;
        uint32_t                                          nextHandle                        = 10u;
        uint32_t                                          nextShaderId                      = 1u;
        bool                                              importPersistentImagesInitialized = false;
        bool                                              autoTrackPersistentInit           = false;
        uint32_t                                          pendingFreshPersistentImages      = 0u;
        std::unordered_map<uint32_t, MockShaderRecord>    shaders;
        std::unordered_map<uint32_t, Image::Descriptor>   imageDescs;
        std::unordered_map<uint32_t, Sampler::Descriptor> samplerDescs;
        std::unordered_map<uint32_t, std::vector<std::byte>> uniformBytes;
        std::unordered_set<uint32_t>                         transientImages;
        std::vector<Image::Descriptor>                       createdImageDescs;
        std::vector<Image::Descriptor>                       persistentImageDescs;
        std::vector<Buffer::Descriptor>                      persistentBufferDescs;
        std::vector<FrameRasterPass>                         rasterPasses;
        std::vector<FrameComputePass>                        computePasses;
        std::vector<ClearImagePass>                          clearPasses;
        std::vector<GraphImageHandle>                        exportedImages;
        std::vector<FrameImageStatisticsRequest>             statistics;
    };

    std::optional<Vector4> ReadReflectedVec4(
        const ShaderReflection &reflection, uint32_t set, uint32_t binding, std::string_view memberName, std::span<const std::byte> bytes) noexcept
    {
        for (const auto &block : reflection.blocks) {
            if (block.set != set || block.binding != binding)
                continue;
            for (const auto &member : block.members) {
                if (member.name == memberName && member.offset + sizeof(Vector4) <= bytes.size()) {
                    Vector4 out{};
                    std::memcpy(&out, bytes.data() + member.offset, sizeof(Vector4));
                    return out;
                }
            }
        }
        return std::nullopt;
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

    const ClearImagePass *FindClearByLabel(const std::vector<ClearImagePass> &clears, std::string_view label)
    {
        for (const auto &clear : clears) {
            if (clear.profileLabel == label)
                return &clear;
        }
        return nullptr;
    }

    void ExpectFullscreenDontCarePass(const FrameRasterPass &pass, const char *label)
    {
        SCOPED_TRACE(label);
        EXPECT_TRUE(pass.fullCoverage);
        ASSERT_EQ(pass.draws.size(), 1u);
        EXPECT_EQ(pass.draws[0].command.vertexCount, 3u);
        EXPECT_EQ(pass.draws[0].command.instanceCount, 1u);
        EXPECT_FALSE(pass.draws[0].blend.blendEn);
        EXPECT_FALSE(pass.draws[0].depth.test);
        if (!pass.colors.empty()) {
            for (const auto &att : pass.colors) {
                EXPECT_EQ(att.load, LoadOp::DONT_CARE);
                EXPECT_EQ(att.store, StoreOp::STORE);
            }
        } else {
            EXPECT_EQ(pass.load, LoadOp::DONT_CARE);
            EXPECT_EQ(pass.store, StoreOp::STORE);
        }
    }

    SceneHeightFog MakePhysicalSkyMedium(bool withClouds)
    {
        SceneHeightFog medium;
        medium.extinction                          = 0.001f;
        medium.volume.steps                        = 8;
        medium.volume.cachedLighting               = true;
        medium.volume.atmosphereMultipleScattering = true;
        medium.volume.rayleigh                     = {5.8e-6f, 13.5e-6f, 33.1e-6f};
        medium.volume.mieScattering                = 2e-6f;
        medium.volume.sunDirection                 = {0.f, 0.8f, 0.6f};
        medium.volume.sunRadiance                  = {10.f, 10.f, 10.f};
        medium.volume.groundAlbedo                 = {0.2f, 0.2f, 0.2f};
        if (withClouds) {
            medium.volume.cloudCoverage           = 0.5f;
            medium.volume.cloudExtinction         = 0.002f;
            medium.volume.cloudMultipleScattering = true;
        }
        return medium;
    }

    class PipelinePreExposureHdrBlindTest : public testing::Test {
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
        PreExposureBuildContext           ctx;
        PreparedViewData                  view;
    };

    class ProbeMediumAndStageContributor final : public ISceneRenderExtension, public IRenderStageContributor, public ISceneMediumProvider {
    public:
        explicit ProbeMediumAndStageContributor(Name inName) : name(inName)
        {
        }

        IRenderStageContributor *AsStageContributor() noexcept override
        {
            return this;
        }

        const void *QueryExtensionInterface(SceneExtensionTypeId interfaceId) const noexcept override
        {
            return interfaceId == SCENE_MEDIUM_PROVIDER_INTERFACE ? static_cast<const ISceneMediumProvider *>(this) : nullptr;
        }

        Name GetName() const override
        {
            return name;
        }

        RenderStageMask GetStageMask() const override
        {
            return StageBit(RenderStage::OPAQUE) | StageBit(RenderStage::SKY_AND_MEDIUM);
        }

        bool SupportsReverseDepth() const override
        {
            return true;
        }

        SceneTemporalResponse GetTemporalResponse() const override
        {
            return SceneTemporalResponse::STABLE;
        }

        bool WantsBuildWithoutPayload(ViewportId) const noexcept override
        {
            return true;
        }

        std::optional<RendererError> Validate(const FrameExtensionPayload &) const override
        {
            return {};
        }

        std::variant<RendererError, std::optional<SceneHeightFog>> DescribeMedium(const FrameExtensionPayload &) const override
        {
            return activeMedium;
        }

        FrameOperationResult Build(FrameGraphBuildContext &, const SceneRenderStageContext &, const FrameExtensionPayload &) override
        {
            return FrameOperationComplete{};
        }

        FrameOperationResult
        OnBuildStage(RenderStage stage, FrameGraphBuildContext &, const SceneStageViewContext &stageView, const FrameExtensionPayload &) override
        {
            if (stage == RenderStage::OPAQUE) {
                observedOpaqueColor      = stageView.color;
                observedPreExposure      = stageView.preExposure;
                observedInvPreExposure   = stageView.invPreExposure;
                observedMediumPassActive = stageView.sceneMediumPassActive;
                if (const auto *bb = BlackboardFromStageContext(stageView)) {
                    observedBlackboardHdrFormat  = bb->hdrFormat;
                    observedBlackboardExposure   = bb->frameExposure;
                    observedBlackboardMediumFlag = bb->sceneMediumPassActive;
                }
                ++opaqueCalls;
            }
            return FrameOperationComplete{};
        }

        Name                          name;
        std::optional<SceneHeightFog> activeMedium;
        GraphImageHandle              observedOpaqueColor{};
        float                         observedPreExposure         = 0.f;
        float                         observedInvPreExposure      = 0.f;
        bool                          observedMediumPassActive    = false;
        PixelFormat                   observedBlackboardHdrFormat = PixelFormat::UNDEFINED;
        SceneFrameExposure            observedBlackboardExposure{};
        bool                          observedBlackboardMediumFlag = false;
        uint32_t                      opaqueCalls                  = 0u;
    };

    class ProbeLegacyExtension final : public ISceneRenderExtension {
    public:
        explicit ProbeLegacyExtension(Name inName) : name(inName)
        {
        }

        Name GetName() const override
        {
            return name;
        }

        bool RequiresDepth() const override
        {
            return false;
        }

        bool SupportsReverseDepth() const override
        {
            return true;
        }

        SceneTemporalResponse GetTemporalResponse() const override
        {
            return SceneTemporalResponse::STABLE;
        }

        std::optional<RendererError> Validate(const FrameExtensionPayload &) const override
        {
            return {};
        }

        FrameOperationResult Build(FrameGraphBuildContext &, const SceneRenderStageContext &stage, const FrameExtensionPayload &) override
        {
            ++buildCalls;
            buildPreExposure      = stage.preExposure;
            buildInvPreExposure   = stage.invPreExposure;
            buildMediumPassActive = stage.sceneMediumPassActive;
            buildColor            = stage.color;
            return FrameOperationComplete{};
        }

        FrameOperationResult MeasureSceneColor(FrameGraphBuildContext &, const SceneRenderStageContext &stage, const FrameExtensionPayload &) override
        {
            ++measureCalls;
            measurePreExposure      = stage.preExposure;
            measureInvPreExposure   = stage.invPreExposure;
            measureMediumPassActive = stage.sceneMediumPassActive;
            measureColor            = stage.color;
            return FrameOperationComplete{};
        }

        Name             name;
        uint32_t         buildCalls            = 0u;
        uint32_t         measureCalls          = 0u;
        float            buildPreExposure      = 0.f;
        float            buildInvPreExposure   = 0.f;
        bool             buildMediumPassActive = false;
        GraphImageHandle buildColor{};
        float            measurePreExposure      = 0.f;
        float            measureInvPreExposure   = 0.f;
        bool             measureMediumPassActive = false;
        GraphImageHandle measureColor{};
    };
} // namespace

TEST(PipelinePreExposureHdrMathTest, ComputeSceneFrameExposureLdrAndNonFiniteFallbackToIdentity)
{
    static_assert(SCENE_PRE_EXPOSURE_MIN_LOG2 == -12.f);
    static_assert(SCENE_PRE_EXPOSURE_MAX_LOG2 == 12.f);

    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();
    const float ninf = -std::numeric_limits<float>::infinity();

    const auto expectIdentity = [](const SceneFrameExposure &fe, const char *label) {
        SCOPED_TRACE(label);
        EXPECT_FLOAT_EQ(fe.preExposure, 1.f);
        EXPECT_FLOAT_EQ(fe.invPreExposure, 1.f);
        EXPECT_FLOAT_EQ(fe.preExposureLog2, 0.f);
        EXPECT_FLOAT_EQ(fe.residualExposureLog2, 0.f);
        EXPECT_FLOAT_EQ(fe.totalExposureLog2, 0.f);
    };

    // !hdr must always return identity regardless of mode, exposure, or non-finite values.
    for (const RenderExposureMode mode : {RenderExposureMode::RELATIVE_STOPS, RenderExposureMode::EV100}) {
        for (const float exp : {-16.f, 0.f, 15.f, 32.f, qnan, pinf, ninf}) {
            SceneViewSettings s{};
            s.hdr          = 0;
            s.exposureMode = mode;
            s.exposure     = exp;
            expectIdentity(ComputeSceneFrameExposure(s, false), "ldr-disabled");
        }
    }

    // hdr == true with non-finite exposure or non-positive/non-finite lensTransmittance falls back to identity.
    for (const RenderExposureMode mode : {RenderExposureMode::RELATIVE_STOPS, RenderExposureMode::EV100}) {
        for (const float bad : {qnan, pinf, ninf}) {
            SceneViewSettings s{};
            s.hdr          = 1;
            s.exposureMode = mode;
            s.exposure     = bad;
            expectIdentity(ComputeSceneFrameExposure(s, true), "hdr-nonfinite-exposure");
        }
    }

    for (const float badLens : {0.f, -0.5f, qnan, pinf, ninf}) {
        SceneViewSettings s{};
        s.hdr               = 1;
        s.exposureMode      = RenderExposureMode::EV100;
        s.exposure          = 15.f;
        s.lensTransmittance = badLens;
        expectIdentity(ComputeSceneFrameExposure(s, true), "hdr-ev100-bad-lens");
    }
}

TEST(PipelinePreExposureHdrMathTest, ComputeSceneFrameExposureRelativeStopsClampingAndExactReciprocity)
{
    const std::array<float, 13> stops{-16.f, -15.5f, -12.5f, -12.f, -11.9f, -4.f, 0.f, 4.f, 11.9f, 12.f, 12.5f, 15.5f, 16.f};
    for (const float stop : stops) {
        SCOPED_TRACE(stop);
        SceneViewSettings s{};
        s.hdr          = 1;
        s.exposureMode = RenderExposureMode::RELATIVE_STOPS;
        s.exposure     = stop;
        ASSERT_FALSE(ValidateSceneExposure(s).has_value());

        const SceneFrameExposure fe            = ComputeSceneFrameExposure(s, true);
        const float              expectedClamp = std::clamp(stop, SCENE_PRE_EXPOSURE_MIN_LOG2, SCENE_PRE_EXPOSURE_MAX_LOG2);
        EXPECT_FLOAT_EQ(fe.totalExposureLog2, stop);
        EXPECT_FLOAT_EQ(fe.preExposureLog2, expectedClamp);
        EXPECT_FLOAT_EQ(fe.residualExposureLog2, stop - expectedClamp);
        EXPECT_FLOAT_EQ(fe.preExposure, std::exp2(expectedClamp));
        EXPECT_FLOAT_EQ(fe.invPreExposure, std::exp2(-expectedClamp));
        EXPECT_NEAR(fe.preExposure * fe.invPreExposure, 1.f, 1e-6f);

        const double combined = static_cast<double>(fe.preExposure) * std::exp2(static_cast<double>(fe.residualExposureLog2));
        const double expected = std::exp2(static_cast<double>(fe.totalExposureLog2));
        EXPECT_NEAR(combined, expected, std::max(1e-6, expected * 1e-5));

        if (stop >= -12.f && stop <= 12.f) {
            EXPECT_FLOAT_EQ(fe.residualExposureLog2, 0.f);
        } else if (stop < -12.f) {
            EXPECT_FLOAT_EQ(fe.preExposureLog2, -12.f);
            EXPECT_LT(fe.residualExposureLog2, 0.f);
        } else {
            EXPECT_FLOAT_EQ(fe.preExposureLog2, 12.f);
            EXPECT_GT(fe.residualExposureLog2, 0.f);
        }
    }
}

TEST(PipelinePreExposureHdrMathTest, ComputeSceneFrameExposureEv100AcrossFullRangeAndLensTransmittance)
{
    const std::array<float, 8> evValues{-16.f, -8.f, 0.f, 10.f, 15.f, 20.f, 25.f, 32.f};
    const std::array<float, 5> lenses{0.01f, 0.35f, 0.65f, 0.78f, 1.0f};

    for (const float ev : evValues) {
        for (const float lens : lenses) {
            SCOPED_TRACE(ev);
            SCOPED_TRACE(lens);
            SceneViewSettings s{};
            s.hdr               = 1;
            s.exposureMode      = RenderExposureMode::EV100;
            s.exposure          = ev;
            s.lensTransmittance = lens;
            ASSERT_FALSE(ValidateSceneExposure(s).has_value());

            const float              totalLog2     = SceneExposureLog2(s);
            const float              expectedClamp = std::clamp(totalLog2, SCENE_PRE_EXPOSURE_MIN_LOG2, SCENE_PRE_EXPOSURE_MAX_LOG2);
            const SceneFrameExposure fe            = ComputeSceneFrameExposure(s, true);

            EXPECT_FLOAT_EQ(fe.totalExposureLog2, totalLog2);
            EXPECT_FLOAT_EQ(fe.preExposureLog2, expectedClamp);
            EXPECT_GE(fe.preExposureLog2, SCENE_PRE_EXPOSURE_MIN_LOG2);
            EXPECT_LE(fe.preExposureLog2, SCENE_PRE_EXPOSURE_MAX_LOG2);
            EXPECT_NEAR(fe.residualExposureLog2, totalLog2 - expectedClamp, 1e-5f);
            EXPECT_NEAR(fe.preExposure * fe.invPreExposure, 1.f, 1e-6f);

            const double combined = static_cast<double>(fe.preExposure) * std::exp2(static_cast<double>(fe.residualExposureLog2));
            const double expected = std::exp2(static_cast<double>(totalLog2));
            EXPECT_NEAR(combined, expected, std::max(1e-6, expected * 1e-5));
        }
    }

    // Specific clamping checks at EV100 endpoints with default 0.65 lens transmittance.
    SceneViewSettings ev15{.hdr = 1, .exposure = 15.f, .exposureMode = RenderExposureMode::EV100, .lensTransmittance = 0.65f};
    EXPECT_FLOAT_EQ(ComputeSceneFrameExposure(ev15, true).residualExposureLog2, 0.f);

    SceneViewSettings ev32{.hdr = 1, .exposure = 32.f, .exposureMode = RenderExposureMode::EV100, .lensTransmittance = 0.65f};
    const auto        fe32 = ComputeSceneFrameExposure(ev32, true);
    EXPECT_FLOAT_EQ(fe32.preExposureLog2, -12.f);
    EXPECT_LT(fe32.residualExposureLog2, -6.f);

    SceneViewSettings evNeg16{.hdr = 1, .exposure = -16.f, .exposureMode = RenderExposureMode::EV100, .lensTransmittance = 0.65f};
    const auto        feNeg16 = ComputeSceneFrameExposure(evNeg16, true);
    EXPECT_FLOAT_EQ(feNeg16.preExposureLog2, 12.f);
    EXPECT_GT(feNeg16.residualExposureLog2, 16.f);
}

TEST_F(PipelinePreExposureHdrBlindTest, GlobalBlockExposureParamsLayoutAndDrawBindingContextPropagationAndReset)
{
    // Compile-time struct field & reflection layout check on GlobalBlock.
    shared::GlobalParams probeParams{};
    probeParams.exposureParams = {0.25f, 4.f, 0.5f, -2.f};
    EXPECT_FLOAT_EQ(probeParams.exposureParams.x, 0.25f);
    EXPECT_FLOAT_EQ(probeParams.exposureParams.w, -2.f);

    const auto &globalRefl = shared::GetGlobalBlockReflection();
    bool        foundField = false;
    for (const auto &block : globalRefl.blocks) {
        if (block.set == 0u && block.binding == 0u) {
            for (const auto &member : block.members) {
                if (member.name == "exposureParams") {
                    foundField = true;
                    EXPECT_EQ(member.scalarType, ShaderScalarType::FLOAT);
                    EXPECT_EQ(member.cols, 4u);
                }
            }
        }
    }
    EXPECT_TRUE(foundField);

    // Strip the optional sampler from a minimal reflection shader so needsPointSampler == false binds only gGlobal.
    ShaderReflection minimalGlobal = globalRefl;
    std::erase_if(minimalGlobal.resources, [](const ShaderResource &r) { return r.type == ShaderResourceType::SAMPLER; });
    const ShaderHandle globalShader = ctx.RegisterReflectionShader(std::move(minimalGlobal));

    const auto readBoundExposure = [&](DrawBindingContext &drawCtx) -> Vector4 {
        PassResourceBindings bindings(globalRefl);
        const auto           bound = drawCtx.BindGlobal(ctx, bindings, false);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(bound));
        RasterDraw draw{};
        draw.shader = globalShader;
        const PassResourceBindings *groups[]{&bindings};
        const auto                  applied = PassResourceBindings::Apply(ctx, draw, groups);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(applied));
        const auto bytes = ctx.FindDrawUniformBytes(draw, 0u, 0u);
        EXPECT_TRUE(bytes.has_value());
        if (!bytes)
            return {};
        const auto vec = ReadReflectedVec4(globalRefl, 0u, 0u, "exposureParams", *bytes);
        EXPECT_TRUE(vec.has_value());
        return vec.value_or(Vector4{});
    };

    DrawBindingContext drawCtx;
    drawCtx.BeginView({0u, 1u}, 1u);
    {
        const Vector4 def = readBoundExposure(drawCtx);
        EXPECT_FLOAT_EQ(def.x, 1.f);
        EXPECT_FLOAT_EQ(def.y, 1.f);
        EXPECT_FLOAT_EQ(def.z, 1.f);
        EXPECT_FLOAT_EQ(def.w, 0.f);
    }

    SceneViewSettings clampedStops{.hdr = 1, .exposure = -14.f, .exposureMode = RenderExposureMode::RELATIVE_STOPS};
    const auto        fe = ComputeSceneFrameExposure(clampedStops, true);
    InvokeSetFrameExposure(drawCtx, fe, 0.5f);
    {
        const Vector4 propagated = readBoundExposure(drawCtx);
        EXPECT_FLOAT_EQ(propagated.x, fe.preExposure);
        EXPECT_FLOAT_EQ(propagated.y, fe.invPreExposure);
        EXPECT_FLOAT_EQ(propagated.z, 0.5f);
        EXPECT_FLOAT_EQ(propagated.w, fe.residualExposureLog2);
    }

    // BeginView must reset exposureParams to identity {1, 1, 1, 0}.
    drawCtx.BeginView({1u, 1u}, 2u);
    {
        const Vector4 afterBegin = readBoundExposure(drawCtx);
        EXPECT_FLOAT_EQ(afterBegin.x, 1.f);
        EXPECT_FLOAT_EQ(afterBegin.y, 1.f);
        EXPECT_FLOAT_EQ(afterBegin.z, 1.f);
        EXPECT_FLOAT_EQ(afterBegin.w, 0.f);
    }

    // Reset must also restore identity {1, 1, 1, 0}.
    InvokeSetFrameExposure(drawCtx, fe, 2.f);
    drawCtx.Reset();
    {
        const Vector4 afterReset = readBoundExposure(drawCtx);
        EXPECT_FLOAT_EQ(afterReset.x, 1.f);
        EXPECT_FLOAT_EQ(afterReset.y, 1.f);
        EXPECT_FLOAT_EQ(afterReset.z, 1.f);
        EXPECT_FLOAT_EQ(afterReset.w, 0.f);
    }
}

TEST_F(PipelinePreExposureHdrBlindTest, SceneBlackboardPropagatesFrameExposureAndMediumFlagToStageContexts)
{
    SceneBlackboard bb{};
    EXPECT_EQ(bb.hdrFormat, PixelFormat::RGBA16_SFLOAT);
    EXPECT_FLOAT_EQ(bb.frameExposure.preExposure, 1.f);
    EXPECT_FLOAT_EQ(bb.frameExposure.invPreExposure, 1.f);
    EXPECT_FLOAT_EQ(bb.frameExposure.preExposureLog2, 0.f);
    EXPECT_FLOAT_EQ(bb.frameExposure.residualExposureLog2, 0.f);
    EXPECT_FLOAT_EQ(bb.frameExposure.totalExposureLog2, 0.f);
    EXPECT_FALSE(bb.sceneMediumPassActive);

    const SceneStageViewContext defaultStageView{.view = view};
    EXPECT_FLOAT_EQ(defaultStageView.preExposure, 1.f);
    EXPECT_FLOAT_EQ(defaultStageView.invPreExposure, 1.f);
    EXPECT_FALSE(defaultStageView.sceneMediumPassActive);

    const SceneRenderStageContext defaultLegacyStage{.view = view};
    EXPECT_FLOAT_EQ(defaultLegacyStage.preExposure, 1.f);
    EXPECT_FLOAT_EQ(defaultLegacyStage.invPreExposure, 1.f);
    EXPECT_FALSE(defaultLegacyStage.sceneMediumPassActive);

    SceneViewSettings ev15{.hdr = 1, .exposure = 15.f, .exposureMode = RenderExposureMode::EV100};
    bb.frameExposure         = ComputeSceneFrameExposure(ev15, true);
    bb.sceneMediumPassActive = true;

    const SceneStageViewContext propagated = bb.MakeStageViewContext(view);
    EXPECT_FLOAT_EQ(propagated.preExposure, bb.frameExposure.preExposure);
    EXPECT_FLOAT_EQ(propagated.invPreExposure, bb.frameExposure.invPreExposure);
    EXPECT_TRUE(propagated.sceneMediumPassActive);
}

TEST_F(PipelinePreExposureHdrBlindTest, SceneRenderPipelineBuildViewAllocatesRgba16HdrUnconditionallyAndPropagatesExposure)
{
    const Name sceneName("scene");
    auto       pipeline = CreateSceneRenderPipeline(sceneName, shaders);
    ASSERT_NE(pipeline, nullptr);

    auto mediumAndStage = std::make_shared<ProbeMediumAndStageContributor>(Name("blind.medium"));
    auto legacyExt      = std::make_shared<ProbeLegacyExtension>(Name("blind.legacy"));
    ctx.inputs.sceneExtensions.push_back({sceneName, mediumAndStage});
    ctx.inputs.sceneExtensions.push_back({sceneName, legacyExt});

    // Case 1: EV100 + active physical volumetric medium must still allocate RGBA16_SFLOAT (never RGBA32_SFLOAT).
    {
        SceneViewSettings vs{};
        vs.hdr                = 1;
        vs.exposureMode       = RenderExposureMode::EV100;
        vs.exposure           = 15.f;
        const auto expectedFe = ComputeSceneFrameExposure(vs, true);

        mediumAndStage->activeMedium = MakePhysicalSkyMedium(false);
        ctx.frame->packetSequence    = 1u;
        ctx.frame->views             = {view};
        ctx.frame->extensions        = {
            SceneViewInput(sceneName, ctx.target.output.viewport, vs),
            FrameExtensionPayload{.feature = Name("blind.medium"), .outputs = {ctx.target.output.viewport}},
            FrameExtensionPayload{.feature = Name("blind.legacy"), .outputs = {ctx.target.output.viewport}},
        };

        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(pipeline->Prepare(ctx)));
        ctx.ClearRecordedPasses();
        ctx.createdImageDescs.clear();
        const auto built = pipeline->BuildView(ctx, view);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(built))
            << (std::holds_alternative<FrameError>(built) ? std::get<FrameError>(built).message : "");

        ASSERT_EQ(mediumAndStage->opaqueCalls, 1u);
        const auto hdrColorDesc = ctx.GetImageDescriptor(mediumAndStage->observedOpaqueColor);
        ASSERT_TRUE(hdrColorDesc.has_value());
        EXPECT_EQ(hdrColorDesc->format, PixelFormat::RGBA16_SFLOAT);
        EXPECT_EQ(mediumAndStage->observedBlackboardHdrFormat, PixelFormat::RGBA16_SFLOAT);
        EXPECT_FLOAT_EQ(mediumAndStage->observedPreExposure, expectedFe.preExposure);
        EXPECT_FLOAT_EQ(mediumAndStage->observedInvPreExposure, expectedFe.invPreExposure);
        EXPECT_TRUE(mediumAndStage->observedMediumPassActive);
        EXPECT_TRUE(mediumAndStage->observedBlackboardMediumFlag);
        EXPECT_FLOAT_EQ(mediumAndStage->observedBlackboardExposure.preExposure, expectedFe.preExposure);

        ASSERT_EQ(legacyExt->buildCalls, 1u);
        EXPECT_FLOAT_EQ(legacyExt->buildPreExposure, expectedFe.preExposure);
        EXPECT_FLOAT_EQ(legacyExt->buildInvPreExposure, expectedFe.invPreExposure);
        EXPECT_TRUE(legacyExt->buildMediumPassActive);
        EXPECT_EQ(ctx.GetImageDescriptor(legacyExt->buildColor)->format, PixelFormat::RGBA16_SFLOAT);

        ASSERT_EQ(legacyExt->measureCalls, 1u);
        EXPECT_FLOAT_EQ(legacyExt->measurePreExposure, expectedFe.preExposure);
        EXPECT_FLOAT_EQ(legacyExt->measureInvPreExposure, expectedFe.invPreExposure);
        EXPECT_TRUE(legacyExt->measureMediumPassActive);
    }

    // Case 2: RELATIVE_STOPS -16 with no active medium sets sceneMediumPassActive = false and clamped preExposure.
    {
        SceneViewSettings vs{};
        vs.hdr                = 1;
        vs.exposureMode       = RenderExposureMode::RELATIVE_STOPS;
        vs.exposure           = -16.f;
        const auto expectedFe = ComputeSceneFrameExposure(vs, true);

        mediumAndStage->activeMedium = std::nullopt;
        mediumAndStage->opaqueCalls  = 0u;
        legacyExt->buildCalls        = 0u;
        legacyExt->measureCalls      = 0u;
        ctx.frame->packetSequence    = 2u;
        ctx.graphId                  = 2u;
        ctx.frame->extensions        = {
            SceneViewInput(sceneName, ctx.target.output.viewport, vs),
            FrameExtensionPayload{.feature = Name("blind.legacy"), .outputs = {ctx.target.output.viewport}},
        };

        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(pipeline->Prepare(ctx)));
        const auto built = pipeline->BuildView(ctx, view);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(built))
            << (std::holds_alternative<FrameError>(built) ? std::get<FrameError>(built).message : "");

        ASSERT_EQ(mediumAndStage->opaqueCalls, 1u);
        EXPECT_EQ(ctx.GetImageDescriptor(mediumAndStage->observedOpaqueColor)->format, PixelFormat::RGBA16_SFLOAT);
        EXPECT_FLOAT_EQ(mediumAndStage->observedPreExposure, expectedFe.preExposure);
        EXPECT_FLOAT_EQ(mediumAndStage->observedInvPreExposure, expectedFe.invPreExposure);
        EXPECT_FALSE(mediumAndStage->observedMediumPassActive);
        EXPECT_FALSE(legacyExt->buildMediumPassActive);
        EXPECT_FALSE(legacyExt->measureMediumPassActive);
        EXPECT_FLOAT_EQ(legacyExt->measurePreExposure, std::exp2(-12.f));
        EXPECT_FLOAT_EQ(legacyExt->measureInvPreExposure, std::exp2(12.f));
    }

    // Case 3: LDR (!hdr) propagates identity exposure {1, 1}.
    {
        SceneViewSettings vs{};
        vs.hdr                       = 0;
        vs.exposure                  = 3.f;
        mediumAndStage->activeMedium = std::nullopt;
        mediumAndStage->opaqueCalls  = 0u;
        ctx.frame->packetSequence    = 3u;
        ctx.graphId                  = 3u;
        ctx.frame->extensions        = {SceneViewInput(sceneName, ctx.target.output.viewport, vs)};

        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(pipeline->Prepare(ctx)));
        const auto built = pipeline->BuildView(ctx, view);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(built));
        ASSERT_EQ(mediumAndStage->opaqueCalls, 1u);
        EXPECT_FLOAT_EQ(mediumAndStage->observedPreExposure, 1.f);
        EXPECT_FLOAT_EQ(mediumAndStage->observedInvPreExposure, 1.f);
    }
}

TEST_F(PipelinePreExposureHdrBlindTest, SceneTsaaRendererBeginValidatesPreExposureAndTracksRatioWithoutReset)
{
    SceneTsaaRenderer renderer;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(renderer.Prepare(ctx, shaders)));

    SceneTsaaSettings settings{};
    settings.mode = SceneTsaaMode::TSAA;

    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();
    const float ninf = -std::numeric_limits<float>::infinity();

    // Non-positive and non-finite preExposure values must be rejected with INVALID_ARGUMENT.
    ctx.frame->packetSequence = 1u;
    for (const float invalid : {0.f, -1e-6f, -1.f, -100.f, qnan, pinf, ninf}) {
        SCOPED_TRACE(invalid);
        const auto res = renderer.Begin(ctx, view, ctx.target, settings, PixelFormat::RGBA16_SFLOAT, RenderExposureMode::RELATIVE_STOPS, invalid);
        ASSERT_TRUE(std::holds_alternative<FrameError>(res));
        EXPECT_EQ(std::get<FrameError>(res).code, FrameErrorCode::INVALID_ARGUMENT);
    }

    // Frame 1: initial accepted preExposure = 0.25 -> exposure = {0.25, 0.25, 0, 0}.
    {
        ctx.frame->packetSequence = 1u;
        auto began = renderer.Begin(ctx, view, ctx.target, settings, PixelFormat::RGBA16_SFLOAT, RenderExposureMode::RELATIVE_STOPS, 0.25f);
        ASSERT_TRUE(std::holds_alternative<SceneTsaaRenderer::Session>(began))
            << (std::holds_alternative<FrameError>(began) ? std::get<FrameError>(began).message : "");
        const auto &session = std::get<SceneTsaaRenderer::Session>(began);
        EXPECT_FALSE(session.previous);
        EXPECT_FLOAT_EQ(session.params.exposure.x, 0.25f);
        EXPECT_FLOAT_EQ(session.params.exposure.y, 0.25f);
        EXPECT_FLOAT_EQ(session.params.exposure.z, 0.f);
        EXPECT_FLOAT_EQ(session.params.exposure.w, 0.f);
        renderer.OnFrameSubmitted(1u);
    }

    // Frame 2: exposure changes to 4.0 -> exposure = {4.0, 0.25, 0, 0} WITHOUT resetting history (temporal.y == 0).
    {
        ctx.importPersistentImagesInitialized = true;
        ctx.frame->packetSequence             = 2u;
        auto began = renderer.Begin(ctx, view, ctx.target, settings, PixelFormat::RGBA16_SFLOAT, RenderExposureMode::RELATIVE_STOPS, 4.0f);
        ASSERT_TRUE(std::holds_alternative<SceneTsaaRenderer::Session>(began));
        const auto &session = std::get<SceneTsaaRenderer::Session>(began);
        EXPECT_TRUE(session.previous);
        EXPECT_FLOAT_EQ(session.params.temporal.y, 0.f);
        EXPECT_FLOAT_EQ(session.params.exposure.x, 4.0f);
        EXPECT_FLOAT_EQ(session.params.exposure.y, 0.25f);
        EXPECT_FLOAT_EQ(session.params.exposure.z, 0.f);
        EXPECT_FLOAT_EQ(session.params.exposure.w, 0.f);
        renderer.OnFrameSubmitted(2u);
    }

    // Frame 3: rejected invalid preExposure must leave accepted history (4.0) intact.
    {
        ctx.frame->packetSequence = 3u;
        const auto bad = renderer.Begin(ctx, view, ctx.target, settings, PixelFormat::RGBA16_SFLOAT, RenderExposureMode::RELATIVE_STOPS, -2.f);
        ASSERT_TRUE(std::holds_alternative<FrameError>(bad));
        EXPECT_EQ(std::get<FrameError>(bad).code, FrameErrorCode::INVALID_ARGUMENT);
    }

    // Frame 4: valid preExposure = 0.5 still tracks previous accepted 4.0 without reset.
    {
        ctx.frame->packetSequence = 4u;
        auto began = renderer.Begin(ctx, view, ctx.target, settings, PixelFormat::RGBA16_SFLOAT, RenderExposureMode::RELATIVE_STOPS, 0.5f);
        ASSERT_TRUE(std::holds_alternative<SceneTsaaRenderer::Session>(began));
        const auto &session = std::get<SceneTsaaRenderer::Session>(began);
        EXPECT_TRUE(session.previous);
        EXPECT_FLOAT_EQ(session.params.temporal.y, 0.f);
        EXPECT_FLOAT_EQ(session.params.exposure.x, 0.5f);
        EXPECT_FLOAT_EQ(session.params.exposure.y, 4.0f);
        renderer.OnFrameSubmitted(4u);
    }

    // Frame 5: switching exposureMode from RELATIVE_STOPS to EV100 still triggers reset code 7.
    {
        ctx.frame->packetSequence = 5u;
        auto began                = renderer.Begin(ctx, view, ctx.target, settings, PixelFormat::RGBA16_SFLOAT, RenderExposureMode::EV100, 0.125f);
        ASSERT_TRUE(std::holds_alternative<SceneTsaaRenderer::Session>(began));
        const auto &session = std::get<SceneTsaaRenderer::Session>(began);
        EXPECT_FALSE(session.previous);
        EXPECT_FLOAT_EQ(session.params.temporal.y, 7.f);
        EXPECT_FLOAT_EQ(session.params.exposure.x, 0.125f);
        EXPECT_FLOAT_EQ(session.params.exposure.y, 0.125f);
    }
}

TEST_F(PipelinePreExposureHdrBlindTest, BloomShaderRetires32fAndCompositeEntriesAcrossShaderMetadataAndResources)
{
    ShaderCompilerSlang compiler;
    std::string         bloomSrc;
    ASSERT_TRUE(sources->ReadFile("aurora/pipeline/Bloom.slang", bloomSrc));

    // All 5 retained fragment entries plus VSMain must compile cleanly.
    const std::array<std::pair<const char *, ShaderStageFlagBit>, 6> retained{{
        {"VSMain", ShaderStageFlagBit::VS},
        {"FSPrefilter", ShaderStageFlagBit::FS},
        {"FSDownsample", ShaderStageFlagBit::FS},
        {"FSAnamorphicBlur", ShaderStageFlagBit::FS},
        {"FSAnamorphicCombine", ShaderStageFlagBit::FS},
        {"FSUpsample", ShaderStageFlagBit::FS},
    }};
    for (const auto &[entry, stage] : retained) {
        SCOPED_TRACE(entry);
        ShaderCompileDesc desc{};
        desc.source     = bloomSrc;
        desc.sourcePath = "aurora/pipeline/Bloom.slang";
        desc.entry      = entry;
        desc.stage      = stage;
        desc.target     = ShaderTarget::SPIRV;
        desc.fileSystem = sources.get();
        ShaderCompileResult out{};
        EXPECT_TRUE(compiler.Compile(desc, out)) << out.errorInfo;
    }

    // Retired entries must fail to compile.
    for (const char *retired : {"FSPrefilter32F", "FSComposite", "FSComposite32F"}) {
        SCOPED_TRACE(retired);
        ShaderCompileDesc desc{};
        desc.source     = bloomSrc;
        desc.sourcePath = "aurora/pipeline/Bloom.slang";
        desc.entry      = retired;
        desc.stage      = ShaderStageFlagBit::FS;
        desc.target     = ShaderTarget::SPIRV;
        desc.fileSystem = sources.get();
        ShaderCompileResult out{};
        EXPECT_FALSE(compiler.Compile(desc, out));
    }

    // Bloom.slang.json must list the 5 retained fragment entries and omit all 3 retired entries.
    std::string bloomJson;
    ASSERT_TRUE(sources->ReadFile("aurora/pipeline/Bloom.slang.json", bloomJson));
    for (const char *entry : {"VSMain", "FSPrefilter", "FSDownsample", "FSAnamorphicBlur", "FSAnamorphicCombine", "FSUpsample"}) {
        EXPECT_NE(bloomJson.find(entry), std::string::npos) << entry;
    }
    for (const char *retired : {"FSPrefilter32F", "FSComposite", "FSComposite32F"}) {
        EXPECT_EQ(bloomJson.find(retired), std::string::npos) << retired;
    }

    // engine/aurora/resources.json must also omit all 3 retired Bloom entries.
    const auto    resourcesPath = std::filesystem::path(AURORA_SHADER_ASSET_DIR) / "../../resources.json";
    std::ifstream resourcesFile(resourcesPath);
    ASSERT_TRUE(resourcesFile.is_open()) << resourcesPath.string();
    std::stringstream buffer;
    buffer << resourcesFile.rdbuf();
    const std::string resourcesText = buffer.str();
    const size_t      bloomPos      = resourcesText.find("aurora/pipeline/Bloom.slang");
    ASSERT_NE(bloomPos, std::string::npos);
    const size_t entriesEnd = resourcesText.find(']', bloomPos);
    ASSERT_NE(entriesEnd, std::string::npos);
    const std::string_view bloomBlock(resourcesText.data() + bloomPos, entriesEnd - bloomPos + 1u);
    for (const char *entry : {"VSMain", "FSPrefilter", "FSDownsample", "FSAnamorphicBlur", "FSAnamorphicCombine", "FSUpsample"}) {
        EXPECT_NE(bloomBlock.find(entry), std::string_view::npos) << entry;
    }
    for (const char *retired : {"FSPrefilter32F", "FSComposite", "FSComposite32F"}) {
        EXPECT_EQ(bloomBlock.find(retired), std::string_view::npos) << retired;
    }
}

TEST_F(PipelinePreExposureHdrBlindTest, SceneBloomRendererApplyReturnsHalfResRgba16WithoutCompositePass)
{
    SceneBloomRenderer renderer;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(renderer.Prepare(ctx, shaders)));

    // Disabled, non-positive intensity, and sub-2x2 extents return an empty handle with zero passes.
    {
        SceneBloomSettings disabled{};
        disabled.enabled   = false;
        disabled.intensity = 0.5f;
        ctx.ClearRecordedPasses();
        const auto res = renderer.Apply(ctx, {1, 50}, {64, 48}, disabled, 0.f);
        ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(res));
        EXPECT_EQ(std::get<GraphImageHandle>(res).graph, 0u);
        EXPECT_TRUE(ctx.rasterPasses.empty());
    }
    {
        SceneBloomSettings zeroInt{};
        zeroInt.enabled   = true;
        zeroInt.intensity = 0.f;
        ctx.ClearRecordedPasses();
        const auto res = renderer.Apply(ctx, {1, 50}, {64, 48}, zeroInt, 0.f);
        ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(res));
        EXPECT_EQ(std::get<GraphImageHandle>(res).graph, 0u);
        EXPECT_TRUE(ctx.rasterPasses.empty());
    }
    for (const Extent2D tiny : {Extent2D{1, 64}, Extent2D{64, 1}, Extent2D{1, 1}}) {
        SCOPED_TRACE(tiny.width);
        SceneBloomSettings enabled{};
        enabled.enabled   = true;
        enabled.intensity = 0.4f;
        ctx.ClearRecordedPasses();
        const auto res = renderer.Apply(ctx, {1, 50}, tiny, enabled, 0.f);
        ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(res));
        EXPECT_EQ(std::get<GraphImageHandle>(res).graph, 0u);
        EXPECT_TRUE(ctx.rasterPasses.empty());
    }

    // Active bloom with anamorphic streaks and residualExposureLog2 = -4 returns half-res RGBA16_SFLOAT without composite.
    {
        SceneBloomSettings active{};
        active.enabled         = true;
        active.intensity       = 0.45f;
        active.anamorphicRatio = 0.5f;

        ctx.ClearRecordedPasses();
        const auto res = renderer.Apply(ctx, {1, 51}, {64, 48}, active, -4.f);
        ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(res))
            << (std::holds_alternative<FrameError>(res) ? std::get<FrameError>(res).message : "");
        const auto bloomImg = std::get<GraphImageHandle>(res);
        ASSERT_NE(bloomImg.graph, 0u);

        const auto bloomDesc = ctx.GetImageDescriptor(bloomImg);
        ASSERT_TRUE(bloomDesc.has_value());
        EXPECT_EQ(bloomDesc->format, PixelFormat::RGBA16_SFLOAT);
        EXPECT_EQ(bloomDesc->extent.width, 32u);
        EXPECT_EQ(bloomDesc->extent.height, 24u);

        EXPECT_TRUE(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.composite").empty());
        const auto prefilterPasses = FindPassesByLabel(ctx.rasterPasses, "scene.bloom.prefilter");
        ASSERT_EQ(prefilterPasses.size(), 1u);
        EXPECT_GE(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.downsample").size(), 1u);
        EXPECT_GE(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.upsample").size(), 1u);
        EXPECT_EQ(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.anamorphic.blur0").size(), 1u);
        EXPECT_EQ(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.anamorphic.blur1").size(), 1u);
        EXPECT_EQ(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.anamorphic.combine").size(), 1u);

        for (const auto &pass : ctx.rasterPasses) {
            ExpectFullscreenDontCarePass(pass, pass.profileLabel.c_str());
        }

        // Prefilter must receive residual exposure gain exp2(-4.0) and its inverse.
        const auto bytes = ctx.FindDrawUniformBytes(prefilterPasses[0]->draws[0], 1u, 0u);
        ASSERT_TRUE(bytes.has_value());
        const auto expVec = ReadReflectedVec4(shared::GetBloomPassReflection(), 1u, 0u, "exposure", *bytes);
        ASSERT_TRUE(expVec.has_value());
        EXPECT_NEAR(expVec->x, std::exp2(-4.f), 1e-6f);
        EXPECT_NEAR(expVec->y, std::exp2(4.f), 1e-5f);
    }
}

TEST_F(PipelinePreExposureHdrBlindTest, PostProcessStageToneMapMergesBloomFallbackResidualAnd8BitDither)
{
    // Verify ToneMapPass reflection declares bloomParams, gBloomColor (set 1, binding 3), and gBloomSampler (set 1, binding 4).
    shared::ToneMapParams probeParams{};
    probeParams.bloomParams = {0.5f, 1.f / 255.f, 0.f, 0.f};
    EXPECT_FLOAT_EQ(probeParams.bloomParams.x, 0.5f);
    EXPECT_EQ(shared::ToneMapPassBindings::gBloomColor.set, 1u);
    EXPECT_EQ(shared::ToneMapPassBindings::gBloomColor.binding, 3u);
    EXPECT_EQ(shared::ToneMapPassBindings::gBloomSampler.set, 1u);
    EXPECT_EQ(shared::ToneMapPassBindings::gBloomSampler.binding, 4u);

    PostProcessStage   stage;
    GpuOcclusionSystem occlusion;
    ASSERT_TRUE(
        std::holds_alternative<FrameOperationComplete>(stage.Prepare(ctx, shaders, PostProcessStage::Requirements{.hdr = true, .bloom = true})));

    const auto &toneMapRefl = shared::GetToneMapPassReflection();

    // Case 1: Bloom disabled -> 1x1 black fallback clear + bloomParams.x == 0 + residualExposureLog2 in display.z.
    {
        ctx.target.output.format = PixelFormat::RGBA8_UNORM;
        SceneBlackboard bb{};
        bb.hdr                        = true;
        bb.extent                     = ctx.target.output.extent;
        bb.target                     = ctx.target;
        bb.color                      = {1, 60};
        bb.viewSettings.hdr           = 1;
        bb.viewSettings.exposureMode  = RenderExposureMode::RELATIVE_STOPS;
        bb.viewSettings.exposure      = -16.f;
        bb.viewSettings.bloom.enabled = false;
        bb.frameExposure              = ComputeSceneFrameExposure(bb.viewSettings, true);
        bb.postSettings.ssr.enabled   = false;

        ctx.ClearRecordedPasses();
        const auto res = stage.BuildPostProcessAndToneMap(ctx, view, occlusion, bb);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(res))
            << (std::holds_alternative<FrameError>(res) ? std::get<FrameError>(res).message : "");

        EXPECT_TRUE(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.composite").empty());
        const auto *fallbackClear = FindClearByLabel(ctx.clearPasses, "scene.tonemap.bloom.fallback");
        ASSERT_NE(fallbackClear, nullptr);
        const auto fallbackDesc = ctx.GetImageDescriptor(fallbackClear->image);
        ASSERT_TRUE(fallbackDesc.has_value());
        EXPECT_EQ(fallbackDesc->format, PixelFormat::RGBA16_SFLOAT);
        EXPECT_EQ(fallbackDesc->extent.width, 1u);
        EXPECT_EQ(fallbackDesc->extent.height, 1u);
        EXPECT_FLOAT_EQ(fallbackClear->color.color.float32[0], 0.f);
        EXPECT_FLOAT_EQ(fallbackClear->color.color.float32[1], 0.f);
        EXPECT_FLOAT_EQ(fallbackClear->color.color.float32[2], 0.f);

        const auto toneMapPasses = FindPassesByLabel(ctx.rasterPasses, "scene.tonemap");
        ASSERT_EQ(toneMapPasses.size(), 1u);
        ExpectFullscreenDontCarePass(*toneMapPasses[0], "scene.tonemap (bloom off)");

        const auto &draw = toneMapPasses[0]->draws[0];
        EXPECT_EQ(ctx.FindDrawImage(draw, 1u, 3u), fallbackClear->image);
        const auto bloomSampler = ctx.FindDrawSampler(draw, 1u, 4u);
        ASSERT_TRUE(bloomSampler.has_value());
        EXPECT_TRUE(bloomSampler->IsValid());

        const auto bytes = ctx.FindDrawUniformBytes(draw, 1u, 0u);
        ASSERT_TRUE(bytes.has_value());
        const auto display     = ReadReflectedVec4(toneMapRefl, 1u, 0u, "display", *bytes);
        const auto bloomParams = ReadReflectedVec4(toneMapRefl, 1u, 0u, "bloomParams", *bytes);
        ASSERT_TRUE(display.has_value());
        ASSERT_TRUE(bloomParams.has_value());
        EXPECT_FLOAT_EQ(display->z, -4.f);
        EXPECT_FLOAT_EQ(display->w, 1.f);
        EXPECT_FLOAT_EQ(bloomParams->x, 0.f);
        EXPECT_NEAR(bloomParams->y, 1.f / 255.f, 1e-7f);
    }

    // Case 2: Bloom enabled -> half-res RGBA16 bloom bound directly to gBloomColor, zero composite pass, zero fallback.
    {
        ctx.target.output.format = PixelFormat::RGBA8_UNORM;
        SceneBlackboard bb{};
        bb.hdr                          = true;
        bb.extent                       = ctx.target.output.extent;
        bb.target                       = ctx.target;
        bb.color                        = {1, 61};
        bb.viewSettings.hdr             = 1;
        bb.viewSettings.exposureMode    = RenderExposureMode::RELATIVE_STOPS;
        bb.viewSettings.exposure        = 15.5f;
        bb.viewSettings.bloom.enabled   = true;
        bb.viewSettings.bloom.intensity = 0.65f;
        bb.frameExposure                = ComputeSceneFrameExposure(bb.viewSettings, true);
        bb.postSettings.ssr.enabled     = false;

        ctx.ClearRecordedPasses();
        const auto res = stage.BuildPostProcessAndToneMap(ctx, view, occlusion, bb);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(res))
            << (std::holds_alternative<FrameError>(res) ? std::get<FrameError>(res).message : "");

        EXPECT_TRUE(FindPassesByLabel(ctx.rasterPasses, "scene.bloom.composite").empty());
        EXPECT_EQ(FindClearByLabel(ctx.clearPasses, "scene.tonemap.bloom.fallback"), nullptr);

        const auto toneMapPasses = FindPassesByLabel(ctx.rasterPasses, "scene.tonemap");
        ASSERT_EQ(toneMapPasses.size(), 1u);
        ExpectFullscreenDontCarePass(*toneMapPasses[0], "scene.tonemap (bloom on)");

        const auto &draw       = toneMapPasses[0]->draws[0];
        const auto  boundBloom = ctx.FindDrawImage(draw, 1u, 3u);
        ASSERT_TRUE(boundBloom.has_value());
        const auto boundDesc = ctx.GetImageDescriptor(*boundBloom);
        ASSERT_TRUE(boundDesc.has_value());
        EXPECT_EQ(boundDesc->format, PixelFormat::RGBA16_SFLOAT);
        EXPECT_EQ(boundDesc->extent.width, ctx.target.output.extent.width / 2u);
        EXPECT_EQ(boundDesc->extent.height, ctx.target.output.extent.height / 2u);
        EXPECT_TRUE(ctx.FindDrawSampler(draw, 1u, 4u).value_or(SamplerHandle{}).IsValid());

        const auto bytes = ctx.FindDrawUniformBytes(draw, 1u, 0u);
        ASSERT_TRUE(bytes.has_value());
        const auto display     = ReadReflectedVec4(toneMapRefl, 1u, 0u, "display", *bytes);
        const auto bloomParams = ReadReflectedVec4(toneMapRefl, 1u, 0u, "bloomParams", *bytes);
        ASSERT_TRUE(display.has_value());
        ASSERT_TRUE(bloomParams.has_value());
        EXPECT_FLOAT_EQ(display->z, 3.5f);
        EXPECT_FLOAT_EQ(bloomParams->x, 0.65f);
        EXPECT_NEAR(bloomParams->y, 1.f / 255.f, 1e-7f);
    }

    // Case 3: 8-bit formats receive ditherScale = 1/255 while non-8-bit formats receive 0.
    struct FormatExpectation {
        PixelFormat format;
        float       expectedDither;
        float       expectedManualSrgb;
    };
    const std::array<FormatExpectation, 7> formatCases{{
        {PixelFormat::RGBA8_UNORM, 1.f / 255.f, 1.f},
        {PixelFormat::RGBA8_SRGB, 1.f / 255.f, 0.f},
        {PixelFormat::BGRA8_UNORM, 1.f / 255.f, 1.f},
        {PixelFormat::BGRA8_SRGB, 1.f / 255.f, 0.f},
        {PixelFormat::RGBA16_SFLOAT, 0.f, 1.f},
        {PixelFormat::RGBA16_UNORM, 0.f, 1.f},
        {PixelFormat::RGBA32_SFLOAT, 0.f, 1.f},
    }};
    for (const auto &fc : formatCases) {
        SCOPED_TRACE(static_cast<uint32_t>(fc.format));
        ctx.target.output.format = fc.format;
        SceneBlackboard bb{};
        bb.hdr                        = true;
        bb.extent                     = ctx.target.output.extent;
        bb.target                     = ctx.target;
        bb.color                      = {1, 62};
        bb.viewSettings.hdr           = 1;
        bb.viewSettings.bloom.enabled = false;
        bb.frameExposure              = ComputeSceneFrameExposure(bb.viewSettings, true);
        bb.postSettings.ssr.enabled   = false;

        ctx.ClearRecordedPasses();
        const auto res = stage.BuildPostProcessAndToneMap(ctx, view, occlusion, bb);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(res));
        const auto toneMapPasses = FindPassesByLabel(ctx.rasterPasses, "scene.tonemap");
        ASSERT_EQ(toneMapPasses.size(), 1u);
        const auto bytes = ctx.FindDrawUniformBytes(toneMapPasses[0]->draws[0], 1u, 0u);
        ASSERT_TRUE(bytes.has_value());
        const auto display     = ReadReflectedVec4(toneMapRefl, 1u, 0u, "display", *bytes);
        const auto bloomParams = ReadReflectedVec4(toneMapRefl, 1u, 0u, "bloomParams", *bytes);
        ASSERT_TRUE(display.has_value());
        ASSERT_TRUE(bloomParams.has_value());
        EXPECT_NEAR(bloomParams->y, fc.expectedDither, 1e-7f);
        if (fc.format == PixelFormat::RGBA8_UNORM || fc.format == PixelFormat::RGBA8_SRGB || fc.format == PixelFormat::BGRA8_UNORM ||
            fc.format == PixelFormat::BGRA8_SRGB) {
            EXPECT_FLOAT_EQ(display->w, fc.expectedManualSrgb);
        }
    }
}

#if !defined(SKY_PLATFORM_ANDROID) && !defined(SKY_PLATFORM_OHOS) && !defined(SKY_PLATFORM_IOS)
TEST_F(PipelinePreExposureHdrBlindTest, SceneGiAndVctUseRgba16ForIrradianceAndRadianceAndRetainRgba32PrecisionTargets)
{
    ctx.inputs.sceneGeometry = std::make_shared<EmptySceneGeometryResolver>();
    ctx.frame->views         = {view};
    const std::array<ViewportId, 1> outputs{ctx.target.output.viewport};

    // PROBES: probes.irradiance is RGBA16_SFLOAT while probes.distance and transient rays remain RGBA32_SFLOAT.
    {
        ctx.frame->packetSequence = 1u;
        ctx.persistentImageDescs.clear();
        ctx.ClearRecordedPasses();

        SceneGiRenderer renderer;
        ASSERT_TRUE(
            std::holds_alternative<FrameOperationComplete>(renderer.Prepare(ctx, shaders, outputs, SceneGiRenderer::Requirements{.probes = true})));

        SceneGiSettings settings{};
        settings.enabled        = 1u;
        settings.method         = SceneGiMethod::PROBES;
        settings.countX         = 2u;
        settings.countY         = 2u;
        settings.countZ         = 2u;
        settings.raysPerProbe   = 64u;
        settings.probesPerFrame = 8u;
        ASSERT_FALSE(ValidateSceneGi(settings).has_value());

        PassResourceBindings giBindings(shared::GetSceneGiPassReflection());
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(renderer.Build(ctx, view, settings, GraphImageHandle{1, 130}, giBindings, true)));

        uint32_t probeFp16Count = 0u;
        uint32_t probeFp32Count = 0u;
        for (const auto &desc : ctx.persistentImageDescs) {
            if (desc.extent.width == settings.countX * 8u && desc.extent.height == settings.countY * settings.countZ * 8u) {
                if (desc.format == PixelFormat::RGBA16_SFLOAT)
                    ++probeFp16Count;
                else if (desc.format == PixelFormat::RGBA32_SFLOAT)
                    ++probeFp32Count;
            }
        }
        EXPECT_EQ(probeFp16Count, 2u); // Ping-pong probes.irradiance[0..1]
        EXPECT_EQ(probeFp32Count, 2u); // Ping-pong probes.distance[0..1]

        const auto tracePasses = FindPassesByLabel(ctx.rasterPasses, "scene.gi.trace");
        ASSERT_EQ(tracePasses.size(), 1u);
        const auto raysDesc = ctx.GetImageDescriptor(tracePasses[0]->color);
        ASSERT_TRUE(raysDesc.has_value());
        EXPECT_EQ(raysDesc->format, PixelFormat::RGBA32_SFLOAT);
    }

    // VCT: radiance atlas and all 7 transient levels are RGBA16_SFLOAT while surface remains RGBA32_SFLOAT.
    {
        ctx.frame->packetSequence = 2u;
        ctx.graphId               = 2u;
        ctx.persistentImageDescs.clear();
        ctx.ClearRecordedPasses();

        SceneGiRenderer renderer;
        ASSERT_TRUE(
            std::holds_alternative<FrameOperationComplete>(renderer.Prepare(ctx, shaders, outputs, SceneGiRenderer::Requirements{.vct = true})));

        SceneGiSettings settings{};
        settings.enabled       = 1u;
        settings.method        = SceneGiMethod::VCT;
        settings.countX        = 2u;
        settings.countY        = 2u;
        settings.countZ        = 2u;
        settings.vctResolution = 32u;
        ASSERT_FALSE(ValidateSceneGi(settings).has_value());

        PassResourceBindings giBindings(shared::GetSceneGiPassReflection());
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(renderer.Build(ctx, view, settings, GraphImageHandle{2, 131}, giBindings, true)));

        const Extent2D surfaceExtent  = SceneVctAtlasExtent(settings.vctResolution);
        const Extent2D radianceExtent = SceneVctPackedAtlasExtent(settings.vctResolution);
        bool           foundSurface   = false;
        bool           foundRadiance  = false;
        for (const auto &desc : ctx.persistentImageDescs) {
            if (desc.extent.width == surfaceExtent.width && desc.extent.height == surfaceExtent.height) {
                foundSurface = true;
                EXPECT_EQ(desc.format, PixelFormat::RGBA32_SFLOAT);
            }
            if (desc.extent.width == radianceExtent.width && desc.extent.height == radianceExtent.height) {
                foundRadiance = true;
                EXPECT_EQ(desc.format, PixelFormat::RGBA16_SFLOAT);
            }
        }
        EXPECT_TRUE(foundSurface);
        EXPECT_TRUE(foundRadiance);

        const auto relightPasses = FindPassesByLabel(ctx.rasterPasses, "scene.vct.relight");
        ASSERT_EQ(relightPasses.size(), 1u);
        const auto level0Desc = ctx.GetImageDescriptor(relightPasses[0]->color);
        ASSERT_TRUE(level0Desc.has_value());
        EXPECT_EQ(level0Desc->format, PixelFormat::RGBA16_SFLOAT);

        const auto filterPasses = FindPassesByLabel(ctx.rasterPasses, "scene.vct.filter");
        ASSERT_EQ(filterPasses.size(), SceneVctRenderer::LEVEL_COUNT - 1u);
        for (size_t i = 0; i < filterPasses.size(); ++i) {
            SCOPED_TRACE(i);
            const auto levelDesc = ctx.GetImageDescriptor(filterPasses[i]->color);
            ASSERT_TRUE(levelDesc.has_value());
            EXPECT_EQ(levelDesc->format, PixelFormat::RGBA16_SFLOAT);
        }
    }
}
#endif

TEST_F(PipelinePreExposureHdrBlindTest, SceneEnvironmentRendererCachesDynamicSkyIblWithQuantizationLruAndReset)
{
    ctx.autoTrackPersistentInit = true;

    SceneEnvironmentQuality quality{};
    quality.transmittanceExtent       = {8, 4};
    quality.atmosphereIncidentExtent  = {4, 4};
    quality.cloudOpticalDepthExtent   = {8, 8};
    quality.cloudScatteringExtent     = {4, 4};
    quality.skyExtent                 = {16, 8};
    quality.diffuseExtent             = {8, 4};
    quality.brdfExtent                = {8, 8};
    quality.specularMipLevels         = 3u;
    quality.transmittanceSamples      = 4u;
    quality.atmosphereIncidentSamples = 4u;
    quality.diffuseSamples            = 4u;
    quality.specularSamples           = 4u;
    quality.brdfSamples               = 4u;
    quality.lookupCacheEntries        = 2u;
    ASSERT_FALSE(ValidateSceneEnvironmentQuality(quality).has_value());

    SceneEnvironmentRenderer renderer(quality);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(renderer.Prepare(ctx, shaders, true, false, true, true)));

    SceneViewSettings viewSettings{};
    viewSettings.environmentEnabled = 1u;

    const auto setCameraPosition = [&](const Vector3 &camPos) {
        view.view.cameraPosition = camPos;
        view.view.view           = RenderIdentityMatrix();
        view.view.view.v[12]     = -camPos.x;
        view.view.view.v[13]     = -camPos.y;
        view.view.view.v[14]     = -camPos.z;
    };

    const auto buildSkyFrame = [&](uint64_t graphId, const Vector3 &camPos, const SceneHeightFog &medium) {
        ctx.graphId = graphId;
        setCameraPosition(camPos);
        const auto lightingRes = renderer.BuildLightingResources(ctx, medium);
        EXPECT_TRUE(std::holds_alternative<SceneMediumLightingResources>(lightingRes));
        const auto lighting = std::get<SceneMediumLightingResources>(lightingRes);

        ctx.ClearRecordedPasses();
        ctx.persistentImageDescs.clear();
        PassResourceBindings envBindings(shared::GetSceneEnvironmentPassReflection());
        const auto           built = renderer.Build(ctx, view, SceneEnvironmentInputs{}, viewSettings, medium, lighting, envBindings);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(built))
            << (std::holds_alternative<FrameError>(built) ? std::get<FrameError>(built).message : "");
    };

    const auto expectSkyRebuild = [&](const char *label) {
        SCOPED_TRACE(label);
        EXPECT_EQ(FindPassesByLabel(ctx.rasterPasses, "scene.sky.radiance").size(), 1u);
        EXPECT_EQ(FindPassesByLabel(ctx.rasterPasses, "scene.sky.diffuse").size(), 1u);
        EXPECT_EQ(FindPassesByLabel(ctx.rasterPasses, "scene.sky.specular").size(), quality.specularMipLevels);
    };
    const auto expectSkyCacheHit = [&](const char *label) {
        SCOPED_TRACE(label);
        EXPECT_TRUE(FindPassesByLabel(ctx.rasterPasses, "scene.sky.radiance").empty());
        EXPECT_TRUE(FindPassesByLabel(ctx.rasterPasses, "scene.sky.diffuse").empty());
        EXPECT_TRUE(FindPassesByLabel(ctx.rasterPasses, "scene.sky.specular").empty());
    };

    // 1. Cold miss emits radiance + diffuse + specularMipLevels x specular and creates FP16 persistent IBL images.
    SceneHeightFog clearSky = MakePhysicalSkyMedium(false);
    buildSkyFrame(1u, {0.f, 10.0f, 0.f}, clearSky);
    expectSkyRebuild("cold-miss");
    {
        bool foundDiffuseFp16  = false;
        bool foundSpecularFp16 = false;
        for (const auto &desc : ctx.persistentImageDescs) {
            if (desc.extent.width == quality.diffuseExtent.width && desc.extent.height == quality.diffuseExtent.height && desc.mipLevels == 1u) {
                foundDiffuseFp16 = true;
                EXPECT_EQ(desc.format, PixelFormat::RGBA16_SFLOAT);
            }
            if (desc.extent.width == quality.skyExtent.width && desc.extent.height == quality.skyExtent.height &&
                desc.mipLevels == quality.specularMipLevels) {
                foundSpecularFp16 = true;
                EXPECT_EQ(desc.format, PixelFormat::RGBA16_SFLOAT);
            }
        }
        EXPECT_TRUE(foundDiffuseFp16);
        EXPECT_TRUE(foundSpecularFp16);
    }

    // 2. Identical repeat frame hits cache with zero sky passes.
    buildSkyFrame(2u, {0.f, 10.0f, 0.f}, clearSky);
    expectSkyCacheHit("identical-repeat");

    // 3. Sub-quantization Y move (<0.5m), volatile lightingCacheOrigin, and large XZ move without clouds still hit.
    clearSky.volume.lightingCacheOrigin = {123.f, 456.f, 789.f};
    buildSkyFrame(3u, {500.f, 10.4f, -350.f}, clearSky);
    expectSkyCacheHit("sub-quant-y-and-no-cloud-xz-and-volatile-origin");

    // 4. Altitude change >= 1m misses cache and rebuilds.
    buildSkyFrame(4u, {500.f, 11.1f, -350.f}, clearSky);
    expectSkyRebuild("altitude-change-1m");

    // 5. Sun radiance change misses cache and rebuilds.
    SceneHeightFog brighterSun     = clearSky;
    brighterSun.volume.sunRadiance = {20.f, 20.f, 20.f};
    buildSkyFrame(5u, {500.f, 11.1f, -350.f}, brighterSun);
    expectSkyRebuild("sun-change");

    // 6. Clouds active: XZ quantized on 16m grid (<8m hits, >=16m misses).
    SceneHeightFog cloudySky = MakePhysicalSkyMedium(true);
    buildSkyFrame(6u, {0.f, 10.0f, 0.f}, cloudySky);
    expectSkyRebuild("cloudy-cold-miss");

    cloudySky.volume.lightingCacheOrigin = {999.f, 111.f, 222.f};
    buildSkyFrame(7u, {7.5f, 10.3f, -7.5f}, cloudySky);
    expectSkyCacheHit("cloudy-sub-quant-xz-and-y");

    buildSkyFrame(8u, {16.0f, 10.0f, 0.f}, cloudySky);
    expectSkyRebuild("cloudy-xz-change-16m");

    // 7. LRU eviction obeys quality.lookupCacheEntries == 2.
    {
        SceneEnvironmentRenderer lruRenderer(quality);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(lruRenderer.Prepare(ctx, shaders, true, false, true, false)));
        const auto runLru = [&](uint64_t gid, float y) {
            ctx.graphId = gid;
            setCameraPosition({0.f, y, 0.f});
            const auto lightRes = lruRenderer.BuildLightingResources(ctx, clearSky);
            ASSERT_TRUE(std::holds_alternative<SceneMediumLightingResources>(lightRes));
            ctx.ClearRecordedPasses();
            PassResourceBindings envBindings(shared::GetSceneEnvironmentPassReflection());
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(lruRenderer.Build(
                ctx, view, SceneEnvironmentInputs{}, viewSettings, clearSky, std::get<SceneMediumLightingResources>(lightRes), envBindings)));
        };

        runLru(20u, 0.f); // Insert A (miss)
        expectSkyRebuild("lru-insert-A");
        runLru(21u, 10.f); // Insert B (miss)
        expectSkyRebuild("lru-insert-B");
        runLru(22u, 0.f); // Touch A (hit -> A becomes MRU, B becomes LRU)
        expectSkyCacheHit("lru-touch-A");
        runLru(23u, 20.f); // Insert C (miss -> evicts B, keeps A & C)
        expectSkyRebuild("lru-insert-C-evicts-B");
        runLru(24u, 0.f); // A must still hit
        expectSkyCacheHit("lru-A-survived");
        runLru(25u, 20.f); // C must still hit
        expectSkyCacheHit("lru-C-present");
        runLru(26u, 10.f); // B was evicted -> must miss
        expectSkyRebuild("lru-B-evicted");

        // 8. Reset() invalidates cached sky IBL.
        lruRenderer.Reset();
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(lruRenderer.Prepare(ctx, shaders, true, false, true, false)));
        runLru(27u, 10.f);
        expectSkyRebuild("after-reset-misses");
    }
}

TEST_F(PipelinePreExposureHdrBlindTest, SceneDecalPassPropagatesFrameExposureAndCompilesAcrossTargets)
{
    // Compile-time struct field & reflection layout check on SceneDecalPass.
    shared::SceneDecalParams probeDecal{};
    probeDecal.exposure = {0.125f, 8.f, 0.f, 0.f};
    EXPECT_FLOAT_EQ(probeDecal.exposure.x, 0.125f);
    EXPECT_FLOAT_EQ(probeDecal.exposure.y, 8.f);

    DecalStage decalStage;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(decalStage.Prepare(ctx, shaders)));

    SceneDecalDesc decal{};
    decal.world       = RenderIdentityMatrix();
    decal.world.v[14] = 0.5f;
    decal.baseColor   = {0.9f, 0.5f, 0.2f, 0.8f};
    decal.pattern     = SceneDecalPattern::SOLID;

    SceneBlackboard bb{};
    bb.color                  = {1, 70};
    bb.sceneDepth             = {1, 71};
    bb.extent                 = {64, 48};
    bb.jitteredViewProjection = RenderIdentityMatrix();
    bb.decals                 = {decal};
    SceneViewSettings vs{.hdr = 1, .exposure = -3.f, .exposureMode = RenderExposureMode::RELATIVE_STOPS};
    bb.frameExposure = ComputeSceneFrameExposure(vs, true);

    view.view.depthMode = RenderDepthMode::FORWARD;
    ctx.ClearRecordedPasses();
    const auto built = decalStage.Build(ctx, view, bb);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(built))
        << (std::holds_alternative<FrameError>(built) ? std::get<FrameError>(built).message : "");

    const auto decalPasses = FindPassesByLabel(ctx.rasterPasses, "scene.decals");
    ASSERT_EQ(decalPasses.size(), 1u);
    ASSERT_EQ(decalPasses[0]->draws.size(), 1u);

    const auto bytes = ctx.FindDrawUniformBytes(decalPasses[0]->draws[0], 1u, 0u);
    ASSERT_TRUE(bytes.has_value());
    const auto expVec = ReadReflectedVec4(shared::GetSceneDecalPassReflection(), 1u, 0u, "exposure", *bytes);
    ASSERT_TRUE(expVec.has_value());
    EXPECT_FLOAT_EQ(expVec->x, bb.frameExposure.preExposure);
    EXPECT_FLOAT_EQ(expVec->y, bb.frameExposure.invPreExposure);
    EXPECT_FLOAT_EQ(expVec->z, 0.f);
    EXPECT_FLOAT_EQ(expVec->w, 0.f);

    // Verify Decal.slang compiles cleanly across targets.
    ShaderCompilerSlang compiler;
    std::string         decalSrc;
    ASSERT_TRUE(sources->ReadFile("aurora/pipeline/Decal.slang", decalSrc));
#if defined(_WIN32)
    constexpr ShaderTarget kTargets[] = {ShaderTarget::SPIRV, ShaderTarget::DXIL, ShaderTarget::MSL};
#else
    constexpr ShaderTarget kTargets[] = {ShaderTarget::SPIRV, ShaderTarget::MSL};
#endif
    for (const ShaderTarget target : kTargets) {
        for (const auto &[entry, stage] : {std::pair{"VSMain", ShaderStageFlagBit::VS}, std::pair{"FSMain", ShaderStageFlagBit::FS}}) {
            SCOPED_TRACE(entry);
            ShaderCompileDesc desc{};
            desc.source     = decalSrc;
            desc.sourcePath = "aurora/pipeline/Decal.slang";
            desc.entry      = entry;
            desc.stage      = stage;
            desc.target     = target;
            desc.fileSystem = sources.get();
            ShaderCompileResult out{};
            EXPECT_TRUE(compiler.Compile(desc, out)) << out.errorInfo;
        }
    }
}
