//
// Blind GPU TDD tests for ToneMap NaN/Inf sanitization, single-pass Bloom+ToneMap,
// deterministic 8-bit IGN dithering, HDR Pre-Exposure reciprocity, and Lit/Transparent normal safety.
//

#include "OpaquePass.h"
#include "ShaderSourcesFixture.h"
#include "ToneMapPass.h"

#include <aurora/pipeline/SceneRenderFeature.h>
#include <aurora/pipeline/SceneRenderPipeline.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/IRenderer.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <aurora/renderer/RenderResourceProxies.h>
#include <aurora/renderer/RendererProvider.h>
#include <aurora/renderer/SceneViewSettings.h>
#include <aurora/resource/MaterialSchema.h>
#include <aurora/resource/MeshBuilder.h>
#include <aurora/rhi/Core.h>
#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <aurora/shader/ShaderTechnique.h>
#include <core/math/Matrix4.h>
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
#include <cstdlib>
#include <cstring>
#include <memory>
#include <set>
#include <span>
#include <string>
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

    struct LiveGpuHarness {
        ScopedSlangCompiler                compiler;
        std::unique_ptr<IRendererProvider> provider;
        std::unique_ptr<IRenderer>         renderer;
        std::vector<RendererEvent>         events;
        uint64_t                           nextSeq = 1u;

        bool Init(GpuBackendMode mode, bool enableProfiling, std::string &skipReason)
        {
            RendererInitInfo init{};
            init.inflightFrames      = 2u;
            init.maxPendingPackets   = 4u;
            init.prepareWorkers      = 2u;
            init.encodeWorkers       = 2u;
            init.resourceDescriptors = 4096u;
            init.samplerDescriptors  = 256u;
            init.descriptorSets      = 1024u;
            init.enableValidation    = true;
            init.gpuProfiling        = enableProfiling;

            switch (mode) {
            case GpuBackendMode::VULKAN:
                init.backend                 = API::VULKAN;
                init.vulkan.dynamicRendering = true;
                break;
#if defined(_WIN32)
            case GpuBackendMode::DX12: init.backend = API::DX12; break;
#endif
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

    // Payload driving the direct ToneMap GPU probe feature.
    struct ToneMapProbeInput {
        uint32_t          patternMode    = 0u; // 0 = nonfinite HDR, 1 = nonfinite bloom, 2 = black/white/gradient dither
        RenderToneMapMode toneMapMode    = RenderToneMapMode::REINHARD;
        float             exposureLog2   = 0.f;
        float             bloomIntensity = 0.f;
        float             ditherScale    = 0.f;
    };

    class ToneMapProbeFeature final : public IFrameGraphFeature {
    public:
        explicit ToneMapProbeFeature(std::shared_ptr<ShaderFileSystem> shaderFiles) : files(std::move(shaderFiles))
        {
        }

        Name GetName() const override
        {
            return Name("blind.tonemap.probe");
        }

        FrameOperationResult Prepare(FrameFeaturePrepareContext &context) override
        {
            if (hdrPatternShader.IsValid() && bloomPatternShader.IsValid() && toneMapShader.IsValid()) {
                return FrameOperationComplete{};
            }

            const std::string vsSrc      = R"(
float4 VSMain(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
            const std::string hdrSrc     = "#include <aurora/pipeline/OpaquePass.slangh>\n" + vsSrc + R"(
float4 FSMain(float4 pos : SV_Position) : SV_Target {
    int mode = int(gOpaquePass.cameraPosition.x + 0.5);
    uint zBits = asuint(gOpaquePass.cameraPosition.y);
    float x = floor(pos.x);
    if (mode == 0) {
        if (x < 8.0) {
            float nanVal = asfloat(0x7fc00000u | zBits);
            return float4(nanVal, nanVal, nanVal, 1.0);
        }
        if (x < 16.0) {
            float posInf = asfloat(0x7f800000u | zBits);
            return float4(posInf, posInf, posInf, 1.0);
        }
        if (x < 24.0) {
            float negInf = asfloat(0xff800000u | zBits);
            return float4(negInf, negInf, negInf, 1.0);
        }
        if (x < 28.0) {
            return float4(-5.0, -0.5, -100.0, 1.0);
        }
        return float4(1.0, 0.5, 0.25, 1.0);
    }
    if (mode == 1) {
        return float4(0.0, 0.0, 0.0, 1.0);
    }
    // Mode 2: exact black [0..8), exact white [8..16), shallow dark ramp [16..64).
    if (x < 8.0) {
        return float4(0.0, 0.0, 0.0, 1.0);
    }
    if (x < 16.0) {
        return float4(1000.0, 1000.0, 1000.0, 1.0);
    }
    float t = (x - 16.0) / 48.0;
    float v = lerp(0.02, 0.05, t);
    return float4(v, v, v, 1.0);
}
)";
            const std::string bloomSrc   = "#include <aurora/pipeline/OpaquePass.slangh>\n" + vsSrc + R"(
float4 FSMain(float4 pos : SV_Position) : SV_Target {
    int mode = int(gOpaquePass.cameraPosition.x + 0.5);
    uint zBits = asuint(gOpaquePass.cameraPosition.y);
    float x = floor(pos.x);
    if (mode == 1) {
        if (x < 10.0) {
            float nanVal = asfloat(0x7fc00000u | zBits);
            return float4(nanVal, nanVal, nanVal, 1.0);
        }
        if (x < 20.0) {
            float posInf = asfloat(0x7f800000u | zBits);
            return float4(posInf, posInf, posInf, 1.0);
        }
        if (x < 28.0) {
            return float4(-12.0, -3.0, -1.0, 1.0);
        }
        return float4(0.8, 0.4, 0.2, 1.0);
    }
    return float4(0.0, 0.0, 0.0, 1.0);
}
)";
            auto              localFiles = files->SnapshotProgram({});
            localFiles->AddVirtualFile("blind/ToneMapHdrPattern.slang", hdrSrc);
            localFiles->AddVirtualFile("blind/ToneMapHdrPattern.slang.json", R"({"entries":["VSMain","FSMain"],"sources":[],"variants":[]})");
            localFiles->AddVirtualFile("blind/ToneMapBloomPattern.slang", bloomSrc);
            localFiles->AddVirtualFile("blind/ToneMapBloomPattern.slang.json", R"({"entries":["VSMain","FSMain"],"sources":[],"variants":[]})");

            const API                                                    backend = context.GetRendererInfo().backend;
            const std::array<std::pair<ShaderHandle *, const char *>, 3> progs{{
                {&hdrPatternShader, "blind/ToneMapHdrPattern.slang"},
                {&bloomPatternShader, "blind/ToneMapBloomPattern.slang"},
                {&toneMapShader, "aurora/pipeline/ToneMap.slang"},
            }};
            for (const auto &[dst, path] : progs) {
                ShaderTechnique tech{.vertex = {path, "VSMain"}, .fragment = {path, "FSMain"}};
                const auto      compiled = CompileShaderTechnique(*localFiles, backend, tech);
                if (const auto *err = std::get_if<RendererError>(&compiled)) {
                    return FrameError{FrameErrorCode::COMPILE_FAILED, err->message};
                }
                const auto created = context.CreateShader(std::get<RenderTechniqueData>(compiled));
                if (const auto *err = std::get_if<FrameError>(&created)) {
                    return *err;
                }
                *dst = std::get<ShaderHandle>(created);
            }
            return FrameOperationComplete{};
        }

        FrameOperationResult BuildFrame(FrameGraphBuildContext &context, const FrameExtensionPayload &payload) override
        {
            if (payload.outputs.size() != 1u || payload.bytes.size() != sizeof(ToneMapProbeInput)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid ToneMapProbeInput payload"};
            }
            ToneMapProbeInput input{};
            std::memcpy(&input, payload.bytes.data(), sizeof(input));
            const auto target = context.GetOutput(payload.outputs.front());
            if (!target) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing probe output viewport"};
            }

            if (!nearestSampler.IsValid()) {
                Sampler::Descriptor sd{};
                sd.minFilter = sd.magFilter = Filter::NEAREST;
                sd.addressModeU = sd.addressModeV = sd.addressModeW = WrapMode::CLAMP_TO_EDGE;
                const auto created                                  = context.CreateSampler(sd);
                if (const auto *err = std::get_if<FrameError>(&created)) {
                    return *err;
                }
                nearestSampler = std::get<SamplerHandle>(created);
            }

            const Extent2D    ext = target->output.extent;
            Image::Descriptor imgDesc{};
            imgDesc.format = PixelFormat::RGBA16_SFLOAT;
            imgDesc.extent = {ext.width, ext.height, 1u};
            imgDesc.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;

            const auto hdrImgRes = context.CreateImage(imgDesc);
            if (const auto *err = std::get_if<FrameError>(&hdrImgRes))
                return *err;
            const auto hdrImg = std::get<GraphImageHandle>(hdrImgRes);

            const auto bloomImgRes = context.CreateImage(imgDesc);
            if (const auto *err = std::get_if<FrameError>(&bloomImgRes))
                return *err;
            const auto bloomImg = std::get<GraphImageHandle>(bloomImgRes);

            const auto runPattern = [&](ShaderHandle shader, GraphImageHandle dst, const char *label) -> FrameOperationResult {
                PassResourceBindings     bindings(shared::GetOpaquePassReflection());
                shared::OpaquePassParams p{};
                p.viewProjection = RenderIdentityMatrix();
                p.cameraPosition = {static_cast<float>(input.patternMode), 0.f, 0.f, 1.f};
                if (const auto r = bindings.UniformData(shared::OpaquePassBindings::gOpaquePass, p); std::holds_alternative<FrameError>(r)) {
                    return r;
                }
                RasterDraw draw{};
                draw.shader         = shader;
                draw.command        = {3u, 1u, 0u, 0u};
                draw.scissor.extent = ext;
                const PassResourceBindings *groups[]{&bindings};
                if (const auto r = PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<FrameError>(r)) {
                    return r;
                }
                FrameRasterPass pass{};
                pass.color        = dst;
                pass.load         = LoadOp::DONT_CARE;
                pass.store        = StoreOp::STORE;
                pass.profileLabel = label;
                pass.draws.push_back(std::move(draw));
                return context.Fullscreen(std::move(pass));
            };

            if (const auto r = runPattern(hdrPatternShader, hdrImg, "blind.tonemap.hdr"); std::holds_alternative<FrameError>(r))
                return r;
            if (const auto r = runPattern(bloomPatternShader, bloomImg, "blind.tonemap.bloom"); std::holds_alternative<FrameError>(r))
                return r;

            const bool manualSrgb = (target->output.format == PixelFormat::RGBA8_UNORM || target->output.format == PixelFormat::BGRA8_UNORM);
            shared::ToneMapParams tm{};
            tm.mode        = static_cast<uint32_t>(input.toneMapMode);
            tm.display     = {1.f / static_cast<float>(ext.width), 1.f / static_cast<float>(ext.height), input.exposureLog2, manualSrgb ? 1.f : 0.f};
            tm.bloomParams = {input.bloomIntensity, input.ditherScale, 0.f, 0.f};

            PassResourceBindings tmBindings(shared::GetToneMapPassReflection());
            for (const auto &res : {
                     tmBindings.UniformData(shared::ToneMapPassBindings::gToneMap, tm),
                     tmBindings.Image(shared::ToneMapPassBindings::gHdrColor, hdrImg),
                     tmBindings.Sampler(shared::ToneMapPassBindings::gHdrSampler, nearestSampler),
                     tmBindings.Image(shared::ToneMapPassBindings::gBloomColor, bloomImg),
                     tmBindings.Sampler(shared::ToneMapPassBindings::gBloomSampler, nearestSampler),
                 }) {
                if (std::holds_alternative<FrameError>(res))
                    return res;
            }

            RasterDraw draw{};
            draw.shader         = toneMapShader;
            draw.command        = {3u, 1u, 0u, 0u};
            draw.scissor.extent = ext;
            const PassResourceBindings *groups[]{&tmBindings};
            if (const auto r = PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<FrameError>(r)) {
                return r;
            }

            FrameRasterPass pass{};
            pass.color        = target->color;
            pass.load         = LoadOp::DONT_CARE;
            pass.store        = StoreOp::STORE;
            pass.profileLabel = "blind.tonemap.exec";
            pass.draws.push_back(std::move(draw));
            if (const auto r = context.Fullscreen(std::move(pass)); std::holds_alternative<FrameError>(r)) {
                return r;
            }
            return context.Export(target->color);
        }

    private:
        std::shared_ptr<ShaderFileSystem> files;
        ShaderHandle                      hdrPatternShader;
        ShaderHandle                      bloomPatternShader;
        ShaderHandle                      toneMapShader;
        SamplerHandle                     nearestSampler;
    };

    FrameExtensionPayload MakeToneMapProbePayload(ViewportId vp, const ToneMapProbeInput &input)
    {
        FrameExtensionPayload payload{};
        payload.feature = Name("blind.tonemap.probe");
        payload.outputs = {vp};
        payload.bytes.resize(sizeof(input));
        std::memcpy(payload.bytes.data(), &input, sizeof(input));
        return payload;
    }

    MeshGeometryData BuildPositionOnlyQuad(float halfW, float halfH)
    {
        const std::array<Vector3, 4> positions = {
            Vector3{-halfW, -halfH, 0.f},
            Vector3{-halfW, halfH, 0.f},
            Vector3{halfW, -halfH, 0.f},
            Vector3{halfW, halfH, 0.f},
        };
        const std::array<uint16_t, 6> indices = {0u, 1u, 2u, 2u, 1u, 3u};
        auto                          built   = MeshBuilder().SetPositions(positions).SetIndices(indices).Build();
        EXPECT_TRUE(std::holds_alternative<MeshGeometryData>(built));
        return std::get<MeshGeometryData>(std::move(built));
    }

    RenderMaterialData BuildBuiltinMaterial(ShaderFileSystem  &files,
                                            API                backend,
                                            const char        *shaderPath,
                                            const char        *fsEntry,
                                            Name               tag,
                                            const Vector4     &tint,
                                            const Vector4     &surface,
                                            bool               transparent,
                                            VertexSemanticMask staticMask)
    {
        RenderMaterialData      mat{};
        RenderMaterialTechnique tech{};
        tech.tag = tag;
        ShaderTechnique srcTech{.vertex = {shaderPath, "VSMain"}, .fragment = {shaderPath, fsEntry}};
        auto            compiled = CompileShaderTechnique(files, backend, srcTech);
        EXPECT_TRUE(std::holds_alternative<RenderTechniqueData>(compiled))
            << shaderPath << ": " << (std::holds_alternative<RendererError>(compiled) ? std::get<RendererError>(compiled).message : "");
        if (!std::holds_alternative<RenderTechniqueData>(compiled)) {
            return mat;
        }
        tech.program          = std::get<RenderTechniqueData>(std::move(compiled));
        tech.program.cullMode = CullModeFlagBits::NONE;
        if (transparent) {
            tech.program.blend.blendEn  = true;
            tech.program.blend.srcColor = BlendFactor::SRC_ALPHA;
            tech.program.blend.dstColor = BlendFactor::ONE_MINUS_SRC_ALPHA;
            tech.program.blend.srcAlpha = BlendFactor::ONE;
            tech.program.blend.dstAlpha = BlendFactor::ONE_MINUS_SRC_ALPHA;
            tech.program.depth          = {true, false, CompareOp::LESS_OR_EQUAL};
        } else {
            tech.program.depth = {true, true, CompareOp::LESS_OR_EQUAL};
        }
        tech.program.parameterAliases = {{"tint", "gMaterial.tint"}, {"surface", "gMaterial.surface"}};
        tech.parameters.set           = 2u;
        tech.parameters.values        = {
            {Name("tint"), MakeShaderData(tint)},
            {Name("surface"), MakeShaderData(surface)},
        };
        tech.variants.push_back({tech.program, {}, false, staticMask.mask});
        std::string schemaErr;
        EXPECT_TRUE(BuildMaterialSchema(tech.program.reflection, tech.program.variantSchema, mat.schema, schemaErr)) << schemaErr;
        mat.techniques.push_back(std::move(tech));
        return mat;
    }

    class PipelinePreExposureHdrGpuBlindTest : public testing::TestWithParam<GpuBackendMode> {};

} // namespace

