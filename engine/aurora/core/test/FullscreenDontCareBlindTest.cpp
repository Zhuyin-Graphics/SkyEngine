// Blind CPU tests for Fullscreen fullCoverage and FrameSubpassChain LoadOp::DONT_CARE semantics.

#include "graph/FrameGraphBuilder.h"

#include <aurora/rdg/FrameBindings.h>
#include <aurora/renderer/FrameSubpassChain.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace sky::aurora {
    namespace {

        struct BlindShaderRecord {
            std::shared_ptr<ShaderReflection>     reflection;
            std::shared_ptr<ShaderParameterTable> parameters;
        };

        struct BlindCoreBuildContext final : FrameGraphBuildContext {
            FrameGraphBuilder                                                                      &builder;
            BackendCapabilities                                                                     caps;
            FrameBuildInputs                                                                        inputs;
            uint32_t                                                                                nextShaderId    = 1u;
            uint32_t                                                                                rasterCallCount = 0u;
            std::unordered_map<ShaderHandle, BlindShaderRecord, BackendHandleHash<ShaderHandleTag>> shaders;

            BlindCoreBuildContext(FrameGraphBuilder &b, BackendCapabilities c) : builder(b), caps(c)
            {
            }

            ShaderHandle MakeShader(std::vector<ShaderResource> resources)
            {
                auto refl             = std::make_shared<ShaderReflection>();
                refl->protocolVersion = ShaderReflection::kProtocolVersion;
                refl->complete        = true;
                refl->kind            = ShaderReflectionKind::PROGRAM;
                refl->stages          = ShaderStageFlags(ShaderStageFlagBit::VS) | ShaderStageFlags(ShaderStageFlagBit::FS);
                refl->bindingModel    = ShaderBindingModel::VULKAN_DESCRIPTORS;
                for (const auto &r : resources) {
                    ShaderNativeBinding nb{};
                    nb.set      = r.set;
                    nb.binding  = r.binding;
                    nb.stage    = ShaderStageFlagBit::FS;
                    nb.index    = r.binding;
                    nb.category = ShaderNativeCategory::DESCRIPTOR;
                    nb.space    = r.set;
                    nb.count    = 1u;
                    refl->nativeBindings.push_back(nb);
                }
                refl->resources    = resources;
                refl->declarations = std::move(resources);
                auto        params = std::make_shared<ShaderParameterTable>();
                std::string error;
                EXPECT_TRUE(BuildShaderParameterTable(*refl, 1, {}, *params, error)) << error;
                const ShaderHandle handle{nextShaderId++, 1u};
                shaders.emplace(handle, BlindShaderRecord{refl, std::move(params)});
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.RegisterShaderMetadata(handle, refl)));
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
                return builder.GetImageDescriptor(image);
            }
            bool IsTransientImage(GraphImageHandle image) const noexcept override
            {
                return builder.IsTransientImage(image);
            }
            std::optional<FrameRenderTarget> GetOutput(ViewportId) const override
            {
                return {};
            }
            std::optional<GraphImageHandle> ResolveViewOutput(ViewOutputRef) const override
            {
                return {};
            }
            std::optional<GraphImageHandle> ResolveImage(const RenderResourceKey &) const override
            {
                return {};
            }
            std::variant<FrameError, ShaderHandle> CreateShader(const RenderTechniqueData &) override
            {
                return FrameError{FrameErrorCode::UNSUPPORTED};
            }
            std::shared_ptr<const ShaderReflection> GetShaderReflection(ShaderHandle handle) const noexcept override
            {
                const auto it = shaders.find(handle);
                return it == shaders.end() ? nullptr : it->second.reflection;
            }
            std::shared_ptr<const ShaderParameterTable> GetShaderParameterTable(ShaderHandle handle) const noexcept override
            {
                const auto it = shaders.find(handle);
                return it == shaders.end() ? nullptr : it->second.parameters;
            }
            std::variant<FrameError, SamplerHandle> CreateSampler(const Sampler::Descriptor &) override
            {
                return FrameError{FrameErrorCode::UNSUPPORTED};
            }
            std::variant<FrameError, RasterBufferRange> Upload(std::span<const std::byte>, BufferUsageFlags, uint64_t) override
            {
                return FrameError{FrameErrorCode::UNSUPPORTED};
            }
            std::variant<FrameError, RasterUniformBinding> WriteUniform(uint32_t, uint32_t, std::span<const std::byte>, ShaderResourceType) override
            {
                return FrameError{FrameErrorCode::UNSUPPORTED};
            }
            std::variant<FrameError, GraphBufferHandle> CreateBuffer(const Buffer::Descriptor &d) override
            {
                return builder.CreateTransient(d);
            }
            std::variant<FrameError, GraphImageHandle> CreateImage(const Image::Descriptor &d) override
            {
                return builder.CreateTransient(d);
            }
            FrameOperationResult Copy(BufferCopyPass p) override
            {
                return builder.Copy(std::move(p));
            }
            FrameOperationResult Copy(BufferImageCopyPass p) override
            {
                return builder.Copy(std::move(p));
            }
            FrameOperationResult Raster(FrameRasterPass p) override
            {
                ++rasterCallCount;
                return builder.Raster(std::move(p));
            }
            FrameOperationResult Compute(FrameComputePass p) override
            {
                return builder.Compute(std::move(p));
            }
            FrameOperationResult ClearImage(ClearImagePass p) override
            {
                return builder.ClearImage(std::move(p));
            }
            FrameOperationResult Export(GraphBufferExport e) override
            {
                return builder.Export(e);
            }
            FrameOperationResult Export(GraphImageHandle h) override
            {
                return builder.Export(h);
            }
        };

        ShaderResource MakeColorFetchRes(const char *name, uint32_t set, uint32_t binding, bool tileLocal, uint32_t slot, uint32_t components = 4u)
        {
            ShaderResource r;
            r.name                 = name;
            r.declarationOwner     = "core-blind/fullscreen";
            r.type                 = tileLocal ? ShaderResourceType::INPUT_ATTACHMENT : ShaderResourceType::SAMPLED_IMAGE;
            r.set                  = set;
            r.binding              = binding;
            r.count                = 1u;
            r.access               = ShaderResourceAccess::READ_ONLY;
            r.stages               = ShaderStageFlags(ShaderStageFlagBit::FS);
            r.texture              = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, components, false, false};
            r.inputAttachmentIndex = tileLocal ? slot : UINT32_MAX;
            return r;
        }

        Image::Descriptor MakeColorDesc(PixelFormat format = PixelFormat::RGBA8_UNORM, uint32_t w = 64u, uint32_t h = 64u)
        {
            Image::Descriptor d;
            d.format = format;
            d.extent = {w, h, 1u};
            d.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
            d.memory = MemoryType::GPU_ONLY;
            return d;
        }

        Image::Descriptor MakeDepthDesc(uint32_t w = 64u, uint32_t h = 64u)
        {
            Image::Descriptor d;
            d.format = PixelFormat::D32;
            d.extent = {w, h, 1u};
            d.usage  = ImageUsageFlagBit::DEPTH_STENCIL | ImageUsageFlagBit::SAMPLED;
            d.memory = MemoryType::GPU_ONLY;
            return d;
        }

        std::vector<FrameRasterPass> MakeInvalidFullscreenPasses(GraphImageHandle target, ShaderHandle shader, GraphBufferHandle buffer)
        {
            std::vector<FrameRasterPass> out;
            const auto                   makeValid = [&]() {
                FrameRasterPass p;
                p.color = target;
                p.load  = LoadOp::DONT_CARE;
                p.store = StoreOp::STORE;
                RasterDraw d;
                d.shader  = shader;
                d.command = {3u, 1u, 0u, 0u};
                p.draws.push_back(d);
                return p;
            };

            // 0 draws
            {
                auto p = makeValid();
                p.draws.clear();
                out.push_back(std::move(p));
            }
            // 2 draws
            {
                auto p = makeValid();
                p.draws.push_back(p.draws.front());
                out.push_back(std::move(p));
            }
            // vertexCount != 3
            for (const uint32_t vc : {0u, 1u, 2u, 4u, 6u}) {
                auto p                         = makeValid();
                p.draws[0].command.vertexCount = vc;
                out.push_back(std::move(p));
            }
            // instanceCount != 1
            for (const uint32_t ic : {0u, 2u}) {
                auto p                           = makeValid();
                p.draws[0].command.instanceCount = ic;
                out.push_back(std::move(p));
            }
            // firstVertex != 0
            {
                auto p                         = makeValid();
                p.draws[0].command.firstVertex = 1u;
                out.push_back(std::move(p));
            }
            // firstInstance != 0
            {
                auto p                           = makeValid();
                p.draws[0].command.firstInstance = 1u;
                out.push_back(std::move(p));
            }
            // non-empty vertex streams
            {
                auto p = makeValid();
                p.draws[0].vertices.push_back({{buffer, 0u, 16u}, 16u});
                out.push_back(std::move(p));
            }
            // indexed draw
            {
                auto p             = makeValid();
                p.draws[0].indexed = RasterIndexedDraw{{buffer, 0u, 12u}, IndexType::U32, CmdDrawIndexed{3u, 1u, 0u, 0, 0u}};
                out.push_back(std::move(p));
            }
            // indirect draw
            {
                auto p              = makeValid();
                p.draws[0].indirect = RasterIndirectDraw{{buffer, 0u, 16u}, 1u, 0u};
                out.push_back(std::move(p));
            }
            return out;
        }

        // ---- 1. FrameGraphBuilder::Fullscreen ----

        TEST(FullscreenDontCareBlindTest, FrameGraphBuilderFullscreenSetsFullCoverageAndAllowsDontCare)
        {
            for (const PixelFormat fmt : {PixelFormat::RGBA8_UNORM, PixelFormat::R11G11B10_UFLOAT}) {
                SCOPED_TRACE(static_cast<uint32_t>(fmt));
                FrameGraphBuilder  builder;
                const auto         img0 = std::get<GraphImageHandle>(builder.CreateTransient(MakeColorDesc(fmt, 32u, 16u)));
                const auto         img1 = std::get<GraphImageHandle>(builder.CreateTransient(MakeColorDesc(PixelFormat::RGBA8_UNORM, 32u, 16u)));
                const ShaderHandle empty{1u, 1u};
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
                    builder.RegisterShaderMetadata(empty, std::make_shared<const ShaderReflection>())));

                ShaderReflection sampleRefl;
                sampleRefl.resources.push_back(MakeColorFetchRes("gSrc", 0u, 0u, false, 0u, 4u));
                sampleRefl.declarations = sampleRefl.resources;
                const ShaderHandle sampleShader{2u, 1u};
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
                    builder.RegisterShaderMetadata(sampleShader, std::make_shared<const ShaderReflection>(sampleRefl))));

                FrameRasterPass fsPass;
                fsPass.color = img0;
                fsPass.load  = LoadOp::DONT_CARE;
                fsPass.store = StoreOp::STORE;
                EXPECT_FALSE(fsPass.fullCoverage);
                RasterDraw draw;
                draw.shader          = empty;
                draw.command         = {3u, 1u, 0u, 0u};
                draw.blend.writeMask = fmt == PixelFormat::R11G11B10_UFLOAT ? 0x7u : 0xFu;
                fsPass.draws.push_back(draw);
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Fullscreen(std::move(fsPass))));

                // Downstream pass reads img0 to confirm LoadOp::DONT_CARE defined it.
                RasterDraw sampleDraw;
                sampleDraw.shader  = sampleShader;
                sampleDraw.command = {3u, 1u, 0u, 0u};
                RasterBindingDraft draft;
                draft.images.push_back({0u, 0u, img0, {}});
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(sampleDraw, sampleRefl, std::move(draft))));

                FrameRasterPass readPass;
                readPass.color = img1;
                readPass.load  = LoadOp::DONT_CARE;
                readPass.store = StoreOp::STORE;
                readPass.draws.push_back(std::move(sampleDraw));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Fullscreen(std::move(readPass))));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(img1)));

                auto frozen = builder.Freeze();
                ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
                const auto &graph = *std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
                ASSERT_EQ(graph.GetData().passes.size(), 2u);
                EXPECT_TRUE(std::get<FrameRasterPass>(graph.GetData().passes[0]).fullCoverage);
                EXPECT_EQ(std::get<FrameRasterPass>(graph.GetData().passes[0]).load, LoadOp::DONT_CARE);
                EXPECT_TRUE(std::get<FrameRasterPass>(graph.GetData().passes[1]).fullCoverage);

                const auto analyzed = AnalyzeFrameGraph(graph);
                ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed))
                    << (std::holds_alternative<FrameError>(analyzed) ? std::get<FrameError>(analyzed).message : "");
                EXPECT_EQ(std::get<FrameGraphAnalysis>(analyzed).livePasses, (std::vector<uint32_t>{0u, 1u}));
            }

            // Control: FrameGraphBuilder::Raster does NOT auto-set fullCoverage, so LoadOp::DONT_CARE fails analysis.
            {
                FrameGraphBuilder  builder;
                const auto         img = std::get<GraphImageHandle>(builder.CreateTransient(MakeColorDesc()));
                const ShaderHandle empty{10u, 1u};
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
                    builder.RegisterShaderMetadata(empty, std::make_shared<const ShaderReflection>())));
                FrameRasterPass pass;
                pass.color = img;
                pass.load  = LoadOp::DONT_CARE;
                pass.store = StoreOp::STORE;
                pass.draws.push_back(RasterDraw{empty, {}, {3u, 1u, 0u, 0u}, {}});
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(img)));

                const auto frozen = builder.Freeze();
                ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
                const auto &graph = *std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
                EXPECT_FALSE(std::get<FrameRasterPass>(graph.GetData().passes[0]).fullCoverage);
                EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(graph)));
            }
        }

        TEST(FullscreenDontCareBlindTest, FrameGraphBuilderFullscreenRejectsAllNonFullscreenDraws)
        {
            FrameGraphBuilder  builder;
            const auto         img = std::get<GraphImageHandle>(builder.CreateTransient(MakeColorDesc()));
            const auto         buf = std::get<GraphBufferHandle>(builder.CreateTransient(
                {64u, BufferUsageFlagBit::VERTEX | BufferUsageFlagBit::INDEX | BufferUsageFlagBit::INDIRECT, MemoryType::GPU_ONLY}));
            const ShaderHandle empty{1u, 1u};
            ASSERT_TRUE(
                std::holds_alternative<FrameOperationComplete>(builder.RegisterShaderMetadata(empty, std::make_shared<const ShaderReflection>())));

            const auto invalidPasses = MakeInvalidFullscreenPasses(img, empty, buf);
            for (size_t i = 0u; i < invalidPasses.size(); ++i) {
                SCOPED_TRACE(i);
                const auto res = builder.Fullscreen(invalidPasses[i]);
                ASSERT_TRUE(std::holds_alternative<FrameError>(res));
                EXPECT_EQ(std::get<FrameError>(res).code, FrameErrorCode::INVALID_ARGUMENT);
                EXPECT_EQ(builder.GetPassCount(), 0u);
            }
        }

        // ---- 2. FrameGraphDeclarations::Fullscreen & SubmitFullscreen ----

        TEST(FullscreenDontCareBlindTest, FrameGraphDeclarationsFullscreenAndSubmitFullscreenSetFullCoverageAndValidate)
        {
            for (const bool viaHelper : {false, true}) {
                SCOPED_TRACE(viaHelper ? "SubmitFullscreen" : "FrameGraphDeclarations::Fullscreen");
                FrameGraphBuilder     builder;
                BlindCoreBuildContext ctx(builder, {});
                const auto            img = std::get<GraphImageHandle>(ctx.CreateImage(MakeColorDesc(PixelFormat::R11G11B10_UFLOAT)));
                const auto            buf = std::get<GraphBufferHandle>(ctx.CreateBuffer(
                    {64u, BufferUsageFlagBit::VERTEX | BufferUsageFlagBit::INDEX | BufferUsageFlagBit::INDIRECT, MemoryType::GPU_ONLY}));
                const auto            sh  = ctx.MakeShader({});

                // All invalid fullscreen shapes are rejected before Raster(...) is called.
                const auto invalidPasses = MakeInvalidFullscreenPasses(img, sh, buf);
                for (size_t i = 0u; i < invalidPasses.size(); ++i) {
                    const auto res = viaHelper ? SubmitFullscreen(ctx, invalidPasses[i]) : ctx.Fullscreen(invalidPasses[i]);
                    ASSERT_TRUE(std::holds_alternative<FrameError>(res)) << "invalid index=" << i;
                    EXPECT_EQ(std::get<FrameError>(res).code, FrameErrorCode::INVALID_ARGUMENT);
                }
                EXPECT_EQ(ctx.rasterCallCount, 0u);

                // Valid fullscreen pass with LoadOp::DONT_CARE sets fullCoverage=true and analyzes cleanly.
                FrameRasterPass pass;
                pass.color = img;
                pass.load  = LoadOp::DONT_CARE;
                pass.store = StoreOp::STORE;
                RasterDraw draw;
                draw.shader          = sh;
                draw.command         = {3u, 1u, 0u, 0u};
                draw.blend.writeMask = 0x7u;
                pass.draws.push_back(std::move(draw));

                const auto ok = viaHelper ? SubmitFullscreen(ctx, std::move(pass)) : ctx.Fullscreen(std::move(pass));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ok));
                EXPECT_EQ(ctx.rasterCallCount, 1u);
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx.Export(img)));

                const auto frozen = builder.Freeze();
                ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
                const auto &graph = *std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
                ASSERT_EQ(graph.GetData().passes.size(), 1u);
                EXPECT_TRUE(std::get<FrameRasterPass>(graph.GetData().passes[0]).fullCoverage);
                EXPECT_EQ(std::get<FrameRasterPass>(graph.GetData().passes[0]).load, LoadOp::DONT_CARE);
                const auto analyzed = AnalyzeFrameGraph(graph);
                ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed))
                    << (std::holds_alternative<FrameError>(analyzed) ? std::get<FrameError>(analyzed).message : "");
            }
        }

        // ---- 3. FrameSubpassChain fullCoverage & Non-TBDR Ping-Pong LoadOp::DONT_CARE ----

        TEST(FullscreenDontCareBlindTest, FrameSubpassChainSetsFullCoverageOnlyForAllFullscreenNonEmptySubpasses)
        {
            for (const bool tbdr : {false, true}) {
                SCOPED_TRACE(tbdr ? "TBDR" : "NonTBDR");
                FrameGraphBuilder   builder;
                BackendCapabilities caps;
                caps.supportsMemoryless    = tbdr;
                caps.supportsTileLocalRead = tbdr;
                BlindCoreBuildContext ctx(builder, caps);

                const auto a      = std::get<GraphImageHandle>(ctx.CreateImage(MakeColorDesc()));
                const auto b      = std::get<GraphImageHandle>(ctx.CreateImage(MakeColorDesc()));
                const auto c      = std::get<GraphImageHandle>(ctx.CreateImage(MakeColorDesc()));
                const auto d      = std::get<GraphImageHandle>(ctx.CreateImage(MakeColorDesc()));
                const auto e      = std::get<GraphImageHandle>(ctx.CreateImage(MakeColorDesc()));
                const auto shader = ctx.MakeShader({});

                FrameSubpassChain chain(ctx);
                // 0: Non-fullscreen Draw -> fullCoverage == false.
                chain.Append(a).Draw(RasterDraw{shader, {}, {3u, 1u, 0u, 0u}, {}}).NextSubpass();
                // 1: Single Fullscreen -> fullCoverage == true.
                chain.Append(b).Fullscreen(RasterDraw{shader, {}, {3u, 1u, 0u, 0u}, {}}).NextSubpass();
                // 2: Two Fullscreen draws -> fullCoverage == true.
                chain.Append(c)
                    .Fullscreen(RasterDraw{shader, {}, {3u, 1u, 0u, 0u}, {}})
                    .Fullscreen(RasterDraw{shader, {}, {3u, 1u, 0u, 0u}, {}})
                    .NextSubpass();
                // 3: Mixed Fullscreen + Draw -> fullCoverage == false.
                chain.Append(d)
                    .Fullscreen(RasterDraw{shader, {}, {3u, 1u, 0u, 0u}, {}})
                    .Draw(RasterDraw{shader, {}, {3u, 1u, 0u, 0u}, {}})
                    .NextSubpass();
                // 4: Empty draws (clear-only subpass) -> fullCoverage == false.
                chain.Append(e);

                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(chain.End()));
                const auto frozen = builder.Freeze();
                ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
                const auto &graph = *std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
                ASSERT_EQ(graph.GetData().passes.size(), 5u);
                EXPECT_FALSE(std::get<FrameRasterPass>(graph.GetData().passes[0]).fullCoverage);
                EXPECT_TRUE(std::get<FrameRasterPass>(graph.GetData().passes[1]).fullCoverage);
                EXPECT_TRUE(std::get<FrameRasterPass>(graph.GetData().passes[2]).fullCoverage);
                EXPECT_FALSE(std::get<FrameRasterPass>(graph.GetData().passes[3]).fullCoverage);
                EXPECT_FALSE(std::get<FrameRasterPass>(graph.GetData().passes[4]).fullCoverage);
            }
        }

        TEST(FullscreenDontCareBlindTest, FrameSubpassChainNonTbdrPingPongEmitsDontCareForEligibleFullscreenDraw)
        {
            struct EligibleCase {
                PixelFormat format;
                uint8_t     writeMask;
                bool        explicitScissor;
                bool        precededByBlendedDraw;
            };
            const std::array<EligibleCase, 5> cases{{
                {PixelFormat::RGBA16_SFLOAT, 0xFu, false, false},
                {PixelFormat::RGBA16_SFLOAT, 0xFu, true, false},
                {PixelFormat::R11G11B10_UFLOAT, 0x7u, false, false},
                {PixelFormat::R11G11B10_UFLOAT, 0x7u, true, false},
                {PixelFormat::RGBA8_UNORM, 0xFu, false, true},
            }};

            for (size_t i = 0u; i < cases.size(); ++i) {
                SCOPED_TRACE(i);
                const auto           &tc = cases[i];
                FrameGraphBuilder     builder;
                BackendCapabilities   dxCaps; // supportsTileLocalRead == false
                BlindCoreBuildContext ctx(builder, dxCaps);

                const auto       hdr = std::get<GraphImageHandle>(ctx.CreateImage(MakeColorDesc(tc.format, 64u, 64u)));
                ShaderReflection schema;
                schema.resources      = {MakeColorFetchRes("gHdr", 1u, 0u, false, 0u, 4u)};
                schema.declarations   = schema.resources;
                const auto baseShader = ctx.MakeShader({});
                const auto rwShader   = ctx.MakeShader(schema.resources);

                PassResourceBindings bindings(schema);
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(bindings.Fetch(Name("gHdr"), hdr)));
                const PassResourceBindings *groups[]{&bindings};

                RasterDraw fullDraw;
                fullDraw.shader          = rwShader;
                fullDraw.command         = {3u, 1u, 0u, 0u};
                fullDraw.blend.blendEn   = false;
                fullDraw.blend.writeMask = tc.writeMask;
                if (tc.explicitScissor) {
                    fullDraw.scissor = {{0, 0}, {64u, 64u}};
                }

                FrameSubpassChain chain(ctx);
                chain.Append(hdr).Draw(RasterDraw{baseShader, {}, {3u, 1u, 0u, 0u}, {}});
                chain.Fetch(hdr).Append(hdr);
                if (tc.precededByBlendedDraw) {
                    RasterDraw blended    = fullDraw;
                    blended.blend.blendEn = true;
                    chain.Fullscreen(std::move(blended), groups);
                }
                chain.Fullscreen(std::move(fullDraw), groups);

                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(chain.End()));
                const auto redirected = chain.Resolve(hdr);
                EXPECT_NE(redirected, hdr);
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx.Export(redirected)));

                const auto frozen = builder.Freeze();
                ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
                const auto &graph = *std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
                ASSERT_EQ(graph.GetData().passes.size(), 2u);
                const auto &pingPong = std::get<FrameRasterPass>(graph.GetData().passes[1]);
                EXPECT_TRUE(pingPong.fullCoverage);
                ASSERT_EQ(pingPong.colors.size(), 1u);
                EXPECT_EQ(pingPong.colors[0].image, redirected);
                EXPECT_EQ(pingPong.colors[0].load, LoadOp::DONT_CARE);
                EXPECT_EQ(pingPong.colors[0].store, StoreOp::STORE);

                const auto analyzed = AnalyzeFrameGraph(graph);
                ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed))
                    << (std::holds_alternative<FrameError>(analyzed) ? std::get<FrameError>(analyzed).message : "");
            }

            // TBDR Fetch+Append stays in-place with LoadOp::LOAD and fullCoverage == true.
            {
                FrameGraphBuilder   builder;
                BackendCapabilities tbdrCaps;
                tbdrCaps.supportsMemoryless    = true;
                tbdrCaps.supportsTileLocalRead = true;
                BlindCoreBuildContext ctx(builder, tbdrCaps);

                const auto       hdr = std::get<GraphImageHandle>(ctx.CreateImage(MakeColorDesc(PixelFormat::R11G11B10_UFLOAT, 64u, 64u)));
                ShaderReflection schema;
                schema.resources      = {MakeColorFetchRes("gHdr", 1u, 0u, false, 0u, 4u)};
                schema.declarations   = schema.resources;
                const auto baseShader = ctx.MakeShader({});
                const auto rwShader   = ctx.MakeShader({MakeColorFetchRes("gHdr", 1u, 0u, true, 0u, 4u)});

                PassResourceBindings bindings(schema);
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(bindings.Fetch(Name("gHdr"), hdr)));
                const PassResourceBindings *groups[]{&bindings};

                FrameSubpassChain chain(ctx);
                chain.Append(hdr).Draw(RasterDraw{baseShader, {}, {3u, 1u, 0u, 0u}, {}});
                chain.Fetch(hdr).Append(hdr).Fullscreen(RasterDraw{rwShader, {}, {3u, 1u, 0u, 0u}, {}}, groups);

                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(chain.End()));
                EXPECT_EQ(chain.Resolve(hdr), hdr);
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx.Export(hdr)));

                const auto frozen = builder.Freeze();
                ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
                const auto &graph = *std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
                ASSERT_EQ(graph.GetData().passes.size(), 2u);
                const auto &inPlace = std::get<FrameRasterPass>(graph.GetData().passes[1]);
                EXPECT_TRUE(inPlace.fullCoverage);
                EXPECT_EQ(inPlace.colors[0].load, LoadOp::LOAD);
                EXPECT_TRUE(std::holds_alternative<FrameGraphAnalysis>(AnalyzeFrameGraph(graph)));
            }
        }

        TEST(FullscreenDontCareBlindTest, FrameSubpassChainNonTbdrPingPongRetainsClearWhenUnsafe)
        {
            enum class UnsafeMode : uint8_t {
                DEFAULT_BLEND = 0,
                PER_RT_BLEND,
                DEPTH_TEST,
                PARTIAL_MASK_RGBA8,
                PARTIAL_MASK_R11G11B10,
                ZERO_MASK,
            };

            for (const UnsafeMode mode : {UnsafeMode::DEFAULT_BLEND, UnsafeMode::PER_RT_BLEND, UnsafeMode::DEPTH_TEST, UnsafeMode::PARTIAL_MASK_RGBA8,
                                          UnsafeMode::PARTIAL_MASK_R11G11B10, UnsafeMode::ZERO_MASK}) {
                SCOPED_TRACE(static_cast<uint32_t>(mode));
                FrameGraphBuilder     builder;
                BackendCapabilities   dxCaps; // supportsTileLocalRead == false
                BlindCoreBuildContext ctx(builder, dxCaps);

                const PixelFormat fmt   = mode == UnsafeMode::PARTIAL_MASK_R11G11B10 ? PixelFormat::R11G11B10_UFLOAT : PixelFormat::RGBA8_UNORM;
                const auto        hdr   = std::get<GraphImageHandle>(ctx.CreateImage(MakeColorDesc(fmt, 64u, 64u)));
                const auto        depth = std::get<GraphImageHandle>(ctx.CreateImage(MakeDepthDesc(64u, 64u)));

                ShaderReflection schema;
                schema.resources      = {MakeColorFetchRes("gHdr", 1u, 0u, false, 0u, 4u)};
                schema.declarations   = schema.resources;
                const auto baseShader = ctx.MakeShader({});
                const auto rwShader   = ctx.MakeShader(schema.resources);

                PassResourceBindings bindings(schema);
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(bindings.Fetch(Name("gHdr"), hdr)));
                const PassResourceBindings *groups[]{&bindings};

                RasterDraw draw;
                draw.shader  = rwShader;
                draw.command = {3u, 1u, 0u, 0u};
                switch (mode) {
                case UnsafeMode::DEFAULT_BLEND: draw.blend.blendEn = true; break;
                case UnsafeMode::PER_RT_BLEND: {
                    BlendState bs{};
                    bs.blendEn       = true;
                    bs.writeMask     = 0xFu;
                    draw.blendStates = {bs};
                    break;
                }
                case UnsafeMode::DEPTH_TEST: draw.depth.test = true; break;
                case UnsafeMode::PARTIAL_MASK_RGBA8: draw.blend.writeMask = 0x7u; break;
                case UnsafeMode::PARTIAL_MASK_R11G11B10: draw.blend.writeMask = 0x3u; break;
                case UnsafeMode::ZERO_MASK: draw.blend.writeMask = 0x0u; break;
                }

                FrameSubpassChain chain(ctx);
                if (mode == UnsafeMode::DEPTH_TEST) {
                    chain.Append(hdr).Depth(depth, LoadOp::CLEAR).Draw(RasterDraw{baseShader, {}, {3u, 1u, 0u, 0u}, {}});
                    chain.Fetch(hdr).Append(hdr).Depth(depth, LoadOp::LOAD).Fullscreen(std::move(draw), groups);
                } else {
                    chain.Append(hdr).Draw(RasterDraw{baseShader, {}, {3u, 1u, 0u, 0u}, {}});
                    chain.Fetch(hdr).Append(hdr).Fullscreen(std::move(draw), groups);
                }

                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(chain.End()));
                const auto redirected = chain.Resolve(hdr);
                EXPECT_NE(redirected, hdr);
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx.Export(redirected)));

                const auto frozen = builder.Freeze();
                ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
                const auto &graph = *std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen);
                ASSERT_EQ(graph.GetData().passes.size(), 2u);
                const auto &pingPong = std::get<FrameRasterPass>(graph.GetData().passes[1]);
                ASSERT_EQ(pingPong.colors.size(), 1u);
                EXPECT_EQ(pingPong.colors[0].load, LoadOp::CLEAR);

                // Retained LoadOp::CLEAR keeps the frame graph valid under AnalyzeFrameGraph.
                const auto analyzed = AnalyzeFrameGraph(graph);
                ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed))
                    << (std::holds_alternative<FrameError>(analyzed) ? std::get<FrameError>(analyzed).message : "");
            }

            // Partial scissor on non-TBDR Fetch+Append is explicitly rejected as UNSUPPORTED.
            {
                FrameGraphBuilder     builder;
                BackendCapabilities   dxCaps;
                BlindCoreBuildContext ctx(builder, dxCaps);

                const auto       hdr = std::get<GraphImageHandle>(ctx.CreateImage(MakeColorDesc(PixelFormat::RGBA8_UNORM, 64u, 64u)));
                ShaderReflection schema;
                schema.resources      = {MakeColorFetchRes("gHdr", 1u, 0u, false, 0u, 4u)};
                schema.declarations   = schema.resources;
                const auto baseShader = ctx.MakeShader({});
                const auto rwShader   = ctx.MakeShader(schema.resources);

                PassResourceBindings bindings(schema);
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(bindings.Fetch(Name("gHdr"), hdr)));
                const PassResourceBindings *groups[]{&bindings};

                RasterDraw partialDraw;
                partialDraw.shader  = rwShader;
                partialDraw.command = {3u, 1u, 0u, 0u};
                partialDraw.scissor = {{0, 0}, {32u, 64u}};

                FrameSubpassChain chain(ctx);
                chain.Append(hdr).Draw(RasterDraw{baseShader, {}, {3u, 1u, 0u, 0u}, {}});
                chain.Fetch(hdr).Append(hdr).Fullscreen(std::move(partialDraw), groups);
                const auto res = chain.End();
                ASSERT_TRUE(std::holds_alternative<FrameError>(res));
                EXPECT_EQ(std::get<FrameError>(res).code, FrameErrorCode::UNSUPPORTED);
            }
        }

    } // namespace
} // namespace sky::aurora
