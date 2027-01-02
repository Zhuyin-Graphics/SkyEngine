//
// Blind GPU TDD tests for Aurora Desktop vs Mobile pipeline split:
// native BackendCapabilities::supportsR11G11B10ColorTarget probing and live
// Vulkan / DX12 Forward PBR + CSM shadows + Bloom + ToneMap execution.
//

#include "ShaderSourcesFixture.h"

#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/pipeline/ScenePostProcess.h>
#include <aurora/pipeline/SceneRenderFeature.h>
#include <aurora/pipeline/SceneRenderPipeline.h>
#include <aurora/renderer/IRenderer.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/renderer/RendererProvider.h>
#include <aurora/renderer/RendererTypes.h>
#include <aurora/renderer/SceneViewSettings.h>
#include <aurora/resource/MaterialSchema.h>
#include <aurora/resource/MeshBuilder.h>
#include <aurora/rhi/Core.h>
#include <aurora/rhi/Device.h>
#include <aurora/rhi/Instance.h>
#include <aurora/shader/GlobalVariantLayout.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderResolver.h>
#include <aurora/shader/ShaderTechnique.h>
#include <aurora/shader/ShaderVariantAssembler.h>
#include <core/math/Matrix4.h>
#include <core/math/Vector2.h>
#include <core/math/Vector3.h>
#include <core/math/Vector4.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    enum class GpuBackendMode : uint8_t {
        VULKAN = 0,
#if defined(_WIN32)
        DX12,
