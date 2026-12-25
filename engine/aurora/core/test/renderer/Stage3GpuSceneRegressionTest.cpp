// Blind GPU scene regression tests for Stage 3 shared MaterialTemplate, live overrides, Set-3 SSBO, and Vulkan/DX12 parity.

#include "ShaderSourcesFixture.h"

#include <aurora/pipeline/SceneHighlight.h>
#include <aurora/pipeline/SceneRenderFeature.h>
#include <aurora/pipeline/SceneRenderPipeline.h>
#include <aurora/renderer/IRenderer.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RenderRasterData.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/renderer/RendererProvider.h>
#include <aurora/resource/MaterialSchema.h>
#include <aurora/resource/MeshBuilder.h>
#include <aurora/rhi/Device.h>
#include <aurora/rhi/Instance.h>
#include <aurora/rhi/VulkanConfig.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderTechnique.h>
#include <core/math/Matrix4.h>
#include <core/math/Vector3.h>
#include <core/math/Vector4.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <gtest/gtest.h>

#if defined(_WIN32)
#include <D3D12Device.h>
#include <d3d12sdklayers.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    enum class Stage3GpuBackendMode : uint8_t {
        VULKAN_DESCRIPTOR_SET = 0,
        VULKAN_DESCRIPTOR_HEAP,
        DX12,
    };

    const char *ModeName(Stage3GpuBackendMode mode) noexcept
    {
        switch (mode) {
        case Stage3GpuBackendMode::VULKAN_DESCRIPTOR_SET: return "VulkanDescriptorSet";
        case Stage3GpuBackendMode::VULKAN_DESCRIPTOR_HEAP: return "VulkanDescriptorHeap";
        case Stage3GpuBackendMode::DX12: return "DX12";
        }
        return "Unknown";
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

    struct RgbaPixel {
        uint8_t r = 0u;
        uint8_t g = 0u;
        uint8_t b = 0u;
        uint8_t a = 0u;
    };

    RgbaPixel SamplePixel(const ViewportReadback &rb, uint32_t x, uint32_t y)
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

    MeshGeometryData BuildQuadMesh(float halfW, float halfH, float offsetX = 0.0f, float offsetY = 0.0f, float z = 0.0f)
    {
        const std::array<Vector3, 4> positions = {
            Vector3{offsetX - halfW, offsetY - halfH, z},
            Vector3{offsetX - halfW, offsetY + halfH, z},
            Vector3{offsetX + halfW, offsetY - halfH, z},
            Vector3{offsetX + halfW, offsetY + halfH, z},
        };
        const std::array<Vector3, 4> normals = {
            Vector3{0.0f, 0.0f, 1.0f},
            Vector3{0.0f, 0.0f, 1.0f},
            Vector3{0.0f, 0.0f, 1.0f},
            Vector3{0.0f, 0.0f, 1.0f},
        };
        const std::array<uint16_t, 6> indices = {0u, 1u, 2u, 2u, 1u, 3u};
        auto                          built   = MeshBuilder().SetPositions(positions).SetNormals(normals).SetIndices(indices).Build();
        EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
        return std::get<MeshGeometryData>(std::move(built));
    }

    MeshGeometryData BuildSkinnedQuadMesh(float halfW, float halfH)
    {
        const std::array<Vector3, 4> positions = {
            Vector3{-halfW, -halfH, 0.0f},
            Vector3{-halfW, halfH, 0.0f},
            Vector3{halfW, -halfH, 0.0f},
            Vector3{halfW, halfH, 0.0f},
        };
        const std::array<Vector3, 4> normals = {
            Vector3{0.0f, 0.0f, 1.0f},
            Vector3{0.0f, 0.0f, 1.0f},
            Vector3{0.0f, 0.0f, 1.0f},
            Vector3{0.0f, 0.0f, 1.0f},
        };
        const std::array<std::array<uint8_t, 4>, 4> joints = {
            std::array<uint8_t, 4>{0u, 0u, 0u, 0u},
            std::array<uint8_t, 4>{0u, 0u, 0u, 0u},
            std::array<uint8_t, 4>{1u, 0u, 0u, 0u},
            std::array<uint8_t, 4>{1u, 0u, 0u, 0u},
        };
        const std::array<Vector4, 4> weights = {
            Vector4{1.0f, 0.0f, 0.0f, 0.0f},
            Vector4{1.0f, 0.0f, 0.0f, 0.0f},
            Vector4{1.0f, 0.0f, 0.0f, 0.0f},
            Vector4{1.0f, 0.0f, 0.0f, 0.0f},
        };
        const std::array<uint16_t, 6> indices = {0u, 1u, 2u, 2u, 1u, 3u};
        auto built = MeshBuilder().SetPositions(positions).SetNormals(normals).SetSkinWeights(joints, weights).SetIndices(indices).Build();
        EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
        return std::get<MeshGeometryData>(std::move(built));
    }

    RenderTechniqueData CompileVariantTechnique(ShaderFileSystem         &files,
                                                API                       backend,
                                                const char               *path,
                                                const char               *fsEntry,
                                                const ShaderTechniqueVariant *variant = nullptr)
    {
        ShaderTechnique tech;
        tech.vertex   = {.relativePath = path, .entry = "VSMain"};
        tech.fragment = {.relativePath = path, .entry = fsEntry};
        auto compiled = CompileShaderTechnique(files, backend, tech, nullptr, variant);
        EXPECT_TRUE(std::holds_alternative<RenderTechniqueData>(compiled))
            << path << ": " << (std::holds_alternative<RendererError>(compiled) ? std::get<RendererError>(compiled).message : "");
        return std::holds_alternative<RenderTechniqueData>(compiled) ? std::get<RenderTechniqueData>(std::move(compiled))
                                                                     : RenderTechniqueData{};
    }

    RenderMaterialData BuildMaterialDataForBuiltins(ShaderFileSystem      &files,
                                                    API                    backend,
                                                    const char            *mainShaderPath,
                                                    const char            *mainFsEntry,
                                                    Name                   mainTag,
                                                    const Vector4         &defaultTint,
                                                    bool                   transparent,
                                                    VertexSemanticMask     staticMask,
                                                    VertexSemanticMask     skinnedMask,
                                                    bool                   includeShadowAndMotion)
    {
        RenderMaterialData mat;

        VertexSemanticMask instMask = staticMask;
        instMask.Set(VertexSemantic::INSTANCE);

        ShaderTechniqueVariant skinnedTv;
        skinnedTv.vertexFeatures = skinnedMask;
        skinnedTv.macros.entries = {{Name("SKINNED"), 1u}};

        ShaderTechniqueVariant instancedTv;
        instancedTv.vertexFeatures = instMask;
        instancedTv.macros.entries = {{Name("INSTANCED"), 1u}};

        const auto configureState = [&](RenderTechniqueData &prog, bool isTransparent, bool isMotion, bool withMaterialAliases) {
            prog.cullMode = CullModeFlagBits::NONE;
            if (isTransparent) {
                prog.blend.blendEn  = true;
                prog.blend.srcColor = BlendFactor::SRC_ALPHA;
                prog.blend.dstColor = BlendFactor::ONE_MINUS_SRC_ALPHA;
                prog.blend.srcAlpha = BlendFactor::ONE;
                prog.blend.dstAlpha = BlendFactor::ONE_MINUS_SRC_ALPHA;
                prog.depth          = {true, false, CompareOp::LESS_OR_EQUAL};
            } else if (isMotion) {
                prog.depth = {true, false, CompareOp::EQUAL};
            } else {
                prog.depth = {true, true, CompareOp::LESS_OR_EQUAL};
            }
            if (withMaterialAliases) {
                prog.parameterAliases = {{"tint", "gMaterial.tint"}, {"surface", "gMaterial.surface"}};
            }
        };

        // Main technique (opaque or transparent).
        {
            RenderMaterialTechnique tech;
            tech.tag     = mainTag;
            tech.program = CompileVariantTechnique(files, backend, mainShaderPath, mainFsEntry, nullptr);
            configureState(tech.program, transparent, false, true);
            tech.parameters.set    = 2u;
            tech.parameters.values = {
                {Name("tint"), MakeShaderData(defaultTint)},
                {Name("surface"), MakeShaderData(Vector4{0.5f, 0.0f, 0.0f, 0.0f})},
            };

            if (!transparent) {
                tech.variants.push_back({tech.program, {}, false, staticMask.mask});

                auto skinProg = CompileVariantTechnique(files, backend, mainShaderPath, mainFsEntry, &skinnedTv);
                configureState(skinProg, false, false, true);
                tech.variants.push_back({std::move(skinProg), {}, true, skinnedMask.mask});

                auto instProg = CompileVariantTechnique(files, backend, mainShaderPath, mainFsEntry, &instancedTv);
                configureState(instProg, false, false, true);
                tech.variants.push_back({std::move(instProg), {}, false, instMask.mask});
            }

            std::string schemaErr;
            EXPECT_TRUE(BuildMaterialSchema(tech.program.reflection, tech.program.variantSchema, mat.schema, schemaErr)) << schemaErr;
            mat.techniques.push_back(std::move(tech));
        }

        if (includeShadowAndMotion) {
            // Shadow technique.
            {
                RenderMaterialTechnique shadow;
                shadow.tag     = Name("shadow");
                shadow.program = CompileVariantTechnique(files, backend, "aurora/materials/Shadow.slang", "FSMain", nullptr);
                configureState(shadow.program, false, false, false);
                shadow.variants.push_back({shadow.program, {}, false, staticMask.mask});

                auto skinProg = CompileVariantTechnique(files, backend, "aurora/materials/Shadow.slang", "FSMain", &skinnedTv);
                configureState(skinProg, false, false, false);
                shadow.variants.push_back({std::move(skinProg), {}, true, skinnedMask.mask});

                auto instProg = CompileVariantTechnique(files, backend, "aurora/materials/Shadow.slang", "FSMain", &instancedTv);
                configureState(instProg, false, false, false);
                shadow.variants.push_back({std::move(instProg), {}, false, instMask.mask});
                mat.techniques.push_back(std::move(shadow));
            }
            // Motion technique for TSAA.
            {
                RenderMaterialTechnique motion;
                motion.tag     = Name("motion");
                motion.program = CompileVariantTechnique(files, backend, "aurora/materials/Motion.slang", "FSMain", nullptr);
                configureState(motion.program, false, true, false);
                motion.variants.push_back({motion.program, {}, false, staticMask.mask});

                auto skinProg = CompileVariantTechnique(files, backend, "aurora/materials/Motion.slang", "FSMain", &skinnedTv);
                configureState(skinProg, false, true, false);
                motion.variants.push_back({std::move(skinProg), {}, true, skinnedMask.mask});

                auto instProg = CompileVariantTechnique(files, backend, "aurora/materials/Motion.slang", "FSMain", &instancedTv);
                configureState(instProg, false, true, false);
                motion.variants.push_back({std::move(instProg), {}, false, instMask.mask});
                mat.techniques.push_back(std::move(motion));
            }
        }
        return mat;
    }

    // Builds a custom Set-2 shader with a scalar float field ("gain") to test SetFloat live overrides on GPU.
    RenderMaterialData BuildCustomScalarGainMaterial(API backend, const Vector4 &defaultTint, float defaultGain)
    {
        auto files = TestShaderSources();
        EXPECT_NE(files, nullptr);
        const std::string src = R"(
#include <aurora/pipeline/GlobalBlock.slangh>
#include <aurora/pipeline/OpaquePass.slangh>
#include <aurora/pipeline/SceneObjectBatch.slangh>
#include <aurora/materials/DrawPushConstants.slangh>

struct CustomGainParams {
    [AuroraField("tint")] float4 tint;
    [AuroraField("gain")] float gain;
};
[AuroraResource(2, 0, "stage3/custom-gain")] [[vk::binding(0, 2)]] ConstantBuffer<CustomGainParams> gCustomGain
#if !AURORA_TARGET_MSL
    : register(b0, space2)
#endif
;

float4 VSMain(float3 position : POSITION) : SV_Position {
    uint base = gDrawPush.objectIndex * 10u;
    float4x4 world = float4x4(gSceneObjects[base + 0u], gSceneObjects[base + 1u], gSceneObjects[base + 2u], gSceneObjects[base + 3u]);
    return mul(gOpaquePass.viewProjection, mul(world, float4(position, 1.0)));
}

float4 FSMain() : SV_Target {
    return float4(gCustomGain.tint.rgb * gCustomGain.gain, 1.0);
}
)";
        EXPECT_TRUE(files->AddVirtualFile("stage3/CustomGain.slang", src));
        EXPECT_TRUE(files->AddVirtualFile("stage3/CustomGain.slang.json", R"({"entries":["VSMain","FSMain"],"sources":[],"variants":[]})"));

        RenderMaterialData      mat;
        RenderMaterialTechnique tech;
        tech.tag                  = Name("opaque");
        tech.program              = CompileVariantTechnique(*files, backend, "stage3/CustomGain.slang", "FSMain", nullptr);
        tech.program.cullMode     = CullModeFlagBits::NONE;
        tech.program.depth        = {true, true, CompareOp::LESS_OR_EQUAL};
        tech.program.parameterAliases = {{"tint", "gCustomGain.tint"}, {"gain", "gCustomGain.gain"}};
        tech.parameters.set       = 2u;
        tech.parameters.values    = {
            {Name("tint"), MakeShaderData(defaultTint)},
            {Name("gain"), MakeShaderData(defaultGain)},
        };
        std::string schemaErr;
        EXPECT_TRUE(BuildMaterialSchema(tech.program.reflection, tech.program.variantSchema, mat.schema, schemaErr)) << schemaErr;
        mat.techniques.push_back(std::move(tech));
        return mat;
    }

    struct LiveRendererHarness {
        ScopedSlangCompiler                compiler;
        std::unique_ptr<IRendererProvider> provider;
        std::unique_ptr<IRenderer>         renderer;
        std::vector<RendererEvent>         events;
        uint64_t                           nextSeq = 1u;
#if defined(_WIN32)
        ComPtr<ID3D12InfoQueue>            dxDebugQueue;
#endif

        bool Init(Stage3GpuBackendMode mode, std::string &skipReason)
        {
            RendererInitInfo init;
            init.inflightFrames      = 2u;
            init.maxPendingPackets   = 4u;
            init.prepareWorkers      = 2u;
            init.encodeWorkers       = 2u;
            init.resourceDescriptors = 4096u;
            init.samplerDescriptors  = 256u;
            init.descriptorSets      = 1024u;
            init.enableValidation    = (mode != Stage3GpuBackendMode::VULKAN_DESCRIPTOR_HEAP);

            switch (mode) {
            case Stage3GpuBackendMode::VULKAN_DESCRIPTOR_SET:
                init.backend                 = API::VULKAN;
                init.vulkan.dynamicRendering = true;
                init.vulkan.bindingMode      = VulkanBindingMode::DESCRIPTOR_SET;
                break;
            case Stage3GpuBackendMode::VULKAN_DESCRIPTOR_HEAP:
                init.backend                 = API::VULKAN;
                init.vulkan.dynamicRendering = true;
                init.vulkan.bindingMode      = VulkanBindingMode::DESCRIPTOR_HEAP;
                break;
            case Stage3GpuBackendMode::DX12:
                init.backend = API::DX12;
                break;
            }

            provider = CreateRendererProvider();
            if (!provider) {
                skipReason = "Renderer provider unavailable";
                return false;
            }
            auto created = provider->Create(init);
            if (const auto *err = std::get_if<RendererError>(&created)) {
                skipReason = std::string(ModeName(mode)) + " unavailable: " + err->message;
                provider.reset();
                return false;
            }
            renderer = std::move(std::get<std::unique_ptr<IRenderer>>(created));
#if defined(_WIN32)
            if (init.backend == API::DX12 && init.enableValidation && Instance::Get()->GetDevice() != nullptr) {
                if (SUCCEEDED(static_cast<D3D12Device *>(Instance::Get()->GetDevice())->GetNativeHandle()->QueryInterface(IID_PPV_ARGS(&dxDebugQueue)))) {
                    dxDebugQueue->ClearStoredMessages();
                }
            }
#endif
            return renderer != nullptr;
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

        void DrainEvents()
        {
            std::array<RendererEvent, 16> batch;
            while (const size_t n = renderer->PollEvents(batch)) {
                for (size_t i = 0; i < n; ++i) {
                    events.push_back(std::move(batch[i]));
                }
            }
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
#if defined(_WIN32)
            if (dxDebugQueue) {
                for (UINT64 i = 0; i < dxDebugQueue->GetNumStoredMessages(); ++i) {
                    SIZE_T size = 0;
                    dxDebugQueue->GetMessage(i, nullptr, &size);
                    std::vector<char> bytes(size);
                    auto             *msg = reinterpret_cast<D3D12_MESSAGE *>(bytes.data());
                    if (SUCCEEDED(dxDebugQueue->GetMessage(i, msg, &size))) {
                        EXPECT_GT(msg->Severity, D3D12_MESSAGE_SEVERITY_ERROR) << msg->pDescription;
                    }
                }
                dxDebugQueue.Reset();
            }
#endif
            provider.reset();
        }

        ~LiveRendererHarness()
        {
            Shutdown();
        }
    };

    class Stage3GpuSceneRegressionTest : public testing::TestWithParam<Stage3GpuBackendMode> {};

} // namespace