TEST_P(PipelinePreExposureHdrGpuBlindTest, ToneMapSanitizesNanInfAndNegativeHdrAndBloomToExactBlack)
{
    LiveGpuHarness harness;
    std::string    skipReason;
    if (!harness.Init(GetParam(), false, skipReason)) {
        GTEST_SKIP() << skipReason;
    }

    const auto files = TestShaderSources();
    ASSERT_NE(files, nullptr);

    constexpr ViewportId kVp{0u, 1u};
    constexpr uint32_t   kW = 32u;
    constexpr uint32_t   kH = 32u;

    {
        auto p      = std::make_unique<FramePacket>();
        p->sequence = harness.nextSeq++;
        p->commands = {CreateViewport{kVp, {ViewportKind::OFFSCREEN, {kW, kH}, PixelFormat::RGBA8_UNORM, 0u}}};
        p->featureCommands.push_back(
            RegisterRenderFeature{RenderFeatureId{40u, 1u}, Name("blind.tonemap.probe"), std::make_shared<ToneMapProbeFeature>(files)});
        ToneMapProbeInput initInput{};
        p->extensions.push_back(MakeToneMapProbePayload(kVp, initInput));
        ASSERT_NE(harness.SubmitAndWait(std::move(p)), 0u);
    }

    // 1. Non-finite / negative HDR inputs sanitize to exact black across all 3 tone map modes with 8-bit dither active.
    for (const RenderToneMapMode mode : {RenderToneMapMode::REINHARD, RenderToneMapMode::ACES_FITTED, RenderToneMapMode::FILMIC_CALIBRATED}) {
        SCOPED_TRACE(static_cast<uint32_t>(mode));
        ToneMapProbeInput in{};
        in.patternMode    = 0u;
        in.toneMapMode    = mode;
        in.bloomIntensity = 0.f;
        in.ditherScale    = 1.f / 255.f;

        auto p      = std::make_unique<FramePacket>();
        p->sequence = harness.nextSeq++;
        p->extensions.push_back(MakeToneMapProbePayload(kVp, in));
        p->readbacks.push_back(kVp);
        const uint64_t seq = harness.SubmitAndWait(std::move(p));
        ASSERT_NE(seq, 0u);
        const auto *rb = harness.FindReadback(seq, kVp);
        ASSERT_NE(rb, nullptr);

        // Columns [0..28): NaN, +Inf, -Inf, negative finite -> MUST all sanitize to exact {0, 0, 0}.
        for (uint32_t y = 0u; y < kH; ++y) {
            for (uint32_t x = 0u; x < 28u; ++x) {
                const auto px = SamplePixel(*rb, x, y);
                ASSERT_EQ(px.r, 0u) << "mode=" << static_cast<uint32_t>(mode) << " x=" << x << " y=" << y;
                ASSERT_EQ(px.g, 0u) << "mode=" << static_cast<uint32_t>(mode) << " x=" << x << " y=" << y;
                ASSERT_EQ(px.b, 0u) << "mode=" << static_cast<uint32_t>(mode) << " x=" << x << " y=" << y;
            }
        }
        // Control columns [28..32): valid positive HDR (1.0, 0.5, 0.25) must produce bright ordered RGB.
        const auto ctrl = SamplePixel(*rb, 30u, kH / 2u);
        EXPECT_GT(ctrl.r, ctrl.g);
        EXPECT_GT(ctrl.g, ctrl.b);
        EXPECT_GT(ctrl.b, 20u);
    }

    // 2. Non-finite / negative gBloomColor inputs with bloomIntensity > 0 also sanitize to exact black.
    {
        ToneMapProbeInput in{};
        in.patternMode    = 1u;
        in.toneMapMode    = RenderToneMapMode::REINHARD;
        in.bloomIntensity = 1.f;
        in.ditherScale    = 1.f / 255.f;

        auto p      = std::make_unique<FramePacket>();
        p->sequence = harness.nextSeq++;
        p->extensions.push_back(MakeToneMapProbePayload(kVp, in));
        p->readbacks.push_back(kVp);
        const uint64_t seq = harness.SubmitAndWait(std::move(p));
        ASSERT_NE(seq, 0u);
        const auto *rb = harness.FindReadback(seq, kVp);
        ASSERT_NE(rb, nullptr);

        for (uint32_t y = 0u; y < kH; ++y) {
            for (uint32_t x = 0u; x < 28u; ++x) {
                const auto px = SamplePixel(*rb, x, y);
                ASSERT_EQ(px.r, 0u) << "bloom sanitize x=" << x << " y=" << y;
                ASSERT_EQ(px.g, 0u) << "bloom sanitize x=" << x << " y=" << y;
                ASSERT_EQ(px.b, 0u) << "bloom sanitize x=" << x << " y=" << y;
            }
        }
        const auto ctrl = SamplePixel(*rb, 30u, kH / 2u);
        EXPECT_GT(ctrl.r, ctrl.g);
        EXPECT_GT(ctrl.g, ctrl.b);
        EXPECT_GT(ctrl.b, 15u);
    }
}