#endif
    };

    const char *BackendName(GpuBackendMode mode) noexcept
    {
        switch (mode) {
        case GpuBackendMode::VULKAN: return "Vulkan";
#if defined(_WIN32)
        case GpuBackendMode::DX12: return "DX12";
#endif
        }
        return "Unknown";
    }

    API BackendApi(GpuBackendMode mode) noexcept
    {
        switch (mode) {
        case GpuBackendMode::VULKAN: return API::VULKAN;
#if defined(_WIN32)
        case GpuBackendMode::DX12: return API::DX12;
#endif
        }
        return API::VULKAN;
    }

    ShaderTarget BackendShaderTarget(API api) noexcept
    {
        switch (api) {
        case API::DX12: return ShaderTarget::DXIL;
        case API::METAL: return ShaderTarget::MSL;
        default: return ShaderTarget::SPIRV;
        }
    }

    struct ScopedSlangCompiler {
        ShaderCompilerSlang compiler;
        IShaderCompiler    *previous = ShaderCompilerFactory::Get().GetCompiler();

        ScopedSlangCompiler()
        {
            ShaderCompilerFactory::Get().Register(&compiler);
        }

        ~ScopedSlangCompiler()
        {
            ShaderCompilerFactory::Get().Register(previous);
        }
    };

    struct Rgba8Pixel {
        uint8_t r = 0u;
        uint8_t g = 0u;
        uint8_t b = 0u;
        uint8_t a = 0u;
    };

    Rgba8Pixel SamplePixel(const ViewportReadback &rb, uint32_t x, uint32_t y)
    {
        EXPECT_LT(x, rb.extent.width);
        EXPECT_LT(y, rb.extent.height);
        const size_t base = (static_cast<size_t>(y) * rb.extent.width + x) * 4u;
        EXPECT_LE(base + 4u, rb.bytes.size());
        if (base + 4u > rb.bytes.size()) {
            return {};
        }
        return {rb.bytes[base + 0u], rb.bytes[base + 1u], rb.bytes[base + 2u], rb.bytes[base + 3u]};
    }

    uint32_t PixelLuma(Rgba8Pixel p) noexcept
    {
        return (static_cast<uint32_t>(p.r) * 299u + static_cast<uint32_t>(p.g) * 587u + static_cast<uint32_t>(p.b) * 114u) / 1000u;
    }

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

    MeshGeometryData BuildHorizontalBox(float minX, float maxX, float minY, float maxY, float minZ, float maxZ)
    {
        // Top-facing slab quad with non-zero vertical thickness encoded via bottom+top faces so bounds are non-degenerate.
        const std::array<Vector3, 8> positions = {
            Vector3{minX, maxY, minZ}, Vector3{minX, maxY, maxZ}, Vector3{maxX, maxY, minZ}, Vector3{maxX, maxY, maxZ},
            Vector3{minX, minY, minZ}, Vector3{minX, minY, maxZ}, Vector3{maxX, minY, minZ}, Vector3{maxX, minY, maxZ},
        };
        const std::array<uint16_t, 12> indices = {
            0u, 1u, 2u, 2u, 1u, 3u, 4u, 6u, 5u, 6u, 7u, 5u,
        };
        auto built = MeshBuilder().SetPositions(positions).SetIndices(indices).Build();
        EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
        return std::get<MeshGeometryData>(std::move(built));
    }

    MeshGeometryData BuildPbrTopQuad(float minX, float maxX, float y, float minZ, float maxZ)
    {
        const std::array<Vector3, 4> positions = {
            Vector3{minX, y, minZ},
            Vector3{minX, y, maxZ},
            Vector3{maxX, y, minZ},
            Vector3{maxX, y, maxZ},
        };
        const std::array<Vector3, 4> normals = {
            Vector3{0.f, 1.f, 0.f},
            Vector3{0.f, 1.f, 0.f},
            Vector3{0.f, 1.f, 0.f},
            Vector3{0.f, 1.f, 0.f},
        };
        const std::array<Vector4, 4> tangents = {
            Vector4{1.f, 0.f, 0.f, 1.f},
            Vector4{1.f, 0.f, 0.f, 1.f},
            Vector4{1.f, 0.f, 0.f, 1.f},
            Vector4{1.f, 0.f, 0.f, 1.f},
        };
        const std::array<Vector2, 4> uvs = {
            Vector2{0.f, 0.f},
            Vector2{0.f, 1.f},
            Vector2{1.f, 0.f},
            Vector2{1.f, 1.f},
        };
        const std::array<uint16_t, 6> indices = {0u, 1u, 2u, 2u, 1u, 3u};
        auto built = MeshBuilder().SetPositions(positions).SetNormals(normals).SetTangents(tangents).SetUV0(uvs).SetIndices(indices).Build();
        EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
        return std::get<MeshGeometryData>(std::move(built));
    }

    bool CompileProfiledTechnique(ShaderFileSystem          &files,
                                  const GlobalVariantLayout &layout,
                                  API                        backend,
                                  const char                *shaderPath,
                                  const char                *fsEntry,
                                  VertexSemanticMask         mask,
                                  ScenePipelineProfile       profile,
                                  RenderTechniqueData       &outProgram,
                                  ShaderVariant             &outPipelineValues)
    {
        outPipelineValues = {};
        AppendPipelineProfileVariants(profile, layout, outPipelineValues);

        const ShaderTarget  target = BackendShaderTarget(backend);
        ShaderResolver      resolver(nullptr, nullptr, files, 0, 0);
        ShaderVariantSchema schema;
        uint64_t            schemaFp = 0u;
        std::string         err;
        if (!resolver.ResolveSchema(shaderPath, static_cast<uint32_t>(target), schema, schemaFp, &err)) {
            ADD_FAILURE() << shaderPath << ": " << err;
            return false;
        }
        schema = SelectVariantDomain(schema, false);

        ShaderVariantInputs inputs{};
        inputs.global         = &layout;
        inputs.schema         = &schema;
        inputs.vertexMask     = mask;
        inputs.pipelineValues = &outPipelineValues;
        ShaderVariantInfo variantInfo{};
        if (!BuildShaderVariant(inputs, variantInfo, &err)) {
            ADD_FAILURE() << shaderPath << ": " << err;
            return false;
        }

        ShaderTechniqueVariant selected{};
        selected.macros         = std::move(variantInfo.values);
        selected.vertexFeatures = mask;
        selected.variantHash    = variantInfo.variantHash;
        selected.dump           = selected.macros.ToString();
        selected.schema         = MergeVariantSchemas(schema, &layout.schema);

        ShaderTechnique srcTech{.vertex = {shaderPath, "VSMain"}, .fragment = {shaderPath, fsEntry}};
        auto            compiled = CompileShaderTechnique(files, backend, srcTech, nullptr, &selected);
        if (const auto *error = std::get_if<RendererError>(&compiled)) {
            ADD_FAILURE() << shaderPath << ": " << error->message;
            return false;
        }
        outProgram = std::get<RenderTechniqueData>(std::move(compiled));
        return true;
    }

    RenderMaterialData BuildProfiledLitMaterial(ShaderFileSystem          &files,
                                                const GlobalVariantLayout &layout,
                                                API                        backend,
                                                ScenePipelineProfile       profile,
                                                const Vector4             &tint,
                                                const Vector4             &surface,
                                                VertexSemanticMask         mask)
    {
        RenderMaterialData mat{};

        // 1. Opaque Lit technique compiled for the active profile.
        {
            RenderMaterialTechnique tech{};
            tech.tag = Name("opaque");
            ShaderVariant pipelineValues;
            if (!CompileProfiledTechnique(files, layout, backend, "aurora/materials/Lit.slang", "FSMain", mask, profile, tech.program,
                                          pipelineValues)) {
                return mat;
            }
            if (profile == ScenePipelineProfile::MOBILE) {
                for (const char *giName : {"gSceneGi", "gGiIrradiance", "gGiDistance", "gGiVctVolume", "gGiSampler"}) {
                    const bool hasGi =
                        std::ranges::any_of(tech.program.reflection.resources, [giName](const ShaderResource &r) { return r.name == giName; });
                    EXPECT_FALSE(hasGi) << "Mobile Lit shader must strip " << giName;
                }
            }
            tech.program.cullMode         = CullModeFlagBits::NONE;
            tech.program.depth            = {true, true, CompareOp::LESS_OR_EQUAL};
            tech.program.parameterAliases = {{"tint", "gMaterial.tint"}, {"surface", "gMaterial.surface"}};
            tech.parameters.set           = 2u;
            tech.parameters.values        = {
                {Name("tint"), MakeShaderData(tint)},
                {Name("surface"), MakeShaderData(surface)},
            };
            tech.variants.push_back({tech.program, pipelineValues, false, mask.mask});
            std::string schemaErr;
            EXPECT_TRUE(BuildMaterialSchema(tech.program.reflection, tech.program.variantSchema, mat.schema, schemaErr)) << schemaErr;
            mat.techniques.push_back(std::move(tech));
        }

        // 2. Shadow caster technique compiled with matching pipelineValues.
        {
            RenderMaterialTechnique shadowTech{};
            shadowTech.tag = Name("shadow");
            ShaderVariant pipelineValues;
            if (!CompileProfiledTechnique(files, layout, backend, "aurora/materials/Shadow.slang", "FSMain", mask, profile, shadowTech.program,
                                          pipelineValues)) {
                return mat;
            }
            shadowTech.program.cullMode = CullModeFlagBits::NONE;
            shadowTech.program.depth    = {true, true, CompareOp::LESS_OR_EQUAL};
            shadowTech.parameters.set   = 2u;
            shadowTech.variants.push_back({shadowTech.program, pipelineValues, false, mask.mask});
            mat.techniques.push_back(std::move(shadowTech));
        }

        return mat;
    }

    RenderMaterialData BuildProfiledLitPbrMaterial(ShaderFileSystem          &files,
                                                   const GlobalVariantLayout &layout,
                                                   API                        backend,
                                                   ScenePipelineProfile       profile,
                                                   const Vector4             &baseColor,
                                                   VertexSemanticMask         mask)
    {
        RenderMaterialData      mat{};
        RenderMaterialTechnique tech{};
        tech.tag = Name("opaque");
        ShaderVariant pipelineValues;
        if (!CompileProfiledTechnique(files, layout, backend, "aurora/materials/LitPbr.slang", "FSMain", mask, profile, tech.program,
                                      pipelineValues)) {
            return mat;
        }
        if (profile == ScenePipelineProfile::MOBILE) {
            for (const char *giName : {"gSceneGi", "gGiIrradiance", "gGiDistance", "gGiVctVolume", "gGiSampler"}) {
                const bool hasGi =
                    std::ranges::any_of(tech.program.reflection.resources, [giName](const ShaderResource &r) { return r.name == giName; });
                EXPECT_FALSE(hasGi) << "Mobile LitPbr shader must strip " << giName;
            }
        }
        tech.program.cullMode  = CullModeFlagBits::NONE;
        tech.program.depth     = {true, true, CompareOp::LESS_OR_EQUAL};
        tech.parameters.set    = 2u;
        tech.parameters.values = {
            {Name("gPbrMaterial.baseColorFactor"), MakeShaderData(baseColor)},
            {Name("gPbrMaterial.surfaceFactors"), MakeShaderData(Vector4{0.6f, 0.0f, 1.0f, 1.0f})},
            {Name("gPbrMaterial.emissiveFactor"), MakeShaderData(Vector4{0.f, 0.f, 0.f, 0.f})},
            {Name("gPbrMaterial.uvAndDetail"), MakeShaderData(Vector4{1.f, 1.f, 0.f, 0.f})},
            {Name("gPbrMaterial.mapFlags"), MakeShaderData(Vector4{0.f, 0.f, 0.f, 0.f})},
        };
        Sampler::Descriptor smp{};
        smp.minFilter = smp.magFilter = Filter::LINEAR;
        smp.addressModeU = smp.addressModeV = smp.addressModeW = WrapMode::REPEAT;
        tech.parameters.samplers                               = {{Name("gPbrSampler"), smp}};
        tech.variants.push_back({tech.program, pipelineValues, false, mask.mask});
        std::string schemaErr;
        EXPECT_TRUE(BuildMaterialSchema(tech.program.reflection, tech.program.variantSchema, mat.schema, schemaErr)) << schemaErr;
        mat.techniques.push_back(std::move(tech));
        return mat;
    }

    struct LiveGpuHarness {
        ScopedSlangCompiler                compiler;
        std::unique_ptr<IRendererProvider> provider;
        std::unique_ptr<IRenderer>         renderer;
        std::vector<RendererEvent>         events;
        uint64_t                           nextSeq = 1u;

        bool Init(GpuBackendMode mode, ScenePipelineProfile profile, bool enableProfiling, std::string &skipReason)
        {
            RendererInitInfo init{};
            init.backend             = BackendApi(mode);
            init.pipelineProfile     = profile;
            init.inflightFrames      = 2u;
            init.maxPendingPackets   = 4u;
            init.prepareWorkers      = 2u;
            init.encodeWorkers       = 2u;
            init.resourceDescriptors = 4096u;
            init.samplerDescriptors  = 256u;
            init.descriptorSets      = 1024u;
            init.enableValidation    = true;
            init.gpuProfiling        = enableProfiling;
            if (mode == GpuBackendMode::VULKAN) {
                init.vulkan.dynamicRendering = true;
            }

            provider = CreateRendererProvider();
            if (!provider) {
                skipReason = "Renderer provider unavailable";
                return false;
            }
            auto created = provider->Create(init);
            if (const auto *err = std::get_if<RendererError>(&created)) {
                skipReason = std::string(BackendName(mode)) + " unavailable: " + err->message;
                provider.reset();
                return false;
            }
            renderer = std::move(std::get<std::unique_ptr<IRenderer>>(created));
            return renderer != nullptr;
        }

        void DrainEvents()
        {
            std::array<RendererEvent, 16> batch;
            while (const size_t n = renderer->PollEvents(batch)) {
                for (size_t i = 0; i < n; ++i) {
                    events.push_back(std::move(batch[i]));
                }
            }
        }

        uint64_t SubmitAndWait(std::unique_ptr<FramePacket> pkt, std::chrono::milliseconds timeout = std::chrono::milliseconds(30000))
        {
            const uint64_t targetSeq = pkt->sequence;
            const auto     deadline  = std::chrono::steady_clock::now() + timeout;
            while (pkt) {
                const auto res = renderer->TrySubmit(pkt);
                if (res.status == PacketSubmitStatus::ACCEPTED) {
                    break;
                }
                if (res.status == PacketSubmitStatus::REJECTED) {
                    ADD_FAILURE() << "Frame " << targetSeq << " rejected: " << res.error.message;
                    return 0u;
                }
                if (std::chrono::steady_clock::now() >= deadline) {
                    ADD_FAILURE() << "Timed out submitting frame " << targetSeq;
                    return 0u;
                }
                DrainEvents();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }

            while (std::chrono::steady_clock::now() < deadline) {
                DrainEvents();
                for (const auto &ev : events) {
                    if (const auto *fail = std::get_if<RendererFailure>(&ev); fail && fail->packetSequence == targetSeq) {
                        ADD_FAILURE() << "Frame " << targetSeq << " failed: " << fail->error.message;
                        return 0u;
                    }
                    if (const auto *done = std::get_if<FrameCompleted>(&ev); done && done->sequence == targetSeq) {
                        return targetSeq;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            ADD_FAILURE() << "Timed out waiting for frame " << targetSeq;
            return 0u;
        }

        const ViewportReadback *FindReadback(uint64_t seq, ViewportId vp) const
        {
            for (const auto &ev : events) {
                if (const auto *rb = std::get_if<ViewportReadback>(&ev); rb && rb->sequence == seq && rb->viewport == vp) {
                    return rb;
                }
            }
            return nullptr;
        }

        const FrameCompleted *FindCompleted(uint64_t seq) const
        {
            for (const auto &ev : events) {
                if (const auto *done = std::get_if<FrameCompleted>(&ev); done && done->sequence == seq) {
                    return done;
                }
            }
            return nullptr;
        }

        void Shutdown()
        {
            if (renderer) {
                renderer->RequestShutdown();
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
                while (renderer->GetState() != RendererState::STOPPED && std::chrono::steady_clock::now() < deadline) {
                    DrainEvents();
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                EXPECT_EQ(renderer->GetState(), RendererState::STOPPED);
                for (const auto &ev : events) {
                    if (const auto *fail = std::get_if<RendererFailure>(&ev)) {
                        ADD_FAILURE() << "Unexpected RendererFailure on seq " << fail->packetSequence << ": " << fail->error.message;
                    }
                }
                renderer.reset();
            }
            provider.reset();
        }

        ~LiveGpuHarness()
        {
            Shutdown();
        }
    };

    class PipelinePcMobileSplitGpuBlindTest : public testing::TestWithParam<GpuBackendMode> {};

} // namespace

TEST_P(PipelinePcMobileSplitGpuBlindTest, NativeBackendSupportsR11G11B10MatchesDeviceFormatFeatures)
{
    Instance::Descriptor desc{};
    desc.appName          = "PcMobileSplitGpuBlindTest";
    desc.engineName       = "SkyEngine";
    desc.enableDebugLayer = true;
    desc.api              = BackendApi(GetParam());

    auto acquired = Instance::Get()->Acquire(desc);
    if (const auto *err = std::get_if<GpuError>(&acquired)) {
        Instance::Destroy();
        GTEST_SKIP() << BackendName(GetParam()) << " unavailable (code=" << static_cast<uint32_t>(err->code) << ", native=" << err->nativeCode << ")";
    }

    struct ScopedInstanceCleanup {
        std::unique_ptr<IRenderBackend>          backend;
        std::unique_ptr<Instance::DeviceSession> session;
        ~ScopedInstanceCleanup()
        {
            backend.reset();
            session.reset();
            Instance::Destroy();
        }
    } guard{{}, std::move(std::get<std::unique_ptr<Instance::DeviceSession>>(acquired))};

    Device *device = guard.session->GetDevice();
    ASSERT_NE(device, nullptr);

    auto backendRes = device->CreateRenderBackend({});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(backendRes)) << std::get<FrameError>(backendRes).message;
    guard.backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(backendRes));
    ASSERT_NE(guard.backend, nullptr);

    const PixelFormatFeatureFlags deviceFlags  = device->GetFormatFeatureFlags(PixelFormat::R11G11B10_UFLOAT);
    const PixelFormatFeatureFlags backendFlags = guard.backend->GetFormatFeatureFlags(PixelFormat::R11G11B10_UFLOAT);
    EXPECT_EQ(deviceFlags, backendFlags);

    const PixelFormatFeatureFlags required = PixelFormatFeatureFlagBit::COLOR | PixelFormatFeatureFlagBit::BLEND | PixelFormatFeatureFlagBit::SAMPLE |
                                             PixelFormatFeatureFlagBit::SAMPLE_FILTER;
    const bool expectedSupported = (deviceFlags & required) == required;
    EXPECT_EQ(guard.backend->GetCapabilities().supportsR11G11B10ColorTarget, expectedSupported);
}

TEST_P(PipelinePcMobileSplitGpuBlindTest, SharedHdrForwardPbrSceneWithShadowsAndBloomRendersCleanlyOnMobileAndDesktop)
{
    const auto files = TestShaderSources();
    ASSERT_NE(files, nullptr);

    GlobalVariantLayout layout;
    std::string         layoutErr;
    ASSERT_TRUE(layout.Load(*files, "aurora/config/pipeline_variants.json", &layoutErr)) << layoutErr;

    for (const ScenePipelineProfile profile : {ScenePipelineProfile::MOBILE, ScenePipelineProfile::DESKTOP}) {
        SCOPED_TRACE(profile == ScenePipelineProfile::MOBILE ? "MOBILE" : "DESKTOP");

        LiveGpuHarness harness;
        std::string    skipReason;
        if (!harness.Init(GetParam(), profile, true, skipReason)) {
            GTEST_SKIP() << skipReason;
        }

        const auto info = harness.renderer->GetInfo();
        EXPECT_EQ(info.pipelineProfile, profile);

        auto host = harness.renderer->GetResourceHost();
        ASSERT_NE(host, nullptr);

        // Ground receiver slab at y=0 plus elevated left-side shadow blocker at y=3.
        const auto groundGeo  = BuildHorizontalBox(-6.f, 6.f, -0.05f, 0.f, -6.f, 6.f);
        const auto blockerGeo = BuildHorizontalBox(-4.f, -0.5f, 2.95f, 3.f, -1.5f, 1.5f);
        const auto pbrPadGeo  = BuildPbrTopQuad(1.f, 3.5f, 0.02f, -1.2f, 1.2f);

        const Uuid groundMeshId  = Uuid::Create();
        const Uuid blockerMeshId = Uuid::Create();
        const Uuid pbrMeshId     = Uuid::Create();
        const Uuid litMatId      = Uuid::Create();
        const Uuid pbrMatId      = Uuid::Create();

        const RenderMesh groundMesh  = host->CreateMeshWithMetadata(groundGeo, groundMeshId, 1u, 1u);
        const RenderMesh blockerMesh = host->CreateMeshWithMetadata(blockerGeo, blockerMeshId, 1u, 1u);
        const RenderMesh pbrMesh     = host->CreateMeshWithMetadata(pbrPadGeo, pbrMeshId, 1u, 1u);

        auto litData = BuildProfiledLitMaterial(*files, layout, info.backend, profile, Vector4{0.85f, 0.78f, 0.68f, 1.f},
                                                Vector4{0.65f, 0.f, 0.f, 0.f}, groundGeo.semanticMask);
        auto pbrData = BuildProfiledLitPbrMaterial(*files, layout, info.backend, profile, Vector4{0.9f, 0.65f, 0.35f, 1.f}, pbrPadGeo.semanticMask);

        const RenderMaterial litMat = host->CreateMaterialWithData(std::make_shared<const RenderMaterialData>(std::move(litData)), litMatId, 1u, 1u);
        const RenderMaterial pbrMat = host->CreateMaterialWithData(std::make_shared<const RenderMaterialData>(std::move(pbrData)), pbrMatId, 1u, 1u);
        const RenderMaterialInstance litInst = litMat.GetDefaultInstance();
        const RenderMaterialInstance pbrInst = pbrMat.GetDefaultInstance();
        ASSERT_TRUE(groundMesh.IsValid() && blockerMesh.IsValid() && pbrMesh.IsValid());
        ASSERT_TRUE(litMat.IsValid() && pbrMat.IsValid() && litInst.IsValid() && pbrInst.IsValid());

        constexpr SceneId    kScene{0u, 1u};
        constexpr ViewportId kVp{0u, 1u};
        constexpr ViewId     kView{0u, 1u};
        constexpr uint32_t   kW = 128u;
        constexpr uint32_t   kH = 128u;

        ViewDesc vd{};
        vd.scene          = kScene;
        vd.output         = kVp;
        vd.cameraPosition = {0.f, 8.f, 10.f};
        vd.view           = MakeLookAtView(vd.cameraPosition, {0.f, 0.f, 0.f});
        vd.projection     = MakePerspectiveStandard(1.0472f, 1.f, 0.25f, 200.f);
        vd.depthMode      = RenderDepthMode::FORWARD;

        CreateRenderEntity groundEnt{};
        groundEnt.id   = {kScene, {1u, 1u}};
        groundEnt.mesh = RenderMeshDesc{
            .mesh           = {{groundMeshId, 1u, 1u}, 1u},
            .material       = {{litMatId, 1u, 1u}, 1u},
            .castShadow     = false,
            .receiveShadow  = true,
            .meshHandle     = groundMesh.GetHandle(),
            .materialHandle = litInst.GetHandle(),
        };

        CreateRenderEntity blockerEnt{};
        blockerEnt.id   = {kScene, {2u, 1u}};
        blockerEnt.mesh = RenderMeshDesc{
            .mesh           = {{blockerMeshId, 1u, 1u}, 1u},
            .material       = {{litMatId, 1u, 1u}, 1u},
            .castShadow     = true,
            .receiveShadow  = false,
            .meshHandle     = blockerMesh.GetHandle(),
            .materialHandle = litInst.GetHandle(),
        };

        CreateRenderEntity pbrEnt{};
        pbrEnt.id   = {kScene, {3u, 1u}};
        pbrEnt.mesh = RenderMeshDesc{
            .mesh           = {{pbrMeshId, 1u, 1u}, 1u},
            .material       = {{pbrMatId, 1u, 1u}, 1u},
            .castShadow     = false,
            .receiveShadow  = true,
            .meshHandle     = pbrMesh.GetHandle(),
            .materialHandle = pbrInst.GetHandle(),
        };

        RenderLightDesc sun{};
        sun.kind               = RenderLightKind::DIRECTIONAL;
        sun.color              = {1.f, 0.96f, 0.9f};
        sun.intensity          = 4.5f;
        sun.direction          = {0.f, -1.f, 0.f};
        sun.castShadow         = true;
        sun.shadowDistance     = 80.f;
        sun.shadowCascadeCount = 4u;
        sun.shadowResolution   = 2048u;

        // Shared scene enables GI, GTAO, SSR, depth prepass, and anamorphic bloom.
        SceneViewSettings vs{};
        vs.hdr                   = 1u;
        vs.exposureMode          = RenderExposureMode::RELATIVE_STOPS;
        vs.exposure              = 0.f;
        vs.environmentEnabled    = 0u;
        vs.gi.enabled            = 1u;
        vs.gi.method             = SceneGiMethod::PROBES;
        vs.gi.countX             = 2u;
        vs.gi.countY             = 2u;
        vs.gi.countZ             = 2u;
        vs.gi.raysPerProbe       = 64u;
        vs.gi.probesPerFrame     = 8u;
        vs.bloom.enabled         = true;
        vs.bloom.threshold       = 0.8f;
        vs.bloom.intensity       = 0.5f;
        vs.bloom.scatter         = 0.7f;
        vs.bloom.anamorphicRatio = 0.5f;

        ScenePostProcessSettings pp{};
        pp.gtao.enabled = true;
        pp.ssr.enabled  = true;

        auto p      = std::make_unique<FramePacket>();
        p->sequence = harness.nextSeq++;
        p->commands = {
            CreateScene{kScene, {}},
            CreateViewport{kVp, {ViewportKind::OFFSCREEN, {kW, kH}, PixelFormat::RGBA8_UNORM, 0u}},
            CreateView{kView, vd},
            groundEnt,
            blockerEnt,
            pbrEnt,
            CreateRenderEntity{{kScene, {4u, 1u}}, RenderIdentityMatrix(), {}, std::nullopt, nullptr, sun},
        };

        SceneRenderPipelineConfig pipeCfg{};
        pipeCfg.profile            = profile;
        pipeCfg.enableDepthPrepass = true;
        const auto regErr          = RegisterScenePass(*p, RenderFeatureId{63u, 1u}, ShaderResources{.sources = files}, pipeCfg);
        ASSERT_FALSE(regErr.has_value()) << regErr->message;
        p->extensions.push_back(SceneViewInput(Name("aurora.scene"), kVp, vs));
        p->extensions.push_back(ScenePostProcessInput(Name("aurora.scene"), kVp, pp));
        p->readbacks.push_back(kVp);

        const uint64_t seq = harness.SubmitAndWait(std::move(p));
        ASSERT_NE(seq, 0u);

        const auto *rb = harness.FindReadback(seq, kVp);
        ASSERT_NE(rb, nullptr);
        ASSERT_EQ(rb->bytes.size(), static_cast<size_t>(kW) * kH * 4u);

        // Verify sunlit right patch (LitPbr on ground around x=81, y=64) is brightly lit and shadowed left ground (x=46, y=64) is darker.
        const Rgba8Pixel shadowedPx = SamplePixel(*rb, 46u, 64u);
        const Rgba8Pixel sunlitPx   = SamplePixel(*rb, 81u, 64u);
        const uint32_t   shadowLuma = PixelLuma(shadowedPx);
        const uint32_t   sunlitLuma = PixelLuma(sunlitPx);
        EXPECT_GT(sunlitLuma, 60u) << "sunlit rgb=(" << int(sunlitPx.r) << "," << int(sunlitPx.g) << "," << int(sunlitPx.b) << ")";
        EXPECT_GT(sunlitLuma, shadowLuma + 20u) << "sunlit=" << sunlitLuma << " shadow=" << shadowLuma;

        // Verify GPU profile pass gating matches Desktop vs Mobile contracts when GPU profiling is available.
        const auto *completed = harness.FindCompleted(seq);
        ASSERT_NE(completed, nullptr);
        if (const auto *prof = std::get_if<FrameGpuProfile>(&completed->gpuProfile)) {
            bool sawShadow     = false;
            bool sawOpaque     = false;
            bool sawBloomPre   = false;
            bool sawAnamorphic = false;
            bool sawToneMap    = false;
            bool sawPrepass    = false;
            bool sawGi         = false;
            bool sawGtao       = false;
            bool sawSsr        = false;
            for (const auto &iv : prof->intervals) {
                const std::string_view label = iv.label;
                if (label == "scene.shadow.csm")
                    sawShadow = true;
                if (label == "scene.opaque")
                    sawOpaque = true;
                if (label == "scene.bloom.prefilter")
                    sawBloomPre = true;
                if (label.starts_with("scene.bloom.anamorphic."))
                    sawAnamorphic = true;
                if (label == "scene.tonemap")
                    sawToneMap = true;
                if (label == "scene.depth.prepass")
                    sawPrepass = true;
                if (label.starts_with("scene.gi.") || label.starts_with("scene.vct."))
                    sawGi = true;
                if (label.starts_with("scene.gtao"))
                    sawGtao = true;
                if (label == "scene.ssr")
                    sawSsr = true;
            }
            EXPECT_TRUE(sawShadow);
            EXPECT_TRUE(sawOpaque);
            EXPECT_TRUE(sawBloomPre);
            EXPECT_TRUE(sawToneMap);
            if (profile == ScenePipelineProfile::MOBILE) {
                EXPECT_FALSE(sawPrepass);
                EXPECT_FALSE(sawGi);
                EXPECT_FALSE(sawGtao);
                EXPECT_FALSE(sawSsr);
                EXPECT_FALSE(sawAnamorphic);
            } else {
                EXPECT_TRUE(sawGi);
                EXPECT_TRUE(sawGtao);
                EXPECT_TRUE(sawSsr);
                EXPECT_TRUE(sawAnamorphic);
            }
        }
    }
}

#if defined(_WIN32)
INSTANTIATE_TEST_SUITE_P(Backends,
                         PipelinePcMobileSplitGpuBlindTest,
                         testing::Values(GpuBackendMode::VULKAN, GpuBackendMode::DX12),
                         [](const testing::TestParamInfo<GpuBackendMode> &info) { return BackendName(info.param); });
#else
INSTANTIATE_TEST_SUITE_P(Backends,
                         PipelinePcMobileSplitGpuBlindTest,
                         testing::Values(GpuBackendMode::VULKAN),
                         [](const testing::TestParamInfo<GpuBackendMode> &info) { return BackendName(info.param); });
#endif