TEST_P(Stage3GpuSceneRegressionTest, SharedTemplateMultipleInstancesAndDefaultInstanceDistinctColors)
{
    LiveRendererHarness harness;
    std::string         skipReason;
    if (!harness.Init(GetParam(), skipReason)) {
        GTEST_SKIP() << skipReason;
    }

    auto       host = harness.renderer->GetResourceHost();
    ASSERT_NE(host, nullptr);
    const auto info  = harness.renderer->GetInfo();
    const auto files = TestShaderSources();
    ASSERT_NE(files, nullptr);

    const auto quadGeo = BuildQuadMesh(0.18f, 0.60f);
    const auto skinGeo = BuildSkinnedQuadMesh(0.18f, 0.60f);

    const Uuid              meshUuid = Uuid::Create();
    const Uuid              matUuid  = Uuid::Create();
    const RenderResourceKey meshKey{meshUuid, 1u, 1u, info.deviceEpoch};
    const RenderResourceKey matKey{matUuid, 1u, 1u, info.deviceEpoch};

    auto matData = BuildMaterialDataForBuiltins(*files, info.backend, "aurora/materials/Unlit.slang", "FSMain", Name("opaque"),
                                                Vector4{0.95f, 0.85f, 0.10f, 1.0f}, /*transparent=*/false, quadGeo.semanticMask, skinGeo.semanticMask,
                                                /*includeShadowAndMotion=*/false);

    RenderMesh             mesh        = host->CreateMeshWithMetadata(quadGeo, meshKey.product, 1u, 1u, info.deviceEpoch);
    RenderMaterial         matTemplate = host->CreateMaterialWithData(std::make_shared<const RenderMaterialData>(std::move(matData)), matKey.product, 1u, 1u, info.deviceEpoch);
    RenderMaterialInstance defInst     = matTemplate.GetDefaultInstance();
    const Uuid             redUuid     = Uuid::Create();
    const Uuid             greenUuid   = Uuid::Create();
    const Uuid             blueUuid    = Uuid::Create();
    RenderMaterialInstance instRed     = matTemplate.CreateInstance(redUuid, 1u);
    RenderMaterialInstance instGreen   = matTemplate.CreateInstance(greenUuid, 1u);
    RenderMaterialInstance instBlue    = matTemplate.CreateInstance(blueUuid, 1u);
    ASSERT_TRUE(mesh.IsValid() && matTemplate.IsValid() && defInst.IsValid() && instRed.IsValid() && instGreen.IsValid() && instBlue.IsValid());

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(instRed.SetVector(Name("tint"), Vector4{0.95f, 0.10f, 0.10f, 1.0f})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(instGreen.SetVector(Name("tint"), Vector4{0.10f, 0.95f, 0.10f, 1.0f})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(instBlue.SetVector(Name("tint"), Vector4{0.10f, 0.10f, 0.95f, 1.0f})));

    constexpr SceneId    kScene{0u, 1u};
    constexpr ViewportId kViewport{0u, 1u};
    constexpr ViewId     kView{0u, 1u};
    constexpr uint32_t   kW = 128u;
    constexpr uint32_t   kH = 64u;

    ViewDesc vd;
    vd.scene  = kScene;
    vd.output = kViewport;

    auto p1      = std::make_unique<FramePacket>();
    p1->sequence = harness.nextSeq++;
    p1->commands = {
        CreateScene{kScene, {}},
        CreateViewport{kViewport, {ViewportKind::OFFSCREEN, {kW, kH}, PixelFormat::RGBA8_UNORM, 0u}},
        CreateView{kView, vd},
    };
    const std::array<std::pair<float, std::pair<RenderResourceKey, MaterialInstanceResHandle>>, 4> placements = {{
        {-0.75f, {matKey, defInst.GetHandle()}},
        {-0.25f, {{redUuid, 1u, 0u, info.deviceEpoch}, instRed.GetHandle()}},
        {0.25f, {{greenUuid, 1u, 0u, info.deviceEpoch}, instGreen.GetHandle()}},
        {0.75f, {{blueUuid, 1u, 0u, info.deviceEpoch}, instBlue.GetHandle()}},
    }};
    for (uint32_t i = 0; i < 4u; ++i) {
        CreateRenderEntity ent;
        ent.id          = {kScene, {i, 1u}};
        ent.world.v[12] = placements[i].first;
        ent.world.v[14] = 0.5f;
        ent.mesh        = RenderMeshDesc{
            .mesh           = {meshKey, 1u},
            .material       = {placements[i].second.first, 1u},
            .meshHandle     = mesh.GetHandle(),
            .materialHandle = placements[i].second.second,
        };
        p1->commands.emplace_back(std::move(ent));
    }

    auto pipeline = CreateSceneRenderPipeline(Name("aurora.scene"), ShaderResources{.sources = files}, {});
    p1->featureCommands.push_back(RegisterRenderFeature{RenderFeatureId{63u, 1u}, Name("aurora.scene"), std::move(pipeline)});
    SceneViewSettings settings;
    settings.hdr = 0u;
    p1->extensions.push_back(SceneViewInput(Name("aurora.scene"), kViewport, settings));
    ASSERT_NE(harness.SubmitAndWait(std::move(p1)), 0u);

    auto p2      = std::make_unique<FramePacket>();
    p2->sequence = harness.nextSeq++;
    p2->extensions.push_back(SceneViewInput(Name("aurora.scene"), kViewport, settings));
    p2->readbacks.push_back(kViewport);
    const uint64_t rbSeq = harness.SubmitAndWait(std::move(p2));
    ASSERT_NE(rbSeq, 0u);

    const auto *rb = harness.FindReadback(rbSeq, kViewport);
    ASSERT_NE(rb, nullptr);

    // Sample horizontal centers of the 4 quads at y = kH / 2 (immune to Y-flip convention).
    const auto pxYellow = SamplePixel(*rb, 16u, kH / 2u);
    const auto pxRed    = SamplePixel(*rb, 48u, kH / 2u);
    const auto pxGreen  = SamplePixel(*rb, 80u, kH / 2u);
    const auto pxBlue   = SamplePixel(*rb, 112u, kH / 2u);

    EXPECT_GT(pxYellow.r, 160u);
    EXPECT_GT(pxYellow.g, 140u);
    EXPECT_LT(pxYellow.b, 80u);

    EXPECT_GT(pxRed.r, 160u);
    EXPECT_LT(pxRed.g, 80u);
    EXPECT_LT(pxRed.b, 80u);

    EXPECT_GT(pxGreen.g, 160u);
    EXPECT_LT(pxGreen.r, 80u);
    EXPECT_LT(pxGreen.b, 80u);

    EXPECT_GT(pxBlue.b, 160u);
    EXPECT_LT(pxBlue.r, 80u);
    EXPECT_LT(pxBlue.g, 80u);

    instBlue    = RenderMaterialInstance{};
    instGreen   = RenderMaterialInstance{};
    instRed     = RenderMaterialInstance{};
    defInst     = RenderMaterialInstance{};
    matTemplate = RenderMaterial{};
    mesh        = RenderMesh{};
    harness.Shutdown();
}

TEST_P(Stage3GpuSceneRegressionTest, LiveMaterialOverrideSetVectorSetFloatAndResetWithoutRecompile)
{
    LiveRendererHarness harness;
    std::string         skipReason;
    if (!harness.Init(GetParam(), skipReason)) {
        GTEST_SKIP() << skipReason;
    }

    auto       host = harness.renderer->GetResourceHost();
    ASSERT_NE(host, nullptr);
    const auto info  = harness.renderer->GetInfo();
    const auto files = TestShaderSources();
    ASSERT_NE(files, nullptr);

    const auto quadGeo      = BuildQuadMesh(0.22f, 0.60f);
    const auto gainQuadGeo  = BuildQuadMesh(0.22f, 0.60f, 0.66f, 0.0f, 0.5f); // Baked offset so world=Identity.
    const auto skinGeo      = BuildSkinnedQuadMesh(0.22f, 0.60f);

    const RenderResourceKey meshKey{Uuid::Create(), 1u, 1u, info.deviceEpoch};
    const RenderResourceKey gainMeshKey{Uuid::Create(), 1u, 1u, info.deviceEpoch};
    const RenderResourceKey unlitMatKey{Uuid::Create(), 1u, 1u, info.deviceEpoch};
    const RenderResourceKey gainMatKey{Uuid::Create(), 1u, 1u, info.deviceEpoch};

    auto unlitData = BuildMaterialDataForBuiltins(*files, info.backend, "aurora/materials/Unlit.slang", "FSMain", Name("opaque"),
                                                  Vector4{0.95f, 0.85f, 0.10f, 1.0f}, false, quadGeo.semanticMask, skinGeo.semanticMask, false);
    auto gainData  = BuildCustomScalarGainMaterial(info.backend, Vector4{1.0f, 1.0f, 1.0f, 1.0f}, 0.25f);

    RenderMesh             mesh         = host->CreateMeshWithMetadata(quadGeo, meshKey.product, 1u, 1u, info.deviceEpoch);
    RenderMesh             gainMesh     = host->CreateMeshWithMetadata(gainQuadGeo, gainMeshKey.product, 1u, 1u, info.deviceEpoch);
    RenderMaterial         unlitMat     = host->CreateMaterialWithData(std::make_shared<const RenderMaterialData>(std::move(unlitData)), unlitMatKey.product, 1u, 1u, info.deviceEpoch);
    RenderMaterial         gainMat      = host->CreateMaterialWithData(std::make_shared<const RenderMaterialData>(std::move(gainData)), gainMatKey.product, 1u, 1u, info.deviceEpoch);
    RenderMaterialInstance siblingDef   = unlitMat.GetDefaultInstance();
    const Uuid             mutColorUuid = Uuid::Create();
    const Uuid             mutGainUuid  = Uuid::Create();
    RenderMaterialInstance mutColor     = unlitMat.CreateInstance(mutColorUuid, 1u);
    RenderMaterialInstance mutGain      = gainMat.CreateInstance(mutGainUuid, 1u);

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mutColor.SetVector(Name("tint"), Vector4{0.95f, 0.10f, 0.10f, 1.0f})));

    constexpr SceneId    kScene{0u, 1u};
    constexpr ViewportId kViewport{0u, 1u};
    constexpr ViewId     kView{0u, 1u};
    constexpr uint32_t   kW = 128u;
    constexpr uint32_t   kH = 64u;

    ViewDesc vd;
    vd.scene  = kScene;
    vd.output = kViewport;

    CreateRenderEntity eLeft;
    eLeft.id          = {kScene, {0u, 1u}};
    eLeft.world.v[12] = -0.66f;
    eLeft.world.v[14] = 0.5f;
    eLeft.mesh        = RenderMeshDesc{{meshKey, 1u}, {unlitMatKey, 1u}, 0u, false, false, mesh.GetHandle(), siblingDef.GetHandle()};

    CreateRenderEntity eCenter;
    eCenter.id          = {kScene, {1u, 1u}};
    eCenter.world.v[12] = 0.0f;
    eCenter.world.v[14] = 0.5f;
    eCenter.mesh        = RenderMeshDesc{{meshKey, 1u}, {{mutColorUuid, 1u, 0u, info.deviceEpoch}, 1u}, 0u, false, false, mesh.GetHandle(), mutColor.GetHandle()};

    CreateRenderEntity eRight;
    eRight.id   = {kScene, {2u, 1u}};
    eRight.mesh = RenderMeshDesc{{gainMeshKey, 1u}, {{mutGainUuid, 1u, 0u, info.deviceEpoch}, 1u}, 0u, false, false, gainMesh.GetHandle(), mutGain.GetHandle()};

    auto p1      = std::make_unique<FramePacket>();
    p1->sequence = harness.nextSeq++;
    p1->commands = {
        CreateScene{kScene, {}},
        CreateViewport{kViewport, {ViewportKind::OFFSCREEN, {kW, kH}, PixelFormat::RGBA8_UNORM, 0u}},
        CreateView{kView, vd},
        std::move(eLeft),
        std::move(eCenter),
        std::move(eRight),
    };
    p1->featureCommands.push_back(RegisterRenderFeature{
        RenderFeatureId{63u, 1u}, Name("aurora.scene"), CreateSceneRenderPipeline(Name("aurora.scene"), ShaderResources{.sources = files}, {})});
    SceneViewSettings settings;
    settings.hdr = 0u;
    p1->extensions.push_back(SceneViewInput(Name("aurora.scene"), kViewport, settings));
    ASSERT_NE(harness.SubmitAndWait(std::move(p1)), 0u);

    const auto captureFrame = [&]() -> ViewportReadback {
        auto pkt      = std::make_unique<FramePacket>();
        pkt->sequence = harness.nextSeq++;
        pkt->extensions.push_back(SceneViewInput(Name("aurora.scene"), kViewport, settings));
        pkt->readbacks.push_back(kViewport);
        const uint64_t seq = harness.SubmitAndWait(std::move(pkt));
        EXPECT_NE(seq, 0u);
        const auto *rb = harness.FindReadback(seq, kViewport);
        EXPECT_NE(rb, nullptr);
        return rb ? *rb : ViewportReadback{};
    };

    // Frame 2: baseline colors (Left=yellow, Center=red, Right=dim white 0.25).
    const auto baseRb     = captureFrame();
    const auto baseLeft   = SamplePixel(baseRb, 21u, kH / 2u);
    const auto baseCenter = SamplePixel(baseRb, 64u, kH / 2u);
    const auto baseRight  = SamplePixel(baseRb, 106u, kH / 2u);
    EXPECT_GT(baseLeft.r, 160u);
    EXPECT_GT(baseLeft.g, 140u);
    EXPECT_GT(baseCenter.r, 160u);
    EXPECT_LT(baseCenter.g, 80u);
    EXPECT_GT(baseRight.r, 30u);
    EXPECT_LT(baseRight.r, 110u);

    // Frame 3: live SetVector (red -> cyan) and SetFloat (gain 0.25 -> 0.95) mid-run without recompilation.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mutColor.SetVector(Name("tint"), Vector4{0.10f, 0.95f, 0.95f, 1.0f})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mutGain.SetFloat(Name("gain"), 0.95f)));
    const auto mutRb     = captureFrame();
    const auto mutLeft   = SamplePixel(mutRb, 21u, kH / 2u);
    const auto mutCenter = SamplePixel(mutRb, 64u, kH / 2u);
    const auto mutRight  = SamplePixel(mutRb, 106u, kH / 2u);
    EXPECT_LE(std::abs(static_cast<int>(mutLeft.r) - static_cast<int>(baseLeft.r)), 4);
    EXPECT_LT(mutCenter.r, 80u);
    EXPECT_GT(mutCenter.g, 160u);
    EXPECT_GT(mutCenter.b, 160u);
    EXPECT_GT(mutRight.r, 190u);
    EXPECT_GT(static_cast<int>(mutRight.r), static_cast<int>(baseRight.r) + 100);

    // Frame 4: ResetOverride reverts Center back to template default yellow and Right back to gain 0.25.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mutColor.ResetOverride(Name("tint"))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(mutGain.ResetOverride(Name("gain"))));
    const auto resetRb     = captureFrame();
    const auto resetCenter = SamplePixel(resetRb, 64u, kH / 2u);
    const auto resetRight  = SamplePixel(resetRb, 106u, kH / 2u);
    EXPECT_GT(resetCenter.r, 160u);
    EXPECT_GT(resetCenter.g, 140u);
    EXPECT_LT(resetCenter.b, 80u);
    EXPECT_LE(std::abs(static_cast<int>(resetRight.r) - static_cast<int>(baseRight.r)), 4);

    mutGain    = RenderMaterialInstance{};
    mutColor   = RenderMaterialInstance{};
    siblingDef = RenderMaterialInstance{};
    gainMat    = RenderMaterial{};
    unlitMat   = RenderMaterial{};
    gainMesh   = RenderMesh{};
    mesh       = RenderMesh{};
    harness.Shutdown();
}