TEST_P(PipelinePreExposureHdrGpuBlindTest, ToneMapDeterministic8BitIgnDitheringAcrossUnormAndSrgb)
{
    LiveGpuHarness harness;
    std::string    skipReason;
    if (!harness.Init(GetParam(), false, skipReason)) {
        GTEST_SKIP() << skipReason;
    }

    const auto files = TestShaderSources();
    ASSERT_NE(files, nullptr);

    constexpr ViewportId kVpUnorm{0u, 1u};
    constexpr ViewportId kVpSrgb{1u, 1u};
    constexpr uint32_t   kW = 64u;
    constexpr uint32_t   kH = 64u;

    {
        auto p      = std::make_unique<FramePacket>();
        p->sequence = harness.nextSeq++;
        p->commands = {
            CreateViewport{kVpUnorm, {ViewportKind::OFFSCREEN, {kW, kH}, PixelFormat::RGBA8_UNORM, 0u}},
            CreateViewport{kVpSrgb, {ViewportKind::OFFSCREEN, {kW, kH}, PixelFormat::RGBA8_SRGB, 0u}},
        };
        p->featureCommands.push_back(
            RegisterRenderFeature{RenderFeatureId{41u, 1u}, Name("blind.tonemap.probe"), std::make_shared<ToneMapProbeFeature>(files)});
        ToneMapProbeInput warm{};
        warm.patternMode = 2u;
        warm.toneMapMode = RenderToneMapMode::ACES_FITTED;
        p->extensions.push_back(MakeToneMapProbePayload(kVpUnorm, warm));
        p->extensions.push_back(MakeToneMapProbePayload(kVpSrgb, warm));
        ASSERT_NE(harness.SubmitAndWait(std::move(p)), 0u);
    }

    for (const auto &[vp, fmtLabel] : {std::pair{kVpUnorm, "RGBA8_UNORM"}, std::pair{kVpSrgb, "RGBA8_SRGB"}}) {
        SCOPED_TRACE(fmtLabel);

        const auto runFrame = [&](float ditherScale) -> ViewportReadback {
            ToneMapProbeInput in{};
            in.patternMode = 2u;
            in.toneMapMode = RenderToneMapMode::ACES_FITTED;
            in.ditherScale = ditherScale;
            auto p         = std::make_unique<FramePacket>();
            p->sequence    = harness.nextSeq++;
            p->extensions.push_back(MakeToneMapProbePayload(vp, in));
            p->readbacks.push_back(vp);
            const uint64_t seq = harness.SubmitAndWait(std::move(p));
            EXPECT_NE(seq, 0u);
            const auto *rb = harness.FindReadback(seq, vp);
            EXPECT_NE(rb, nullptr);
            return rb ? *rb : ViewportReadback{};
        };

        const ViewportReadback undithered = runFrame(0.f);
        const ViewportReadback dithered1  = runFrame(1.f / 255.f);
        const ViewportReadback dithered2  = runFrame(1.f / 255.f);

        ASSERT_EQ(undithered.bytes.size(), static_cast<size_t>(kW) * kH * 4u);
        ASSERT_EQ(dithered1.bytes.size(), undithered.bytes.size());
        // Repeat identical frames must be bit-identical (deterministic screen-space IGN).
        EXPECT_EQ(dithered2.bytes, dithered1.bytes);

        // Exact black columns [0..8) remain exact 0; exact white columns [8..16) remain exact 255.
        for (uint32_t y = 0u; y < kH; ++y) {
            for (uint32_t x = 0u; x < 8u; ++x) {
                const auto px = SamplePixel(dithered1, x, y);
                ASSERT_EQ(px.r, 0u) << "black x=" << x << " y=" << y;
                ASSERT_EQ(px.g, 0u) << "black x=" << x << " y=" << y;
                ASSERT_EQ(px.b, 0u) << "black x=" << x << " y=" << y;
            }
            for (uint32_t x = 8u; x < 16u; ++x) {
                const auto px = SamplePixel(dithered1, x, y);
                ASSERT_EQ(px.r, 255u) << "white x=" << x << " y=" << y;
                ASSERT_EQ(px.g, 255u) << "white x=" << x << " y=" << y;
                ASSERT_EQ(px.b, 255u) << "white x=" << x << " y=" << y;
            }
        }

        // Shallow dark gradient columns [16..64): every pixel within <= 1 LSB of undithered, with spatial variation.
        uint32_t variedColumns = 0u;
        for (uint32_t x = 16u; x < kW; ++x) {
            uint8_t minR = 255u;
            uint8_t maxR = 0u;
            for (uint32_t y = 0u; y < kH; ++y) {
                const auto u = SamplePixel(undithered, x, y);
                const auto d = SamplePixel(dithered1, x, y);
                EXPECT_LE(std::abs(static_cast<int>(d.r) - static_cast<int>(u.r)), 1) << "x=" << x << " y=" << y;
                EXPECT_LE(std::abs(static_cast<int>(d.g) - static_cast<int>(u.g)), 1) << "x=" << x << " y=" << y;
                EXPECT_LE(std::abs(static_cast<int>(d.b) - static_cast<int>(u.b)), 1) << "x=" << x << " y=" << y;
                minR = std::min(minR, d.r);
                maxR = std::max(maxR, d.r);
            }
            if (maxR > minR) {
                ++variedColumns;
            }
        }
        EXPECT_GT(variedColumns, 0u);
    }
}