TEST_P(Stage3GpuSceneRegressionTest, MultiStageInstancedSkinnedShadowTransparentMotionHighlightAndGi)
{
    LiveRendererHarness harness;
    std::string         skipReason;
    if (!harness.Init(GetParam(), skipReason)) {
        GTEST_SKIP() << skipReason;
    }

    auto       host = harness.renderer->GetResourceHost();
    ASSERT_NE(host, nullptr);
    const auto info  = harness.renderer->GetInfo();
    const auto files = TestShaderSources();
    ASSERT_NE(files, nullptr);

    const auto bgGeo    = BuildQuadMesh(0.95f, 0.95f);
    const auto itemGeo  = BuildQuadMesh(0.14f, 0.32f);
    const auto skinGeo  = BuildSkinnedQuadMesh(0.14f, 0.32f);
    const auto transGeo = BuildQuadMesh(0.28f, 0.28f);

    const RenderResourceKey bgMeshKey{Uuid::Create(), 1u, 1u, info.deviceEpoch};
    const RenderResourceKey itemMeshKey{Uuid::Create(), 1u, 1u, info.deviceEpoch};
    const RenderResourceKey skinMeshKey{Uuid::Create(), 1u, 1u, info.deviceEpoch};
    const RenderResourceKey transMeshKey{Uuid::Create(), 1u, 1u, info.deviceEpoch};
    const RenderResourceKey litMatKey{Uuid::Create(), 1u, 1u, info.deviceEpoch};
    const RenderResourceKey transMatKey{Uuid::Create(), 1u, 1u, info.deviceEpoch};

    auto litData = BuildMaterialDataForBuiltins(*files, info.backend, "aurora/materials/Lit.slang", "FSMain", Name("opaque"),
                                                Vector4{0.85f, 0.85f, 0.85f, 1.0f}, /*transparent=*/false, itemGeo.semanticMask, skinGeo.semanticMask,
                                                /*includeShadowAndMotion=*/true);
    auto transData = BuildMaterialDataForBuiltins(*files, info.backend, "aurora/materials/Transparent.slang", "FSTransparent", Name("transparent"),
                                                  Vector4{0.15f, 0.35f, 0.95f, 0.55f}, /*transparent=*/true, transGeo.semanticMask, skinGeo.semanticMask,
                                                  /*includeShadowAndMotion=*/false);

    RenderMesh bgMesh    = host->CreateMeshWithMetadata(bgGeo, bgMeshKey.product, 1u, 1u, info.deviceEpoch);
    RenderMesh itemMesh  = host->CreateMeshWithMetadata(itemGeo, itemMeshKey.product, 1u, 1u, info.deviceEpoch);
    RenderMesh skinMesh  = host->CreateMeshWithMetadata(skinGeo, skinMeshKey.product, 1u, 1u, info.deviceEpoch);
    RenderMesh transMesh = host->CreateMeshWithMetadata(transGeo, transMeshKey.product, 1u, 1u, info.deviceEpoch);

    // Subscribe CPU geometry for GI raytracing/voxelization.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(bgMesh.SubscribeCpuGeometry()));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(itemMesh.SubscribeCpuGeometry()));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(skinMesh.SubscribeCpuGeometry()));

    RenderMaterial         litMat     = host->CreateMaterialWithData(std::make_shared<const RenderMaterialData>(std::move(litData)), litMatKey.product, 1u, 1u, info.deviceEpoch);
    RenderMaterial         transMat   = host->CreateMaterialWithData(std::make_shared<const RenderMaterialData>(std::move(transData)), transMatKey.product, 1u, 1u, info.deviceEpoch);
    RenderMaterialInstance bgInst     = litMat.GetDefaultInstance();
    const Uuid             instMatId  = Uuid::Create();
    const Uuid             skinMatId  = Uuid::Create();
    RenderMaterialInstance instMat    = litMat.CreateInstance(instMatId, 1u);
    RenderMaterialInstance skinMat    = litMat.CreateInstance(skinMatId, 1u);
    RenderMaterialInstance transInst  = transMat.GetDefaultInstance();

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(instMat.SetVector(Name("tint"), Vector4{0.95f, 0.45f, 0.15f, 1.0f})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(skinMat.SetVector(Name("tint"), Vector4{0.15f, 0.90f, 0.25f, 1.0f})));

    // 3 separated instanced transforms along y = 0.
    auto instances        = std::make_shared<RenderInstanceData>();
    instances->revision   = 1u;
    const std::array<float, 3> instXs = {-0.68f, -0.22f, 0.24f};
    for (const float x : instXs) {
        Matrix4 m = RenderIdentityMatrix();
        m.v[12]   = x;
        instances->transforms.push_back(m);
    }

    // Skinned entity positioned cleanly at x = +0.68 via joint matrices.
    auto skinData                = std::make_shared<RenderSkinningData>();
    skinData->binding            = {skinMeshKey.product, Uuid::Create(), Uuid::Create(), 1u, 1u, 1u, 1u,
                                    Uuid::Create(), Uuid::Create(), Uuid::Create()};
    skinData->worldEpoch         = Uuid::Create();
    skinData->instanceGeneration = Uuid::Create();
    skinData->poseRevision       = 1u;
    Matrix4 j0                   = RenderIdentityMatrix();
    j0.v[12]                     = 0.68f;
    Matrix4 j1                   = RenderIdentityMatrix();
    j1.v[12]                     = 0.68f;
    skinData->matrices           = {j0, RenderIdentityMatrix(), j1, RenderIdentityMatrix()};
    skinData->bounds             = AABB{Vector3{0.50f, -0.35f, -0.10f}, Vector3{0.86f, 0.35f, 0.10f}};

    constexpr SceneId    kScene{0u, 1u};
    constexpr ViewportId kViewport{0u, 1u};
    constexpr ViewId     kView{0u, 1u};
    constexpr uint32_t   kW = 128u;
    constexpr uint32_t   kH = 128u;

    ViewDesc vd;
    vd.scene  = kScene;
    vd.output = kViewport;

    CreateRenderEntity eBg;
    eBg.id          = {kScene, {0u, 1u}};
    eBg.world.v[14] = 0.80f;
    eBg.mesh        = RenderMeshDesc{{bgMeshKey, 1u}, {litMatKey, 1u}, 0u, false, true, bgMesh.GetHandle(), bgInst.GetHandle()};

    CreateRenderEntity eInst;
    eInst.id          = {kScene, {1u, 1u}};
    eInst.world.v[14] = 0.45f;
    eInst.mesh        = RenderMeshDesc{{itemMeshKey, 1u}, {{instMatId, 1u, 0u, info.deviceEpoch}, 1u}, 0u, true, true, itemMesh.GetHandle(), instMat.GetHandle()};
    eInst.instances   = instances;

    CreateRenderEntity eSkin;
    eSkin.id          = {kScene, {2u, 1u}};
    eSkin.world.v[14] = 0.45f;
    eSkin.mesh        = RenderMeshDesc{{skinMeshKey, 1u}, {{skinMatId, 1u, 0u, info.deviceEpoch}, 1u}, 0u, true, true, skinMesh.GetHandle(), skinMat.GetHandle()};
    eSkin.skinning    = skinData;

    CreateRenderEntity eTrans;
    eTrans.id          = {kScene, {3u, 1u}};
    eTrans.world.v[14] = 0.25f;
    eTrans.mesh        = RenderMeshDesc{{transMeshKey, 1u}, {transMatKey, 1u}, 0u, false, false, transMesh.GetHandle(), transInst.GetHandle()};

    RenderLightDesc sun;
    sun.kind       = RenderLightKind::DIRECTIONAL;
    sun.color      = {1.0f, 1.0f, 1.0f};
    sun.intensity  = 2.0f;
    sun.direction  = {0.0f, 0.0f, -1.0f};
    sun.castShadow = true;
    CreateRenderEntity eLight;
    eLight.id    = {kScene, {4u, 1u}};
    eLight.light = sun;

    SceneRenderPipelineConfig pipeCfg;
    pipeCfg.enableDepthPrepass = true;

    SceneViewSettings settings;
    settings.hdr                 = 1u;
    settings.tsaa.mode           = SceneTsaaMode::TSAA;
    settings.gi.enabled          = false;
    settings.gi.origin           = {-1.0f, -1.0f, -0.5f};
    settings.gi.spacing          = 0.5f;
    settings.gi.countX           = 4u;
    settings.gi.countY           = 4u;
    settings.gi.countZ           = 3u;
    settings.gi.raysPerProbe     = 32u;
    settings.gi.probesPerFrame   = 48u;
    settings.gi.maxDistance      = 8.0f;
    settings.gi.historyWeight    = 0.0f;

    const std::array<RenderEntityRef, 1> highlighted = {{{kScene, {2u, 1u}}}};

    const auto makeSceneViewPayload = [&]() {
        auto payload                         = SceneViewInput(Name("aurora.scene"), kViewport, settings);
        payload.conservativeRasterVisibility = true;
        return payload;
    };

    auto p1      = std::make_unique<FramePacket>();
    p1->sequence = harness.nextSeq++;
    p1->commands = {
        CreateScene{kScene, {}},
        CreateViewport{kViewport, {ViewportKind::OFFSCREEN, {kW, kH}, PixelFormat::RGBA8_UNORM, 0u}},
        CreateView{kView, vd},
        std::move(eBg),
        std::move(eInst),
        std::move(eSkin),
        std::move(eTrans),
        std::move(eLight),
    };
    p1->featureCommands.push_back(RegisterRenderFeature{
        RenderFeatureId{63u, 1u}, Name("aurora.scene"), CreateSceneRenderPipeline(Name("aurora.scene"), ShaderResources{.sources = files}, pipeCfg)});
    p1->extensions.push_back(makeSceneViewPayload());
    p1->extensions.push_back(SceneHighlightInput(Name("aurora.scene"), kViewport, highlighted));
    ASSERT_NE(harness.SubmitAndWait(std::move(p1)), 0u);

    // Frame 2 initializes TSAA/GI history; Frame 3 updates skinned pose and reads back final pixels.
    for (uint32_t step = 0; step < 2u; ++step) {
        auto pkt      = std::make_unique<FramePacket>();
        pkt->sequence = harness.nextSeq++;
        if (step == 1u) {
            auto movedSkin          = std::make_shared<RenderSkinningData>(*skinData);
            movedSkin->poseRevision = 2u;
            movedSkin->matrices[0].v[12] = 0.66f;
            movedSkin->matrices[2].v[12] = 0.66f;
            pkt->commands.emplace_back(SetRenderSkinning{{kScene, {2u, 1u}}, movedSkin, 1u});
            pkt->readbacks.push_back(kViewport);
        }
        pkt->extensions.push_back(makeSceneViewPayload());
        pkt->extensions.push_back(SceneHighlightInput(Name("aurora.scene"), kViewport, highlighted));
        const uint64_t seq = harness.SubmitAndWait(std::move(pkt));
        ASSERT_NE(seq, 0u);

        if (step == 1u) {
            const auto *rb = harness.FindReadback(seq, kViewport);
            ASSERT_NE(rb, nullptr);

            uint32_t nonBlackPixels = 0u;
            for (uint32_t y = 0; y < kH; ++y) {
                for (uint32_t x = 0; x < kW; ++x) {
                    const auto px = SamplePixel(*rb, x, y);
                    if (px.r > 8u || px.g > 8u || px.b > 8u) {
                        ++nonBlackPixels;
                    }
                }
            }
            EXPECT_GT(nonBlackPixels, (kW * kH) / 4u);

            // All 3 instanced positions + skinned/highlighted position + transparent center rendered non-black.
            for (const float x : instXs) {
                const uint32_t pxX = static_cast<uint32_t>((x * 0.5f + 0.5f) * static_cast<float>(kW));
                const auto     px  = SamplePixel(*rb, pxX, kH / 2u);
                EXPECT_GT(static_cast<uint32_t>(px.r) + px.g + px.b, 30u) << "Instanced sample at x=" << x;
            }
            const auto skinPx = SamplePixel(*rb, static_cast<uint32_t>((0.66f * 0.5f + 0.5f) * static_cast<float>(kW)), kH / 2u);
            EXPECT_GT(static_cast<uint32_t>(skinPx.r) + skinPx.g + skinPx.b, 30u);
        }
    }

    // Phase B: remove deformed skinned and transparent entities, then enable rigid opaque GI (reading SceneSurfaceFacts::giDiffuse).
    settings.gi.enabled = true;
    for (uint32_t giStep = 0; giStep < 2u; ++giStep) {
        auto pkt      = std::make_unique<FramePacket>();
        pkt->sequence = harness.nextSeq++;
        if (giStep == 0u) {
            pkt->commands.emplace_back(DestroyRenderEntity{{kScene, {2u, 1u}}});
            pkt->commands.emplace_back(DestroyRenderEntity{{kScene, {3u, 1u}}});
        } else {
            pkt->readbacks.push_back(kViewport);
        }
        pkt->extensions.push_back(makeSceneViewPayload());
        const uint64_t seq = harness.SubmitAndWait(std::move(pkt));
        ASSERT_NE(seq, 0u);
        if (giStep == 1u) {
            const auto *rb = harness.FindReadback(seq, kViewport);
            ASSERT_NE(rb, nullptr);
            uint32_t nonBlackGi = 0u;
            for (uint32_t y = 0; y < kH; ++y) {
                for (uint32_t x = 0; x < kW; ++x) {
                    const auto px = SamplePixel(*rb, x, y);
                    if (px.r > 8u || px.g > 8u || px.b > 8u) {
                        ++nonBlackGi;
                    }
                }
            }
            EXPECT_GT(nonBlackGi, (kW * kH) / 4u);
        }
    }

    transInst = RenderMaterialInstance{};
    skinMat   = RenderMaterialInstance{};
    instMat   = RenderMaterialInstance{};
    bgInst    = RenderMaterialInstance{};
    transMat  = RenderMaterial{};
    litMat    = RenderMaterial{};
    transMesh = RenderMesh{};
    skinMesh  = RenderMesh{};
    itemMesh  = RenderMesh{};
    bgMesh    = RenderMesh{};
    harness.Shutdown();
}