TEST_P(PipelinePreExposureHdrGpuBlindTest, MergedBloomAndToneMapProducesGlowWithoutCompositePass)
{
    LiveGpuHarness harness;
    std::string    skipReason;
    if (!harness.Init(GetParam(), true, skipReason)) {
        GTEST_SKIP() << skipReason;
    }

    auto host = harness.renderer->GetResourceHost();
    ASSERT_NE(host, nullptr);
    const auto info  = harness.renderer->GetInfo();
    const auto files = TestShaderSources();
    ASSERT_NE(files, nullptr);

    const auto       quadGeo = BuildPositionOnlyQuad(0.15f, 0.15f);
    const Uuid       meshId  = Uuid::Create();
    const Uuid       matId   = Uuid::Create();
    const RenderMesh mesh    = host->CreateMeshWithMetadata(quadGeo, meshId, 1u, 1u);
    auto matData = BuildBuiltinMaterial(*files, info.backend, "aurora/materials/Unlit.slang", "FSMain", Name("opaque"), Vector4{20.f, 10.f, 4.f, 1.f},
                                        Vector4{0.5f, 0.f, 0.f, 0.f}, false, quadGeo.semanticMask);
    const RenderMaterial         mat  = host->CreateMaterialWithData(std::make_shared<const RenderMaterialData>(std::move(matData)), matId, 1u, 1u);
    const RenderMaterialInstance inst = mat.GetDefaultInstance();
    ASSERT_TRUE(mesh.IsValid() && mat.IsValid() && inst.IsValid());

    constexpr SceneId    kScene{0u, 1u};
    constexpr ViewportId kVp{0u, 1u};
    constexpr ViewId     kView{0u, 1u};
    constexpr uint32_t   kW = 64u;
    constexpr uint32_t   kH = 64u;

    ViewDesc vd{};
    vd.scene  = kScene;
    vd.output = kVp;

    CreateRenderEntity ent{};
    ent.id          = {kScene, {0u, 1u}};
    ent.world.v[14] = 0.5f;
    ent.mesh        = RenderMeshDesc{
               .mesh           = {{meshId, 1u, 1u}, 1u},
               .material       = {{matId, 1u, 1u}, 1u},
               .meshHandle     = mesh.GetHandle(),
               .materialHandle = inst.GetHandle(),
    };

    SceneViewSettings settings{};
    settings.hdr                = 1u;
    settings.exposureMode       = RenderExposureMode::RELATIVE_STOPS;
    settings.exposure           = 0.f;
    settings.environmentEnabled = 0u;
    settings.bloom.enabled      = false;

    {
        auto p      = std::make_unique<FramePacket>();
        p->sequence = harness.nextSeq++;
        p->commands = {
            CreateScene{kScene, {}},
            CreateViewport{kVp, {ViewportKind::OFFSCREEN, {kW, kH}, PixelFormat::RGBA8_UNORM, 0u}},
            CreateView{kView, vd},
            ent,
        };
        auto pipeline = CreateSceneRenderPipeline(Name("aurora.scene"), ShaderResources{.sources = files}, {});
        p->featureCommands.push_back(RegisterRenderFeature{RenderFeatureId{63u, 1u}, Name("aurora.scene"), std::move(pipeline)});
        p->extensions.push_back(SceneViewInput(Name("aurora.scene"), kVp, settings));
        p->readbacks.push_back(kVp);
        const uint64_t seq = harness.SubmitAndWait(std::move(p));
        ASSERT_NE(seq, 0u);
        const auto *rb = harness.FindReadback(seq, kVp);
        ASSERT_NE(rb, nullptr);

        // Center quad is bright; halo outside the quad must have zero bleed when bloom is disabled.
        const auto center = SamplePixel(*rb, kW / 2u, kH / 2u);
        const auto halo   = SamplePixel(*rb, kW / 2u + 10u, kH / 2u);
        EXPECT_GT(center.r, 200u);
        EXPECT_EQ(halo.r, 0u);
        EXPECT_EQ(halo.g, 0u);
        EXPECT_EQ(halo.b, 0u);
    }

    // Enable Bloom: halo outside the bright quad glows and GPU profile has zero scene.bloom.composite passes.
    {
        settings.bloom.enabled   = true;
        settings.bloom.threshold = 1.0f;
        settings.bloom.intensity = 1.0f;
        settings.bloom.scatter   = 0.8f;

        auto p      = std::make_unique<FramePacket>();
        p->sequence = harness.nextSeq++;
        p->extensions.push_back(SceneViewInput(Name("aurora.scene"), kVp, settings));
        p->readbacks.push_back(kVp);
        const uint64_t seq = harness.SubmitAndWait(std::move(p));
        ASSERT_NE(seq, 0u);
        const auto *rb = harness.FindReadback(seq, kVp);
        ASSERT_NE(rb, nullptr);

        const auto halo = SamplePixel(*rb, kW / 2u + 10u, kH / 2u);
        EXPECT_GT(halo.r, 0u);

        const auto *completed = harness.FindCompleted(seq);
        ASSERT_NE(completed, nullptr);
        if (const auto *prof = std::get_if<FrameGpuProfile>(&completed->gpuProfile)) {
            bool sawPrefilter = false;
            bool sawToneMap   = false;
            bool sawComposite = false;
            for (const auto &iv : prof->intervals) {
                if (iv.label == "scene.bloom.prefilter")
                    sawPrefilter = true;
                if (iv.label == "scene.tonemap")
                    sawToneMap = true;
                if (iv.label == "scene.bloom.composite")
                    sawComposite = true;
            }
            EXPECT_TRUE(sawPrefilter);
            EXPECT_TRUE(sawToneMap);
            EXPECT_FALSE(sawComposite);
        }
    }
}

TEST_P(PipelinePreExposureHdrGpuBlindTest, HdrPreExposureReciprocityAcrossRelativeStopsAndEv100)
{
    LiveGpuHarness harness;
    std::string    skipReason;
    if (!harness.Init(GetParam(), false, skipReason)) {
        GTEST_SKIP() << skipReason;
    }

    auto host = harness.renderer->GetResourceHost();
    ASSERT_NE(host, nullptr);
    const auto info  = harness.renderer->GetInfo();
    const auto files = TestShaderSources();
    ASSERT_NE(files, nullptr);

    const auto       quadGeo   = BuildPositionOnlyQuad(1.0f, 1.0f);
    const Uuid       meshId    = Uuid::Create();
    const Uuid       unlitId   = Uuid::Create();
    const Uuid       litId     = Uuid::Create();
    const RenderMesh mesh      = host->CreateMeshWithMetadata(quadGeo, meshId, 1u, 1u);
    auto             unlitData = BuildBuiltinMaterial(*files, info.backend, "aurora/materials/Unlit.slang", "FSMain", Name("opaque"),
                                                      Vector4{2.f, 1.f, 0.5f, 1.f}, Vector4{0.5f, 0.f, 0.f, 0.f}, false, quadGeo.semanticMask);
    auto litData = BuildBuiltinMaterial(*files, info.backend, "aurora/materials/Lit.slang", "FSMain", Name("opaque"), Vector4{0.5f, 0.35f, 0.2f, 1.f},
                                        Vector4{0.8f, 0.f, 0.f, 0.f}, false, quadGeo.semanticMask);
    const RenderMaterial   unlitMat = host->CreateMaterialWithData(std::make_shared<const RenderMaterialData>(std::move(unlitData)), unlitId, 1u, 1u);
    const RenderMaterial   litMat   = host->CreateMaterialWithData(std::make_shared<const RenderMaterialData>(std::move(litData)), litId, 1u, 1u);
    RenderMaterialInstance unlitInst     = unlitMat.CreateInstance(Uuid::Create(), 1u);
    const RenderMaterialInstance litInst = litMat.GetDefaultInstance();
    ASSERT_TRUE(mesh.IsValid() && unlitMat.IsValid() && litMat.IsValid() && unlitInst.IsValid() && litInst.IsValid());

    constexpr SceneId         kScene{0u, 1u};
    constexpr ViewportId      kVp{0u, 1u};
    constexpr ViewId          kView{0u, 1u};
    constexpr RenderEntityRef kQuadEnt{kScene, {0u, 1u}};
    constexpr uint32_t        kSize = 32u;

    ViewDesc vd{};
    vd.scene          = kScene;
    vd.output         = kVp;
    vd.cameraPosition = {0.f, 0.f, -2.f};

    {
        CreateRenderEntity ent{};
        ent.id          = kQuadEnt;
        ent.world.v[14] = 0.5f;
        ent.mesh        = RenderMeshDesc{
                   .mesh           = {{meshId, 1u, 1u}, 1u},
                   .material       = {{unlitId, 1u, 1u}, 1u},
                   .meshHandle     = mesh.GetHandle(),
                   .materialHandle = unlitInst.GetHandle(),
        };

        auto p      = std::make_unique<FramePacket>();
        p->sequence = harness.nextSeq++;
        p->commands = {
            CreateScene{kScene, {}},
            CreateViewport{kVp, {ViewportKind::OFFSCREEN, {kSize, kSize}, PixelFormat::RGBA8_UNORM, 0u}},
            CreateView{kView, vd},
            ent,
        };
        auto pipeline = CreateSceneRenderPipeline(Name("aurora.scene"), ShaderResources{.sources = files}, {});
        p->featureCommands.push_back(RegisterRenderFeature{RenderFeatureId{63u, 1u}, Name("aurora.scene"), std::move(pipeline)});
        SceneViewSettings initVs{.hdr = 1u, .environmentEnabled = 0u};
        p->extensions.push_back(SceneViewInput(Name("aurora.scene"), kVp, initVs));
        ASSERT_NE(harness.SubmitAndWait(std::move(p)), 0u);
    }

    // 1. RELATIVE_STOPS reciprocity at 0, -16 (exceeds FP16 max without pre-exposure), and +16 (below FP16 subnormal).
    const auto renderUnlitExposure = [&](float stops, float radianceScale) -> Rgba8Pixel {
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(
            unlitInst.SetVector(Name("tint"), Vector4{2.f * radianceScale, 1.f * radianceScale, 0.5f * radianceScale, 1.f})));
        SceneViewSettings vs{};
        vs.hdr                = 1u;
        vs.exposureMode       = RenderExposureMode::RELATIVE_STOPS;
        vs.exposure           = stops;
        vs.environmentEnabled = 0u;
        auto p                = std::make_unique<FramePacket>();
        p->sequence           = harness.nextSeq++;
        p->extensions.push_back(SceneViewInput(Name("aurora.scene"), kVp, vs));
        p->readbacks.push_back(kVp);
        const uint64_t seq = harness.SubmitAndWait(std::move(p));
        EXPECT_NE(seq, 0u);
        const auto *rb = harness.FindReadback(seq, kVp);
        EXPECT_NE(rb, nullptr);
        return rb ? SamplePixel(*rb, kSize / 2u, kSize / 2u) : Rgba8Pixel{};
    };

    const Rgba8Pixel refStop = renderUnlitExposure(0.f, 1.f);
    const Rgba8Pixel minus16 = renderUnlitExposure(-16.f, 65536.f);
    const Rgba8Pixel plus16  = renderUnlitExposure(16.f, 1.f / 65536.f);

    EXPECT_GT(refStop.r, refStop.g);
    EXPECT_GT(refStop.g, refStop.b);
    EXPECT_GT(refStop.b, 50u);
    for (const Rgba8Pixel px : {minus16, plus16}) {
        EXPECT_LE(std::abs(static_cast<int>(px.r) - static_cast<int>(refStop.r)), 2);
        EXPECT_LE(std::abs(static_cast<int>(px.g) - static_cast<int>(refStop.g)), 2);
        EXPECT_LE(std::abs(static_cast<int>(px.b) - static_cast<int>(refStop.b)), 2);
    }

    // 2. EV100 daylight (EV15 @ 120k lux) vs extreme EV25 (@ 120k * 1024 lux) reciprocity with Lit.slang.
    uint32_t        nextEntityIndex = 2u;
    RenderEntityRef activeLightEnt{};
    const auto      renderLitEv100 = [&](float ev100, float lux, bool replaceQuad) -> Rgba8Pixel {
        RenderLightDesc sun{};
        sun.kind      = RenderLightKind::DIRECTIONAL;
        sun.unit      = RenderLightUnit::PHOTOMETRIC;
        sun.color     = {1.f, 1.f, 1.f};
        sun.intensity = lux;
        sun.direction = {0.f, 0.f, 1.f};

        auto p      = std::make_unique<FramePacket>();
        p->sequence = harness.nextSeq++;
        if (replaceQuad) {
            p->commands.emplace_back(DestroyRenderEntity{kQuadEnt});
            CreateRenderEntity ent{};
            ent.id          = {kScene, {nextEntityIndex++, 1u}};
            ent.world.v[14] = 0.5f;
            ent.mesh        = RenderMeshDesc{
                            .mesh           = {{meshId, 1u, 1u}, 1u},
                            .material       = {{litId, 1u, 1u}, 1u},
                            .meshHandle     = mesh.GetHandle(),
                            .materialHandle = litInst.GetHandle(),
            };
            p->commands.emplace_back(std::move(ent));
        }
        if (activeLightEnt.entity.IsValid()) {
            p->commands.emplace_back(DestroyRenderEntity{activeLightEnt});
        }
        activeLightEnt = {kScene, {nextEntityIndex++, 1u}};
        p->commands.emplace_back(CreateRenderEntity{activeLightEnt, RenderIdentityMatrix(), {}, std::nullopt, nullptr, sun});
        SceneViewSettings vs{};
        vs.hdr                = 1u;
        vs.exposureMode       = RenderExposureMode::EV100;
        vs.exposure           = ev100;
        vs.environmentEnabled = 0u;
        p->extensions.push_back(SceneViewInput(Name("aurora.scene"), kVp, vs));
        p->readbacks.push_back(kVp);
        const uint64_t seq = harness.SubmitAndWait(std::move(p));
        EXPECT_NE(seq, 0u);
        const auto *rb = harness.FindReadback(seq, kVp);
        EXPECT_NE(rb, nullptr);
        return rb ? SamplePixel(*rb, kSize / 2u, kSize / 2u) : Rgba8Pixel{};
    };

    const Rgba8Pixel ev15Px = renderLitEv100(15.f, 120000.f, true);
    const Rgba8Pixel ev25Px = renderLitEv100(25.f, 120000.f * 1024.f, false);

    EXPECT_GT(ev15Px.r, ev15Px.g);
    EXPECT_GT(ev15Px.g, ev15Px.b);
    EXPECT_GT(ev15Px.b, 20u);
    EXPECT_LT(ev15Px.r, 250u);
    EXPECT_LE(std::abs(static_cast<int>(ev25Px.r) - static_cast<int>(ev15Px.r)), 2);
    EXPECT_LE(std::abs(static_cast<int>(ev25Px.g) - static_cast<int>(ev15Px.g)), 2);
    EXPECT_LE(std::abs(static_cast<int>(ev25Px.b) - static_cast<int>(ev15Px.b)), 2);
}