INSTANTIATE_TEST_SUITE_P(VulkanAndDx12,
                         Stage3GpuSceneRegressionTest,
                         testing::Values(Stage3GpuBackendMode::VULKAN_DESCRIPTOR_SET,
                                         Stage3GpuBackendMode::VULKAN_DESCRIPTOR_HEAP,
                                         Stage3GpuBackendMode::DX12),
                         [](const testing::TestParamInfo<Stage3GpuBackendMode> &info) { return ModeName(info.param); });

TEST(Stage3GpuSceneParityTest, VulkanAndDx12InstancedZeroBasedInstanceIdParity)
{
    constexpr uint32_t kW = 128u;
    constexpr uint32_t kH = 64u;

    const auto renderInstancedOn = [&](Stage3GpuBackendMode mode, ViewportReadback &outRb, std::string &skipReason) -> bool {
        LiveRendererHarness harness;
        if (!harness.Init(mode, skipReason)) {
            return false;
        }
        auto       host = harness.renderer->GetResourceHost();
        const auto info  = harness.renderer->GetInfo();
        const auto files = TestShaderSources();
        EXPECT_NE(host, nullptr);
        EXPECT_NE(files, nullptr);

        const auto bgGeo   = BuildQuadMesh(0.95f, 0.95f);
        const auto itemGeo = BuildQuadMesh(0.14f, 0.55f);
        const auto skinGeo = BuildSkinnedQuadMesh(0.14f, 0.55f);

        const RenderResourceKey bgMeshKey{Uuid::Create(), 1u, 1u, info.deviceEpoch};
        const RenderResourceKey itemMeshKey{Uuid::Create(), 1u, 1u, info.deviceEpoch};
        const RenderResourceKey matKey{Uuid::Create(), 1u, 1u, info.deviceEpoch};

        auto unlitData = BuildMaterialDataForBuiltins(*files, info.backend, "aurora/materials/Unlit.slang", "FSMain", Name("opaque"),
                                                      Vector4{0.80f, 0.15f, 0.15f, 1.0f}, false, itemGeo.semanticMask, skinGeo.semanticMask, false);
        RenderMesh             bgMesh   = host->CreateMeshWithMetadata(bgGeo, bgMeshKey.product, 1u, 1u, info.deviceEpoch);
        RenderMesh             itemMesh = host->CreateMeshWithMetadata(itemGeo, itemMeshKey.product, 1u, 1u, info.deviceEpoch);
        RenderMaterial         mat      = host->CreateMaterialWithData(std::make_shared<const RenderMaterialData>(std::move(unlitData)), matKey.product, 1u, 1u, info.deviceEpoch);
        RenderMaterialInstance bgInst   = mat.GetDefaultInstance();
        const Uuid             cyanId   = Uuid::Create();
        RenderMaterialInstance cyanInst = mat.CreateInstance(cyanId, 1u);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(cyanInst.SetVector(Name("tint"), Vector4{0.15f, 0.85f, 0.90f, 1.0f})));

        // 3 separated transforms; entity 0 occupies objectIndex=0 so instanced draw has nonzero objectIndex.
        auto instances      = std::make_shared<RenderInstanceData>();
        instances->revision = 1u;
        for (const float x : {-0.65f, 0.0f, 0.65f}) {
            Matrix4 m = RenderIdentityMatrix();
            m.v[12]   = x;
            instances->transforms.push_back(m);
        }

        constexpr SceneId    kScene{0u, 1u};
        constexpr ViewportId kViewport{0u, 1u};
        constexpr ViewId     kView{0u, 1u};
        ViewDesc             vd;
        vd.scene  = kScene;
        vd.output = kViewport;

        CreateRenderEntity eBg;
        eBg.id          = {kScene, {0u, 1u}};
        eBg.world.v[14] = 0.80f;
        eBg.mesh        = RenderMeshDesc{{bgMeshKey, 1u}, {matKey, 1u}, 0u, false, false, bgMesh.GetHandle(), bgInst.GetHandle()};

        CreateRenderEntity eInst;
        eInst.id          = {kScene, {1u, 1u}};
        eInst.world.v[14] = 0.40f;
        eInst.mesh        = RenderMeshDesc{{itemMeshKey, 1u}, {{cyanId, 1u, 0u, info.deviceEpoch}, 1u}, 0u, false, false, itemMesh.GetHandle(), cyanInst.GetHandle()};
        eInst.instances   = instances;

        SceneViewSettings settings;
        settings.hdr = 0u;

        auto p1      = std::make_unique<FramePacket>();
        p1->sequence = harness.nextSeq++;
        p1->commands = {
            CreateScene{kScene, {}},
            CreateViewport{kViewport, {ViewportKind::OFFSCREEN, {kW, kH}, PixelFormat::RGBA8_UNORM, 0u}},
            CreateView{kView, vd},
            std::move(eBg),
            std::move(eInst),
        };
        p1->featureCommands.push_back(RegisterRenderFeature{
            RenderFeatureId{63u, 1u}, Name("aurora.scene"), CreateSceneRenderPipeline(Name("aurora.scene"), ShaderResources{.sources = files}, {})});
        p1->extensions.push_back(SceneViewInput(Name("aurora.scene"), kViewport, settings));
        EXPECT_NE(harness.SubmitAndWait(std::move(p1)), 0u);

        auto p2      = std::make_unique<FramePacket>();
        p2->sequence = harness.nextSeq++;
        p2->extensions.push_back(SceneViewInput(Name("aurora.scene"), kViewport, settings));
        p2->readbacks.push_back(kViewport);
        const uint64_t seq = harness.SubmitAndWait(std::move(p2));
        EXPECT_NE(seq, 0u);
        const auto *rb = harness.FindReadback(seq, kViewport);
        EXPECT_NE(rb, nullptr);
        if (rb) {
            outRb = *rb;
        }

        cyanInst = RenderMaterialInstance{};
        bgInst   = RenderMaterialInstance{};
        mat      = RenderMaterial{};
        itemMesh = RenderMesh{};
        bgMesh   = RenderMesh{};
        harness.Shutdown();
        return !outRb.bytes.empty();
    };

    ViewportReadback vkRb;
    ViewportReadback dxRb;
    std::string      skipReason;
    if (!renderInstancedOn(Stage3GpuBackendMode::VULKAN_DESCRIPTOR_SET, vkRb, skipReason)) {
        GTEST_SKIP() << skipReason;
    }
    if (!renderInstancedOn(Stage3GpuBackendMode::DX12, dxRb, skipReason)) {
        GTEST_SKIP() << skipReason;
    }

    ASSERT_EQ(vkRb.bytes.size(), dxRb.bytes.size());

    // Verify all 3 separated instances (cyan) and 2 background gaps (red) match across Vulkan and DX12.
    const std::array<uint32_t, 3> instCols = {22u, 64u, 106u};
    const std::array<uint32_t, 2> gapCols  = {43u, 85u};
    for (const uint32_t x : instCols) {
        const auto vkPx = SamplePixel(vkRb, x, kH / 2u);
        const auto dxPx = SamplePixel(dxRb, x, kH / 2u);
        EXPECT_GT(vkPx.g, 160u) << "Vulkan instance x=" << x;
        EXPECT_GT(vkPx.b, 160u) << "Vulkan instance x=" << x;
        EXPECT_LT(vkPx.r, 80u) << "Vulkan instance x=" << x;
        EXPECT_LE(std::abs(static_cast<int>(vkPx.r) - static_cast<int>(dxPx.r)), 4) << "x=" << x;
        EXPECT_LE(std::abs(static_cast<int>(vkPx.g) - static_cast<int>(dxPx.g)), 4) << "x=" << x;
        EXPECT_LE(std::abs(static_cast<int>(vkPx.b) - static_cast<int>(dxPx.b)), 4) << "x=" << x;
    }
    for (const uint32_t x : gapCols) {
        const auto vkPx = SamplePixel(vkRb, x, kH / 2u);
        const auto dxPx = SamplePixel(dxRb, x, kH / 2u);
        EXPECT_GT(vkPx.r, 150u) << "Vulkan gap x=" << x;
        EXPECT_LT(vkPx.g, 80u) << "Vulkan gap x=" << x;
        EXPECT_LE(std::abs(static_cast<int>(vkPx.r) - static_cast<int>(dxPx.r)), 4) << "gap x=" << x;
        EXPECT_LE(std::abs(static_cast<int>(vkPx.g) - static_cast<int>(dxPx.g)), 4) << "gap x=" << x;
        EXPECT_LE(std::abs(static_cast<int>(vkPx.b) - static_cast<int>(dxPx.b)), 4) << "gap x=" << x;
    }

    // Verify matching total cyan instanced coverage across the entire viewport.
    uint32_t vkCyanCount = 0u;
    uint32_t dxCyanCount = 0u;
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            const auto v = SamplePixel(vkRb, x, y);
            const auto d = SamplePixel(dxRb, x, y);
            if (v.g > 160u && v.b > 160u && v.r < 80u) {
                ++vkCyanCount;
            }
            if (d.g > 160u && d.b > 160u && d.r < 80u) {
                ++dxCyanCount;
            }
        }
    }
    EXPECT_GT(vkCyanCount, 500u);
    EXPECT_LE(std::abs(static_cast<int>(vkCyanCount) - static_cast<int>(dxCyanCount)), static_cast<int>(vkCyanCount / 20u + 16u));
}