TEST_P(PipelinePreExposureHdrGpuBlindTest, DegenerateWorldScaleTrianglesProduceFiniteNonNanOutputInLitAndTransparent)
{
    LiveGpuHarness harness;
    std::string    skipReason;
    if (!harness.Init(GetParam(), false, skipReason)) {
        GTEST_SKIP() << skipReason;
    }

    auto host = harness.renderer->GetResourceHost();
    ASSERT_NE(host, nullptr);
    const auto info  = harness.renderer->GetInfo();
    const auto files = TestShaderSources();
    ASSERT_NE(files, nullptr);

    const auto       quadGeo = BuildPositionOnlyQuad(1.0f, 1.0f);
    const Uuid       meshId  = Uuid::Create();
    const Uuid       litId   = Uuid::Create();
    const Uuid       trnId   = Uuid::Create();
    const RenderMesh mesh    = host->CreateMeshWithMetadata(quadGeo, meshId, 1u, 1u);

    auto litData = BuildBuiltinMaterial(*files, info.backend, "aurora/materials/Lit.slang", "FSMain", Name("opaque"), Vector4{0.8f, 0.5f, 0.25f, 1.f},
                                        Vector4{0.5f, 0.f, 0.5f, 0.f}, false, quadGeo.semanticMask);
    auto trnData = BuildBuiltinMaterial(*files, info.backend, "aurora/materials/Transparent.slang", "FSTransparent", Name("transparent"),
                                        Vector4{0.8f, 0.5f, 0.25f, 0.7f}, Vector4{0.5f, 0.f, 0.5f, 0.f}, true, quadGeo.semanticMask);
    const RenderMaterial         litMat = host->CreateMaterialWithData(std::make_shared<const RenderMaterialData>(std::move(litData)), litId, 1u, 1u);
    const RenderMaterial         trnMat = host->CreateMaterialWithData(std::make_shared<const RenderMaterialData>(std::move(trnData)), trnId, 1u, 1u);
    const RenderMaterialInstance litInst = litMat.GetDefaultInstance();
    const RenderMaterialInstance trnInst = trnMat.GetDefaultInstance();
    ASSERT_TRUE(mesh.IsValid() && litMat.IsValid() && trnMat.IsValid() && litInst.IsValid() && trnInst.IsValid());

    constexpr SceneId    kScene{0u, 1u};
    constexpr ViewportId kVp{0u, 1u};
    constexpr uint32_t   kSize = 32u;

    // Tiny world scale (1e-10) paired with inverse ortho projection (1e+10) rasterizes full-screen pixels whose
    // cross(ddx(worldPos), ddy(worldPos)) underflows FP32 length^2 to 0, exercising the dCross/dMax NaN guard.
    auto registerPipelineAndScene = [&]() {
        auto p      = std::make_unique<FramePacket>();
        p->sequence = harness.nextSeq++;
        p->commands = {
            CreateScene{kScene, {}},
            CreateViewport{kVp, {ViewportKind::OFFSCREEN, {kSize, kSize}, PixelFormat::RGBA8_UNORM, 0u}},
        };
        auto pipeline = CreateSceneRenderPipeline(Name("aurora.scene"), ShaderResources{.sources = files}, {});
        p->featureCommands.push_back(RegisterRenderFeature{RenderFeatureId{63u, 1u}, Name("aurora.scene"), std::move(pipeline)});
        ASSERT_NE(harness.SubmitAndWait(std::move(p)), 0u);
    };
    registerPipelineAndScene();

    uint32_t entityCounter = 10u;
    uint32_t viewCounter   = 1u;
    for (const bool useTransparent : {false, true}) {
        for (const float worldScale : {1e-10f, 1e-4f}) {
            SCOPED_TRACE(useTransparent ? "Transparent" : "Lit");
            SCOPED_TRACE(worldScale);

            const ViewId          viewId{viewCounter++, 1u};
            const RenderEntityRef quadRef{kScene, {entityCounter++, 1u}};
            const RenderEntityRef lightRef{kScene, {entityCounter++, 1u}};

            ViewDesc vd{};
            vd.scene           = kScene;
            vd.output          = kVp;
            vd.cameraPosition  = {0.f, 0.f, -2.f};
            vd.projection      = RenderIdentityMatrix();
            vd.projection.v[0] = 1.f / worldScale;
            vd.projection.v[5] = 1.f / worldScale;

            CreateRenderEntity quadEnt{};
            quadEnt.id          = quadRef;
            quadEnt.world       = RenderIdentityMatrix();
            quadEnt.world.v[0]  = worldScale;
            quadEnt.world.v[5]  = worldScale;
            quadEnt.world.v[14] = 0.5f;
            quadEnt.mesh        = RenderMeshDesc{
                       .mesh           = {{meshId, 1u, 1u}, 1u},
                       .material       = {{useTransparent ? trnId : litId, 1u, 1u}, 1u},
                       .meshHandle     = mesh.GetHandle(),
                       .materialHandle = useTransparent ? trnInst.GetHandle() : litInst.GetHandle(),
            };

            RenderLightDesc sun{};
            sun.kind      = RenderLightKind::DIRECTIONAL;
            sun.color     = {1.f, 1.f, 1.f};
            sun.intensity = 2.f;
            sun.direction = {0.f, -1.f, 0.f};

            auto p      = std::make_unique<FramePacket>();
            p->sequence = harness.nextSeq++;
            p->commands = {
                CreateView{viewId, vd},
                quadEnt,
                CreateRenderEntity{lightRef, RenderIdentityMatrix(), {}, std::nullopt, nullptr, sun},
            };
            SceneViewSettings vs{.hdr = 1u, .environmentEnabled = 0u};
            p->extensions.push_back(SceneViewInput(Name("aurora.scene"), kVp, vs));
            p->readbacks.push_back(kVp);
            const uint64_t seq = harness.SubmitAndWait(std::move(p));
            ASSERT_NE(seq, 0u);

            const auto *rb = harness.FindReadback(seq, kVp);
            ASSERT_NE(rb, nullptr);
            const auto center = SamplePixel(*rb, kSize / 2u, kSize / 2u);
            // NaN normals would propagate through shading and sanitize to {0, 0, 0}; valid fallback produces bright warm RGB.
            EXPECT_GE(center.r, 50u);
            EXPECT_GE(center.g, 25u);
            EXPECT_GE(center.b, 10u);

            auto cleanup      = std::make_unique<FramePacket>();
            cleanup->sequence = harness.nextSeq++;
            cleanup->commands = {
                DestroyRenderEntity{quadRef},
                DestroyRenderEntity{lightRef},
                DestroyView{viewId},
            };
            ASSERT_NE(harness.SubmitAndWait(std::move(cleanup)), 0u);
        }
    }
}

#if defined(_WIN32)
INSTANTIATE_TEST_SUITE_P(Backends,
                         PipelinePreExposureHdrGpuBlindTest,
                         testing::Values(GpuBackendMode::VULKAN, GpuBackendMode::DX12),
                         [](const testing::TestParamInfo<GpuBackendMode> &info) { return BackendName(info.param); });
#else
INSTANTIATE_TEST_SUITE_P(Backends,
                         PipelinePreExposureHdrGpuBlindTest,
                         testing::Values(GpuBackendMode::VULKAN),
                         [](const testing::TestParamInfo<GpuBackendMode> &info) { return BackendName(info.param); });
#endif
