// Blind CPU contract tests for harden-aurora-rhi-tbdr-formats.

#include <aurora/backend/IFrameContext.h>
#include <aurora/rdg/FrameBindings.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/rhi/Core.h>
#include <aurora/rhi/Device.h>
#include <aurora/rhi/VulkanConfig.h>
#include <common/MockRenderBackend.h>
#include <common/RenderPassPlanner.h>
#include <core/platform/Platform.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#if !defined(SKY_PLATFORM_IOS)
    #include "VulkanDeviceCapabilities.h"
#endif

namespace sky::aurora {
    namespace {

        constexpr uint64_t kGraphId = 77u;

        uint32_t gNextHandleId = 100u;

        BufferHandle NextBufferHandle()
        {
            return BufferHandle{gNextHandleId++, 1u};
        }

        ImageHandle NextImageHandle()
        {
            return ImageHandle{gNextHandleId++, 1u};
        }

        ShaderHandle RegisterShader(FrameGraphData &data, ShaderReflection reflection)
        {
            const ShaderHandle handle{gNextHandleId++, 1u};
            data.shaders.push_back({handle, std::make_shared<const ShaderReflection>(std::move(reflection))});
            return handle;
        }

        SamplerHandle RegisterSampler(FrameGraphData &data, const BackendSamplerDesc &desc)
        {
            const SamplerHandle handle{gNextHandleId++, 1u};
            data.samplers.push_back({handle, desc});
            return handle;
        }

        FrameGraphImage MakeTransientImage(PixelFormat     format,
                                           uint32_t        width   = 8u,
                                           uint32_t        height  = 8u,
                                           ImageUsageFlags usage   = ImageUsageFlagBit::RENDER_TARGET,
                                           SampleCount     samples = SampleCount::X1)
        {
            FrameGraphImage img;
            img.transient          = true;
            img.initial            = ImageLayout::UNDEFINED;
            img.final              = ImageLayout::GENERAL;
            img.descriptor.format  = format;
            img.descriptor.extent  = {width, height, 1u};
            img.descriptor.samples = samples;
            img.descriptor.usage   = usage;
            img.descriptor.memory  = MemoryType::GPU_ONLY;
            return img;
        }

        FrameGraphImage MakeImportedImage(PixelFormat     format,
                                          uint32_t        width   = 8u,
                                          uint32_t        height  = 8u,
                                          ImageUsageFlags usage   = ImageUsageFlagBit::RENDER_TARGET,
                                          SampleCount     samples = SampleCount::X1)
        {
            FrameGraphImage img;
            img.image              = NextImageHandle();
            img.transient          = false;
            img.initial            = ImageLayout::UNDEFINED;
            img.final              = ImageLayout::TRANSFER_SRC;
            img.descriptor.format  = format;
            img.descriptor.extent  = {width, height, 1u};
            img.descriptor.samples = samples;
            img.descriptor.usage   = usage;
            img.descriptor.memory  = MemoryType::GPU_ONLY;
            return img;
        }

        FrameGraphData MakeSamplingGraph(PixelFormat                              sourceFormat,
                                         bool                                     compute,
                                         ShaderScalarType                         scalarType,
                                         uint32_t                                 components,
                                         const std::optional<BackendSamplerDesc> &sampler,
                                         bool                                     storageImage = false)
        {
            FrameGraphData data;
            data.images.push_back(MakeTransientImage(PixelFormat::RGBA8_UNORM, 8u, 8u, ImageUsageFlagBit::RENDER_TARGET));

            ImageUsageFlags srcUsage = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
            if (storageImage) {
                srcUsage |= ImageUsageFlagBit::STORAGE;
            }
            data.images.push_back(MakeTransientImage(sourceFormat, 8u, 8u, srcUsage));

            FrameRasterPass initSource;
            initSource.color = {kGraphId, 1u};
            initSource.load  = LoadOp::CLEAR;
            initSource.store = StoreOp::STORE;
            data.passes.push_back(std::move(initSource));

            const ShaderStageFlags stages = compute ? ShaderStageFlagBit::CS : ShaderStageFlagBit::FS;
            ShaderReflection       refl;
            ShaderResource         tex;
            tex.name             = "Source";
            tex.set              = 0u;
            tex.binding          = 0u;
            tex.count            = 1u;
            tex.type             = storageImage ? ShaderResourceType::STORAGE_IMAGE : ShaderResourceType::SAMPLED_IMAGE;
            tex.access           = storageImage ? ShaderResourceAccess::READ_WRITE : ShaderResourceAccess::READ_ONLY;
            tex.stages           = stages;
            tex.texture          = {ShaderTextureDimension::D2, scalarType, components, false, false};
            tex.declarationOwner = "rhi-blind/r11g11b10";
            refl.resources.push_back(tex);
            if (sampler.has_value()) {
                ShaderResource samp;
                samp.name             = "Sampler";
                samp.set              = 0u;
                samp.binding          = 1u;
                samp.count            = 1u;
                samp.type             = ShaderResourceType::SAMPLER;
                samp.sampler          = ShaderSamplerType::REGULAR;
                samp.stages           = stages;
                samp.declarationOwner = "rhi-blind/r11g11b10";
                refl.resources.push_back(samp);
            }
            refl.declarations = refl.resources;

            if (compute) {
                refl.threadGroupSize[0] = refl.threadGroupSize[1] = refl.threadGroupSize[2] = 1u;
                FrameComputePass pass;
                pass.shader     = RegisterShader(data, std::move(refl));
                pass.sideEffect = true;
                ComputeBindingDraft bindings;
                FrameImageBinding   imgBinding;
                imgBinding.set     = 0u;
                imgBinding.binding = 0u;
                imgBinding.image   = {kGraphId, 1u};
                imgBinding.kind    = storageImage ? FrameImageBindingKind::STORAGE : FrameImageBindingKind::SAMPLED;
                imgBinding.access  = storageImage ? FrameAccessMode::WRITE : FrameAccessMode::READ;
                bindings.images.push_back(imgBinding);
                if (sampler.has_value()) {
                    bindings.samplers.push_back({0u, 1u, RegisterSampler(data, *sampler)});
                }
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(pass, std::move(bindings))));
                data.passes.push_back(std::move(pass));
            } else {
                const ShaderReflection shaderRefl = refl;
                RasterDraw             draw;
                draw.shader         = RegisterShader(data, std::move(refl));
                draw.command        = {3u, 1u, 0u, 0u};
                draw.scissor.extent = {8u, 8u};
                RasterBindingDraft bindings;
                bindings.images.push_back({0u, 0u, {kGraphId, 1u}, {}});
                if (sampler.has_value()) {
                    bindings.samplers.push_back({0u, 1u, RegisterSampler(data, *sampler)});
                }
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, shaderRefl, std::move(bindings))));
                FrameRasterPass pass;
                pass.color      = {kGraphId, 0u};
                pass.sideEffect = true;
                pass.draws.push_back(std::move(draw));
                data.passes.push_back(std::move(pass));
            }
            return data;
        }

        FrameGraphData MakeFullCoverageSingleColorGraph(PixelFormat format, Extent2D extent, bool exportDirect, bool downstreamSample)
        {
            FrameGraphData data;
            data.images.push_back(
                MakeTransientImage(format, extent.width, extent.height, ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED));

            const ShaderHandle emptyShader = RegisterShader(data, ShaderReflection{});
            RasterDraw         draw;
            draw.shader  = emptyShader;
            draw.command = {3u, 1u, 0u, 0u};

            FrameRasterPass writePass;
            writePass.color        = {kGraphId, 0u};
            writePass.load         = LoadOp::DONT_CARE;
            writePass.store        = StoreOp::STORE;
            writePass.fullCoverage = true;
            writePass.draws.push_back(draw);
            data.passes.push_back(std::move(writePass));

            if (downstreamSample) {
                data.images.push_back(MakeTransientImage(PixelFormat::RGBA8_UNORM, extent.width, extent.height, ImageUsageFlagBit::RENDER_TARGET));

                ShaderReflection refl;
                ShaderResource   tex;
                tex.name             = "gSource";
                tex.set              = 0u;
                tex.binding          = 0u;
                tex.count            = 1u;
                tex.type             = ShaderResourceType::SAMPLED_IMAGE;
                tex.access           = ShaderResourceAccess::READ_ONLY;
                tex.stages           = ShaderStageFlagBit::FS;
                tex.texture          = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, GetImageFormatInfo(format).components, false, false};
                tex.declarationOwner = "rhi-blind/full-coverage";
                refl.resources.push_back(tex);
                refl.declarations = refl.resources;

                const ShaderReflection sampleRefl = refl;
                RasterDraw             sampleDraw;
                sampleDraw.shader  = RegisterShader(data, std::move(refl));
                sampleDraw.command = {3u, 1u, 0u, 0u};
                RasterBindingDraft bindings;
                bindings.images.push_back({0u, 0u, {kGraphId, 0u}, {}});
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(sampleDraw, sampleRefl, std::move(bindings))));

                FrameRasterPass readPass;
                readPass.color = {kGraphId, 1u};
                readPass.load  = LoadOp::CLEAR;
                readPass.store = StoreOp::STORE;
                readPass.draws.push_back(std::move(sampleDraw));
                data.passes.push_back(std::move(readPass));
                data.imageExports.push_back({kGraphId, 1u});
            }

            if (exportDirect) {
                data.imageExports.push_back({kGraphId, 0u});
            }
            return data;
        }

        // ---- 1. PixelFormat::R11G11B10_UFLOAT Metadata, Ordinals, Views & MockBackend ----

        TEST(RhiTbdrFormatsBlindTest, R11G11B10EnumOrderingMetadataAndViews)
        {
            // Verify existing serialized enum ordinals did not shift.
            EXPECT_EQ(static_cast<uint32_t>(PixelFormat::UNDEFINED), 0u);
            EXPECT_EQ(static_cast<uint32_t>(PixelFormat::RGBA8_UNORM), 4u);
            EXPECT_EQ(static_cast<uint32_t>(PixelFormat::RGBA16_SFLOAT), 13u);
            EXPECT_EQ(static_cast<uint32_t>(PixelFormat::R32_SFLOAT), 14u);
            EXPECT_EQ(static_cast<uint32_t>(PixelFormat::RGBA32_SFLOAT), 17u);
            EXPECT_EQ(static_cast<uint32_t>(PixelFormat::D32), 22u);
            EXPECT_EQ(static_cast<uint32_t>(PixelFormat::ASTC_12x12_SRGB_BLOCK), 54u);
            EXPECT_EQ(static_cast<uint32_t>(PixelFormat::ASTC_6x6_SRGB_BLOCK), 56u);

            // R11G11B10_UFLOAT must be appended immediately before PixelFormat::MAX.
            EXPECT_LT(PixelFormat::R11G11B10_UFLOAT, PixelFormat::MAX);
            EXPECT_EQ(static_cast<uint32_t>(PixelFormat::R11G11B10_UFLOAT), 57u);
            EXPECT_EQ(static_cast<uint32_t>(PixelFormat::R11G11B10_UFLOAT) + 1u, static_cast<uint32_t>(PixelFormat::MAX));

            const auto &info = GetImageFormatInfo(PixelFormat::R11G11B10_UFLOAT);
            EXPECT_EQ(info.components, 3u);
            EXPECT_EQ(info.blockSize, 4u);
            EXPECT_EQ(info.blockWidth, 1u);
            EXPECT_EQ(info.blockHeight, 1u);
            EXPECT_FALSE(info.isCompressed);
            EXPECT_FALSE(info.hasDepth);
            EXPECT_FALSE(info.hasStencil);

            EXPECT_EQ(GetImageRowPitch(PixelFormat::R11G11B10_UFLOAT, 0u), 0u);
            EXPECT_EQ(GetImageRowPitch(PixelFormat::R11G11B10_UFLOAT, 1u), 4u);
            EXPECT_EQ(GetImageRowPitch(PixelFormat::R11G11B10_UFLOAT, 5u), 20u);
            EXPECT_EQ(GetImageSlicePitch(PixelFormat::R11G11B10_UFLOAT, 5u, 3u), 60u);

            Image::Descriptor desc;
            desc.format = PixelFormat::R11G11B10_UFLOAT;
            desc.extent = {16u, 8u, 1u};
            desc.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
            desc.memory = MemoryType::GPU_ONLY;
            EXPECT_TRUE(std::holds_alternative<ResolvedRasterAttachmentView>(ResolveRasterAttachmentView({}, desc)));
            EXPECT_TRUE(std::holds_alternative<RasterImageView>(ResolveRasterImageView({}, desc)));

            desc.samples = SampleCount::X4;
            EXPECT_TRUE(std::holds_alternative<ResolvedRasterAttachmentView>(ResolveRasterAttachmentView({}, desc)));

            MockRenderBackend mock;
            const auto        features = mock.GetFormatFeatureFlags(PixelFormat::R11G11B10_UFLOAT);
            EXPECT_TRUE(features.TestBit(PixelFormatFeatureFlagBit::COLOR));
            EXPECT_TRUE(features.TestBit(PixelFormatFeatureFlagBit::SAMPLE));
            EXPECT_TRUE(features.TestBit(PixelFormatFeatureFlagBit::SAMPLE_FILTER));
            EXPECT_TRUE(features.TestBit(PixelFormatFeatureFlagBit::BLEND));

            BackendImageDesc mockImgDesc{};
            mockImgDesc.format = PixelFormat::R11G11B10_UFLOAT;
            mockImgDesc.extent = {16u, 16u, 1u};
            mockImgDesc.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
            const auto created = mock.CreateImage(mockImgDesc);
            ASSERT_TRUE(std::holds_alternative<ImageHandle>(created));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(mock.DestroyImage(std::get<ImageHandle>(created))));
        }

        // ---- 2. R11G11B10_UFLOAT Render Targets, ClearImagePass, MSAA Resolve & Copies ----

        TEST(RhiTbdrFormatsBlindTest, R11G11B10ValidatesRasterClearMsaaResolveAndFourByteCopy)
        {
            // Legacy single-color raster, MRT raster, ClearImagePass, and MSAA resolve.
            {
                FrameGraphData data;
                data.images.push_back(
                    MakeTransientImage(PixelFormat::R11G11B10_UFLOAT, 16u, 16u, ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED));
                data.images.push_back(MakeTransientImage(PixelFormat::RGBA8_UNORM, 16u, 16u, ImageUsageFlagBit::RENDER_TARGET));
                data.images.push_back(MakeTransientImage(PixelFormat::R11G11B10_UFLOAT, 16u, 16u, ImageUsageFlagBit::RENDER_TARGET));
                data.images.push_back(MakeTransientImage(PixelFormat::R11G11B10_UFLOAT, 16u, 16u, ImageUsageFlagBit::RENDER_TARGET, SampleCount::X4));
                data.images.push_back(MakeTransientImage(PixelFormat::R11G11B10_UFLOAT, 16u, 16u, ImageUsageFlagBit::RENDER_TARGET, SampleCount::X1));

                FrameRasterPass mrtPass;
                mrtPass.colors = {
                    {GraphImageHandle{kGraphId, 0u}, LoadOp::CLEAR, StoreOp::STORE},
                    {GraphImageHandle{kGraphId, 1u}, LoadOp::CLEAR, StoreOp::STORE},
                };
                data.passes.push_back(std::move(mrtPass));

                ClearImagePass clearPass;
                clearPass.image = {kGraphId, 2u};
                clearPass.range = {0u, 1u, 0u, 1u, AspectFlagBit::COLOR_BIT};
                clearPass.color = ClearValue(2.0f, 1.0f, 0.5f, 1.0f);
                data.passes.push_back(std::move(clearPass));

                FrameRasterPass       msaaPass;
                RasterColorAttachment msaaAtt{GraphImageHandle{kGraphId, 3u}, LoadOp::CLEAR, StoreOp::DONT_CARE};
                msaaAtt.resolve = RasterColorResolve{GraphImageHandle{kGraphId, 4u}, {}};
                msaaPass.colors = {msaaAtt};
                data.passes.push_back(std::move(msaaPass));

                data.imageExports = {{kGraphId, 0u}, {kGraphId, 1u}, {kGraphId, 2u}, {kGraphId, 4u}};

                const auto analyzed = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, std::move(data)));
                ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed))
                    << (std::holds_alternative<FrameError>(analyzed) ? std::get<FrameError>(analyzed).message : "");
                EXPECT_EQ(std::get<FrameGraphAnalysis>(analyzed).livePasses, (std::vector<uint32_t>{0u, 1u, 2u}));
            }

            // BufferImageCopyPass uses exact 4 B/px ranges and rejects misaligned/undersized ranges.
            {
                FrameGraphData data;
                data.buffers.push_back(
                    {NextBufferHandle(), BufferUsageFlagBit::TRANSFER_SRC, 16u, CopyBufferState::COMMON, CopyBufferState::COMMON, true});
                data.buffers.push_back(
                    {NextBufferHandle(), BufferUsageFlagBit::TRANSFER_DST, 16u, CopyBufferState::COMMON, CopyBufferState::COMMON, false});
                data.images.push_back(
                    MakeTransientImage(PixelFormat::R11G11B10_UFLOAT, 2u, 2u,
                                       ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::TRANSFER_DST));

                BufferImageCopyPass upload;
                upload.buffer             = {kGraphId, 0u};
                upload.image              = {kGraphId, 0u};
                upload.direction          = ImageCopyDirection::BUFFER_TO_IMAGE;
                upload.region.imageExtent = {2u, 2u, 1u};
                upload.region.subRange    = {0u, 0u, 1u, AspectFlagBit::COLOR_BIT};
                data.passes.push_back(upload);

                BufferImageCopyPass readback = upload;
                readback.buffer              = {kGraphId, 1u};
                readback.direction           = ImageCopyDirection::IMAGE_TO_BUFFER;
                data.passes.push_back(readback);
                data.exports.push_back({{kGraphId, 1u}, 0u, 16u});

                const auto ok = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, data));
                ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(ok))
                    << (std::holds_alternative<FrameError>(ok) ? std::get<FrameError>(ok).message : "");
                const auto &uses = std::get<FrameGraphAnalysis>(ok).passResourceUses;
                ASSERT_EQ(uses.size(), 2u);
                EXPECT_EQ(uses[0].buffers[0].range.size, 16u);
                EXPECT_EQ(uses[1].buffers[0].range.size, 16u);

                // Misaligned 2-byte offset (texelBytes = 4) must be rejected.
                auto badAlign                                                              = data;
                std::get<BufferImageCopyPass>(badAlign.passes[0]).region.bufferOffset      = 2u;
                std::get<BufferImageCopyPass>(badAlign.passes[0]).region.imageExtent.width = 1u;
                EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, std::move(badAlign)))));
            }
        }

        // ---- 3. R11G11B10_UFLOAT Sampled, Input Attachment & Compute Storage Binding Rules ----

        TEST(RhiTbdrFormatsBlindTest, R11G11B10SampledBindingsAcceptFloat3AndFloat4AndRejectInvalidTypes)
        {
            for (const bool compute : {false, true}) {
                for (const ShaderScalarType scalar :
                     {ShaderScalarType::FLOAT, ShaderScalarType::INT, ShaderScalarType::UINT, ShaderScalarType::UNKNOWN}) {
                    for (const uint32_t components : {0u, 1u, 2u, 3u, 4u}) {
                        SCOPED_TRACE(compute ? "compute" : "raster");
                        SCOPED_TRACE(static_cast<uint32_t>(scalar));
                        SCOPED_TRACE(components);
                        const auto data       = MakeSamplingGraph(PixelFormat::R11G11B10_UFLOAT, compute, scalar, components, std::nullopt, false);
                        const auto analyzed   = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, data));
                        const bool expectedOk = (scalar == ShaderScalarType::FLOAT) && (components == 3u || components == 4u);
                        EXPECT_EQ(std::holds_alternative<FrameGraphAnalysis>(analyzed), expectedOk);
                    }
                }
            }

            // Compute STORAGE_IMAGE keeps exact 3-component float matching (rejects 4-component or non-float).
            for (const ShaderScalarType scalar : {ShaderScalarType::FLOAT, ShaderScalarType::INT, ShaderScalarType::UINT}) {
                for (const uint32_t components : {1u, 2u, 3u, 4u}) {
                    SCOPED_TRACE(static_cast<uint32_t>(scalar));
                    SCOPED_TRACE(components);
                    const auto data       = MakeSamplingGraph(PixelFormat::R11G11B10_UFLOAT, true, scalar, components, std::nullopt, true);
                    const auto analyzed   = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, data));
                    const bool expectedOk = (scalar == ShaderScalarType::FLOAT) && (components == 3u);
                    EXPECT_EQ(std::holds_alternative<FrameGraphAnalysis>(analyzed), expectedOk);
                }
            }

            // Raster INPUT_ATTACHMENT accepts float3 and float4, rejecting float1/float2 and non-float scalars.
            for (const ShaderScalarType scalar : {ShaderScalarType::FLOAT, ShaderScalarType::INT, ShaderScalarType::UINT}) {
                for (const uint32_t components : {1u, 2u, 3u, 4u}) {
                    SCOPED_TRACE(static_cast<uint32_t>(scalar));
                    SCOPED_TRACE(components);
                    FrameGraphData data;
                    data.images.push_back(MakeTransientImage(PixelFormat::R11G11B10_UFLOAT, 8u, 8u,
                                                             ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::INPUT_ATTACHMENT));
                    data.images.push_back(MakeTransientImage(PixelFormat::RGBA8_UNORM, 8u, 8u, ImageUsageFlagBit::RENDER_TARGET));

                    FrameRasterPass producer;
                    producer.color = {kGraphId, 0u};
                    producer.load  = LoadOp::CLEAR;
                    producer.store = StoreOp::STORE;
                    data.passes.push_back(std::move(producer));

                    ShaderReflection refl;
                    ShaderResource   inputRes;
                    inputRes.name                 = "gHdrInput";
                    inputRes.set                  = 1u;
                    inputRes.binding              = 0u;
                    inputRes.count                = 1u;
                    inputRes.type                 = ShaderResourceType::INPUT_ATTACHMENT;
                    inputRes.access               = ShaderResourceAccess::READ_ONLY;
                    inputRes.stages               = ShaderStageFlagBit::FS;
                    inputRes.texture              = {ShaderTextureDimension::D2, scalar, components, false, false};
                    inputRes.inputAttachmentIndex = 0u;
                    inputRes.declarationOwner     = "rhi-blind/r11g11b10-input";
                    refl.resources.push_back(inputRes);
                    refl.declarations = refl.resources;

                    const ShaderReflection copyRefl = refl;
                    RasterDraw             draw;
                    draw.shader  = RegisterShader(data, std::move(refl));
                    draw.command = {3u, 1u, 0u, 0u};
                    RasterBindingDraft draft;
                    draft.inputAttachments.push_back({1u, 0u, {kGraphId, 0u}, {}});
                    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, copyRefl, std::move(draft))));

                    FrameRasterPass consumer;
                    consumer.color            = {kGraphId, 1u};
                    consumer.inputAttachments = {{0u, {kGraphId, 0u}, {}}};
                    consumer.draws.push_back(std::move(draw));
                    data.passes.push_back(std::move(consumer));
                    data.imageExports.push_back({kGraphId, 1u});

                    const auto analyzed   = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, std::move(data)));
                    const bool expectedOk = (scalar == ShaderScalarType::FLOAT) && (components == 3u || components == 4u);
                    EXPECT_EQ(std::holds_alternative<FrameGraphAnalysis>(analyzed), expectedOk);
                }
            }
        }

        // ---- 4. ValidateFrameFormatFeatures: Linear Filter Exemption & Blend Check ----

        TEST(RhiTbdrFormatsBlindTest, R11G11B10LinearFilterExemptFromFloat32RestrictionAndEnforcesBlend)
        {
            const auto noFilterNoBlend = [](PixelFormat) { return PixelFormatFeatureFlagBit::COLOR | PixelFormatFeatureFlagBit::SAMPLE; };
            const auto withBlend       = [](PixelFormat) {
                return PixelFormatFeatureFlagBit::COLOR | PixelFormatFeatureFlagBit::SAMPLE | PixelFormatFeatureFlagBit::BLEND;
            };

            BackendSamplerDesc nearest;
            nearest.minFilter  = Filter::NEAREST;
            nearest.magFilter  = Filter::NEAREST;
            nearest.mipmapMode = MipFilter::NEAREST;

            // R11G11B10_UFLOAT passes all 4 linear/anisotropic modes in raster and compute without SAMPLE_FILTER.
            for (const bool compute : {false, true}) {
                for (uint32_t mode = 0u; mode < 4u; ++mode) {
                    auto filtered = nearest;
                    if (mode == 0u) {
                        filtered.minFilter = Filter::LINEAR;
                    } else if (mode == 1u) {
                        filtered.magFilter = Filter::LINEAR;
                    } else if (mode == 2u) {
                        filtered.mipmapMode = MipFilter::LINEAR;
                    } else {
                        filtered.anisotropyEnable = true;
                    }
                    const auto r11Data = MakeSamplingGraph(PixelFormat::R11G11B10_UFLOAT, compute, ShaderScalarType::FLOAT, 4u, filtered);
                    const auto r11Ana  = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, r11Data));
                    ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(r11Ana));
                    EXPECT_FALSE(ValidateFrameFormatFeatures(r11Data, std::get<FrameGraphAnalysis>(r11Ana), noFilterNoBlend))
                        << "compute=" << compute << " mode=" << mode;

                    // Sanity control: RGBA32_SFLOAT under the identical setup must reject without SAMPLE_FILTER.
                    const auto f32Data = MakeSamplingGraph(PixelFormat::RGBA32_SFLOAT, compute, ShaderScalarType::FLOAT, 4u, filtered);
                    const auto f32Ana  = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, f32Data));
                    ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(f32Ana));
                    const auto f32Err = ValidateFrameFormatFeatures(f32Data, std::get<FrameGraphAnalysis>(f32Ana), noFilterNoBlend);
                    ASSERT_TRUE(f32Err.has_value());
                    EXPECT_EQ(f32Err->code, FrameErrorCode::UNSUPPORTED);
                }
            }

            // Blended draw targeting R11G11B10_UFLOAT requires BLEND feature (both draw.blend and draw.blendStates[i]).
            for (const bool perRtBlend : {false, true}) {
                SCOPED_TRACE(perRtBlend ? "per-RT blendStates" : "default draw.blend");
                FrameGraphData data;
                data.images.push_back(MakeTransientImage(PixelFormat::R11G11B10_UFLOAT, 8u, 8u, ImageUsageFlagBit::RENDER_TARGET));

                FrameRasterPass pass;
                pass.color      = {kGraphId, 0u};
                pass.sideEffect = true;
                RasterDraw draw;
                draw.shader  = RegisterShader(data, ShaderReflection{});
                draw.command = {3u, 1u, 0u, 0u};
                pass.draws.push_back(draw);
                data.passes.push_back(pass);

                // Non-blended draw passes even without BLEND bit.
                auto nonBlendAna = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, data));
                ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(nonBlendAna));
                EXPECT_FALSE(ValidateFrameFormatFeatures(data, std::get<FrameGraphAnalysis>(nonBlendAna), noFilterNoBlend));

                // Enable blending -> rejected with UNSUPPORTED when BLEND is absent, accepted when BLEND is present.
                auto &mutDraw = std::get<FrameRasterPass>(data.passes[0]).draws[0];
                if (perRtBlend) {
                    BlendState bs{};
                    bs.blendEn = true;
                    mutDraw.blendStates.push_back(bs);
                } else {
                    mutDraw.blend.blendEn = true;
                }
                auto blendAna = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, data));
                ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(blendAna));
                const auto rejected = ValidateFrameFormatFeatures(data, std::get<FrameGraphAnalysis>(blendAna), noFilterNoBlend);
                ASSERT_TRUE(rejected.has_value());
                EXPECT_EQ(rejected->code, FrameErrorCode::UNSUPPORTED);
                EXPECT_FALSE(ValidateFrameFormatFeatures(data, std::get<FrameGraphAnalysis>(blendAna), withBlend));
            }
        }

        // ---- 5. RenderPassPlanner Tile Budget (4 B/px vs 8 B/px) ----

        TEST(RhiTbdrFormatsBlindTest, RenderPassPlannerBillsR11G11B10AtFourBytesPerPixel)
        {
            const auto buildFiveTargetGraph = [](PixelFormat fmt) {
                FrameGraphData data;
                const auto     transientUsage = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::INPUT_ATTACHMENT;
                data.images.push_back(MakeTransientImage(fmt, 64u, 64u, transientUsage));
                data.images.push_back(MakeTransientImage(fmt, 64u, 64u, transientUsage));
                for (uint32_t i = 0u; i < 3u; ++i) {
                    data.images.push_back(MakeImportedImage(fmt, 64u, 64u));
                }

                // Pass 0 writes two tile-local transient attachments; pass 1 consumes both via inputAttachments and writes 3 outputs (5 total).
                FrameRasterPass p0;
                p0.colors = {
                    {GraphImageHandle{kGraphId, 0u}, LoadOp::CLEAR, StoreOp::STORE},
                    {GraphImageHandle{kGraphId, 1u}, LoadOp::CLEAR, StoreOp::STORE},
                };

                ShaderReflection refl;
                refl.complete     = true;
                refl.kind         = ShaderReflectionKind::PROGRAM;
                refl.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
                refl.stages       = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
                for (uint32_t slot = 0u; slot < 2u; ++slot) {
                    ShaderResource res;
                    res.name                 = "gTileIn" + std::to_string(slot);
                    res.type                 = ShaderResourceType::INPUT_ATTACHMENT;
                    res.set                  = 1u;
                    res.binding              = slot;
                    res.access               = ShaderResourceAccess::READ_ONLY;
                    res.stages               = ShaderStageFlagBit::FS;
                    res.texture              = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, 4u, false, false};
                    res.declarationOwner     = "test/tbdr-tile-budget";
                    res.inputAttachmentIndex = slot;
                    refl.resources.push_back(res);
                    refl.declarations.push_back(res);
                    refl.nativeBindings.push_back({1u, slot, ShaderStageFlagBit::FS, slot, ShaderNativeCategory::DESCRIPTOR, 1u, 1u});
                }

                FrameRasterPass p1;
                p1.colors = {
                    {GraphImageHandle{kGraphId, 2u}, LoadOp::CLEAR, StoreOp::STORE},
                    {GraphImageHandle{kGraphId, 3u}, LoadOp::CLEAR, StoreOp::STORE},
                    {GraphImageHandle{kGraphId, 4u}, LoadOp::CLEAR, StoreOp::STORE},
                };
                p1.inputAttachments = {
                    {0u, GraphImageHandle{kGraphId, 0u}, {}},
                    {1u, GraphImageHandle{kGraphId, 1u}, {}},
                };
                RasterDraw draw;
                draw.shader              = RegisterShader(data, refl);
                draw.command.vertexCount = 3u;
                RasterBindingDraft draft;
                draft.inputAttachments = {
                    {1u, 0u, GraphImageHandle{kGraphId, 0u}, {}},
                    {1u, 1u, GraphImageHandle{kGraphId, 1u}, {}},
                };
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, refl, std::move(draft))));
                p1.draws.push_back(std::move(draw));

                data.passes.push_back(std::move(p0));
                data.passes.push_back(std::move(p1));
                for (uint32_t i = 2u; i < 5u; ++i) {
                    data.imageExports.push_back(GraphImageHandle{kGraphId, i});
                }
                return FrozenFrameGraph(kGraphId, std::move(data));
            };

            const auto makePolicy = [](uint32_t budget) {
                RenderPassMergePolicy policy;
                policy.allowSubpassMerge               = true;
                policy.allowInputAttachments           = true;
                policy.allowIndependentOutputRemapping = true;
                policy.maxTileColorBytesPerPixel       = budget;
                return policy;
            };

            const auto r11Graph  = buildFiveTargetGraph(PixelFormat::R11G11B10_UFLOAT);
            const auto r11AnaRes = AnalyzeFrameGraph(r11Graph);
            ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(r11AnaRes))
                << (std::holds_alternative<FrameError>(r11AnaRes) ? std::get<FrameError>(r11AnaRes).message : "");
            const auto &r11Ana = std::get<FrameGraphAnalysis>(r11AnaRes);

            // 5 x R11G11B10_UFLOAT = 20 B/px fits under 32 B/px and exact 20 B/px budgets.
            for (const uint32_t budget : {32u, 20u}) {
                const auto planned = PlanRenderPasses(r11Graph.GetData(), r11Ana, makePolicy(budget));
                ASSERT_TRUE(std::holds_alternative<RenderPassPlan>(planned));
                const auto &plan = std::get<RenderPassPlan>(planned);
                ASSERT_EQ(plan.renderPasses.size(), 1u) << "budget=" << budget;
                EXPECT_EQ(plan.mergedRenderPasses, 1u) << "budget=" << budget;
                EXPECT_EQ(plan.renderPasses[0].subpasses.size(), 2u) << "budget=" << budget;
                EXPECT_EQ(plan.renderPasses[0].colorAttachmentCount, 5u) << "budget=" << budget;
            }

            // 19 B/px budget splits 5 x R11G11B10_UFLOAT (20 B/px > 19 B/px), proving exact 4 B/px billing.
            {
                const auto planned = PlanRenderPasses(r11Graph.GetData(), r11Ana, makePolicy(19u));
                ASSERT_TRUE(std::holds_alternative<RenderPassPlan>(planned));
                EXPECT_EQ(std::get<RenderPassPlan>(planned).renderPasses.size(), 2u);
                EXPECT_EQ(std::get<RenderPassPlan>(planned).mergedRenderPasses, 0u);
            }

            // Same 5 targets in RGBA16_SFLOAT (40 B/px) split under 32 B/px.
            const auto f16Graph  = buildFiveTargetGraph(PixelFormat::RGBA16_SFLOAT);
            const auto f16AnaRes = AnalyzeFrameGraph(f16Graph);
            ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(f16AnaRes))
                << (std::holds_alternative<FrameError>(f16AnaRes) ? std::get<FrameError>(f16AnaRes).message : "");
            {
                const auto planned = PlanRenderPasses(f16Graph.GetData(), std::get<FrameGraphAnalysis>(f16AnaRes), makePolicy(32u));
                ASSERT_TRUE(std::holds_alternative<RenderPassPlan>(planned));
                EXPECT_EQ(std::get<RenderPassPlan>(planned).renderPasses.size(), 2u);
                EXPECT_EQ(std::get<RenderPassPlan>(planned).mergedRenderPasses, 0u);
            }
        }

        // ---- 6. FrameRasterPass::fullCoverage + LoadOp::DONT_CARE Positive Matrix ----

        TEST(RhiTbdrFormatsBlindTest, FullCoverageDontCareDefaultFalseAndPositiveDefinitionCases)
        {
            FrameRasterPass defaultPass;
            EXPECT_FALSE(defaultPass.fullCoverage);

            // (a) Zero scissor + downstream read & export on RGBA8_UNORM (0xF), R11G11B10_UFLOAT (0x7), RG16F (0x3), R32F (0x1).
            struct FormatMaskCase {
                PixelFormat format;
                uint8_t     mask;
            };
            const std::array<FormatMaskCase, 5> formatCases{{
                {PixelFormat::RGBA8_UNORM, 0xFu},
                {PixelFormat::R11G11B10_UFLOAT, 0x7u},
                {PixelFormat::R11G11B10_UFLOAT, 0xFu},
                {PixelFormat::RG16_SFLOAT, 0x3u},
                {PixelFormat::R32_SFLOAT, 0x1u},
            }};
            for (const auto &fc : formatCases) {
                for (const bool explicitScissor : {false, true}) {
                    SCOPED_TRACE(static_cast<uint32_t>(fc.format));
                    SCOPED_TRACE(static_cast<uint32_t>(fc.mask));
                    SCOPED_TRACE(explicitScissor);
                    auto  data           = MakeFullCoverageSingleColorGraph(fc.format, {16u, 12u}, true, true);
                    auto &draw           = std::get<FrameRasterPass>(data.passes[0]).draws[0];
                    draw.blend.writeMask = fc.mask;
                    if (explicitScissor) {
                        draw.scissor = {{0, 0}, {16u, 12u}};
                    }
                    const auto analyzed = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, std::move(data)));
                    ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed))
                        << (std::holds_alternative<FrameError>(analyzed) ? std::get<FrameError>(analyzed).message : "");
                    EXPECT_EQ(std::get<FrameGraphAnalysis>(analyzed).livePasses, (std::vector<uint32_t>{0u, 1u}));
                }
            }

            // (b) Direct indexed draw (indexCount >= 3, instanceCount >= 1) defines color attachment.
            {
                auto data = MakeFullCoverageSingleColorGraph(PixelFormat::RGBA8_UNORM, {8u, 8u}, true, false);
                data.buffers.push_back({NextBufferHandle(), BufferUsageFlagBit::INDEX, 12u, CopyBufferState::COMMON, CopyBufferState::COMMON, true});
                auto &draw          = std::get<FrameRasterPass>(data.passes[0]).draws[0];
                draw.command        = {0u, 0u, 0u, 0u};
                draw.indexed        = RasterIndexedDraw{{{kGraphId, 0u}, 0u, 12u}, IndexType::U32, CmdDrawIndexed{3u, 1u, 0u, 0, 0u}};
                const auto analyzed = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, std::move(data)));
                ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed))
                    << (std::holds_alternative<FrameError>(analyzed) ? std::get<FrameError>(analyzed).message : "");
            }

            // (c) At least one draw satisfying full coverage defines attachment even when another draw does not.
            {
                auto  data            = MakeFullCoverageSingleColorGraph(PixelFormat::RGBA8_UNORM, {8u, 8u}, true, true);
                auto &writePass       = std::get<FrameRasterPass>(data.passes[0]);
                auto  blended         = writePass.draws[0];
                blended.blend.blendEn = true;
                blended.scissor       = {{0, 0}, {4u, 4u}};
                writePass.draws.insert(writePass.draws.begin(), blended);
                const auto analyzed = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, std::move(data)));
                ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed))
                    << (std::holds_alternative<FrameError>(analyzed) ? std::get<FrameError>(analyzed).message : "");
            }

            // (d) Multi-RT: attachment 0 non-blended/full-mask is defined; attachment 1 blended is NOT defined.
            {
                FrameGraphData data;
                data.images.push_back(MakeTransientImage(PixelFormat::R11G11B10_UFLOAT, 8u, 8u, ImageUsageFlagBit::RENDER_TARGET));
                data.images.push_back(MakeTransientImage(PixelFormat::RGBA8_UNORM, 8u, 8u, ImageUsageFlagBit::RENDER_TARGET));
                const ShaderHandle emptyShader = RegisterShader(data, ShaderReflection{});

                RasterDraw draw;
                draw.shader  = emptyShader;
                draw.command = {3u, 1u, 0u, 0u};
                BlendState rt0{};
                rt0.blendEn   = false;
                rt0.writeMask = 0x7u;
                BlendState rt1{};
                rt1.blendEn      = true;
                rt1.writeMask    = 0xFu;
                draw.blendStates = {rt0, rt1};

                FrameRasterPass pass;
                pass.fullCoverage = true;
                pass.colors       = {
                    {GraphImageHandle{kGraphId, 0u}, LoadOp::DONT_CARE, StoreOp::STORE},
                    {GraphImageHandle{kGraphId, 1u}, LoadOp::DONT_CARE, StoreOp::STORE},
                };
                pass.draws.push_back(draw);
                data.passes.push_back(std::move(pass));

                // Exporting RT0 alone succeeds (RT0 was defined by fullCoverage).
                auto exportRt0 = data;
                exportRt0.imageExports.push_back({kGraphId, 0u});
                const auto res0 = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, std::move(exportRt0)));
                ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(res0))
                    << (std::holds_alternative<FrameError>(res0) ? std::get<FrameError>(res0).message : "");

                // Exporting RT1 fails (RT1 had blendEn == true so it was NOT defined).
                auto exportRt1 = data;
                exportRt1.imageExports.push_back({kGraphId, 1u});
                const auto res1 = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, std::move(exportRt1)));
                ASSERT_TRUE(std::holds_alternative<FrameError>(res1));
            }

            // (e) MSAA color resolve with LoadOp::DONT_CARE succeeds when fullCoverage defines the MSAA color source.
            for (const bool legacyPath : {false, true}) {
                for (const StoreOp msaaStore : {StoreOp::STORE, StoreOp::DONT_CARE}) {
                    SCOPED_TRACE(legacyPath ? "legacy colorResolve" : "MRT att.resolve");
                    SCOPED_TRACE(msaaStore == StoreOp::STORE ? "STORE" : "DONT_CARE");
                    FrameGraphData data;
                    data.images.push_back(
                        MakeTransientImage(PixelFormat::R11G11B10_UFLOAT, 8u, 8u, ImageUsageFlagBit::RENDER_TARGET, SampleCount::X4));
                    data.images.push_back(
                        MakeTransientImage(PixelFormat::R11G11B10_UFLOAT, 8u, 8u, ImageUsageFlagBit::RENDER_TARGET, SampleCount::X1));

                    RasterDraw draw;
                    draw.shader          = RegisterShader(data, ShaderReflection{});
                    draw.command         = {3u, 1u, 0u, 0u};
                    draw.blend.writeMask = 0x7u;

                    FrameRasterPass pass;
                    pass.fullCoverage = true;
                    if (legacyPath) {
                        pass.color        = {kGraphId, 0u};
                        pass.load         = LoadOp::DONT_CARE;
                        pass.store        = msaaStore;
                        pass.colorResolve = RasterColorResolve{{kGraphId, 1u}, {}};
                    } else {
                        RasterColorAttachment att{{kGraphId, 0u}, LoadOp::DONT_CARE, msaaStore};
                        att.resolve = RasterColorResolve{{kGraphId, 1u}, {}};
                        pass.colors = {att};
                    }
                    pass.draws.push_back(std::move(draw));
                    data.passes.push_back(std::move(pass));
                    data.imageExports.push_back({kGraphId, 1u});

                    const auto analyzed = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, std::move(data)));
                    ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed))
                        << (std::holds_alternative<FrameError>(analyzed) ? std::get<FrameError>(analyzed).message : "");
                }
            }
        }

        // ---- 7. FrameRasterPass::fullCoverage + LoadOp::DONT_CARE Negative Matrix ----

        TEST(RhiTbdrFormatsBlindTest, FullCoverageDontCareRejectsEveryUnsafeCondition)
        {
            const auto expectFailsExportAndSample = [](const char *label, auto mutate) {
                for (const bool sample : {false, true}) {
                    SCOPED_TRACE(label);
                    SCOPED_TRACE(sample ? "downstream-sample" : "direct-export");
                    auto data = MakeFullCoverageSingleColorGraph(PixelFormat::RGBA8_UNORM, {16u, 12u}, !sample, sample);
                    mutate(data);
                    const auto res = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, std::move(data)));
                    EXPECT_TRUE(std::holds_alternative<FrameError>(res)) << label;
                }
            };

            // (1) fullCoverage == false with LoadOp::DONT_CARE.
            expectFailsExportAndSample("fullCoverage=false",
                                       [](FrameGraphData &data) { std::get<FrameRasterPass>(data.passes[0]).fullCoverage = false; });

            // (2) draws.empty() with fullCoverage == true.
            expectFailsExportAndSample("draws.empty", [](FrameGraphData &data) { std::get<FrameRasterPass>(data.passes[0]).draws.clear(); });

            // (3) Indirect draw only with fullCoverage == true.
            expectFailsExportAndSample("indirect-draw", [](FrameGraphData &data) {
                data.buffers.push_back(
                    {NextBufferHandle(), BufferUsageFlagBit::INDIRECT, 16u, CopyBufferState::COMMON, CopyBufferState::COMMON, true});
                auto &draw    = std::get<FrameRasterPass>(data.passes[0]).draws[0];
                draw.command  = {0u, 1u, 0u, 0u};
                draw.indirect = RasterIndirectDraw{{{kGraphId, 0u}, 0u, 16u}, 1u, 0u};
            });

            // (4) Sub-triangle direct draws (vertexCount 1 or 2; indexed indexCount 1 or 2).
            for (const uint32_t vc : {1u, 2u}) {
                expectFailsExportAndSample(
                    "vertexCount<3", [vc](FrameGraphData &data) { std::get<FrameRasterPass>(data.passes[0]).draws[0].command.vertexCount = vc; });
                expectFailsExportAndSample("indexCount<3", [vc](FrameGraphData &data) {
                    data.buffers.push_back(
                        {NextBufferHandle(), BufferUsageFlagBit::INDEX, 16u, CopyBufferState::COMMON, CopyBufferState::COMMON, true});
                    auto &draw   = std::get<FrameRasterPass>(data.passes[0]).draws[0];
                    draw.command = {0u, 0u, 0u, 0u};
                    draw.indexed = RasterIndexedDraw{{{kGraphId, 0u}, 0u, 16u}, IndexType::U32, CmdDrawIndexed{vc, 1u, 0u, 0, 0u}};
                });
            }

            // (5) Partial scissors (offset != {0,0} or extent != attachmentExtent).
            const std::array<Rect2D, 5> partialScissors{{
                {{1, 0}, {15u, 12u}},
                {{0, 1}, {16u, 11u}},
                {{0, 0}, {15u, 12u}},
                {{0, 0}, {16u, 11u}},
                {{2, 2}, {8u, 8u}},
            }};
            for (const auto &sc : partialScissors) {
                expectFailsExportAndSample("partial-scissor",
                                           [sc](FrameGraphData &data) { std::get<FrameRasterPass>(data.passes[0]).draws[0].scissor = sc; });
            }

            // (6) Blending enabled via default draw.blend and via per-RT draw.blendStates[0].
            expectFailsExportAndSample("draw.blend.blendEn",
                                       [](FrameGraphData &data) { std::get<FrameRasterPass>(data.passes[0]).draws[0].blend.blendEn = true; });
            expectFailsExportAndSample("draw.blendStates[0].blendEn", [](FrameGraphData &data) {
                BlendState bs{};
                bs.blendEn                                                     = true;
                bs.writeMask                                                   = 0xFu;
                std::get<FrameRasterPass>(data.passes[0]).draws[0].blendStates = {bs};
            });

            // (7) Partial or zero writeMask on RGBA8_UNORM (4-comp) and R11G11B10_UFLOAT (3-comp).
            for (const uint8_t badMask : {uint8_t{0x0u}, uint8_t{0x7u}, uint8_t{0xEu}, uint8_t{0xBu}, uint8_t{0xDu}}) {
                expectFailsExportAndSample("rgba8-partial-writeMask", [badMask](FrameGraphData &data) {
                    std::get<FrameRasterPass>(data.passes[0]).draws[0].blend.writeMask = badMask;
                });
            }
            for (const uint8_t badR11Mask : {uint8_t{0x0u}, uint8_t{0x3u}, uint8_t{0x5u}, uint8_t{0x6u}, uint8_t{0x8u}}) {
                SCOPED_TRACE(static_cast<uint32_t>(badR11Mask));
                auto data = MakeFullCoverageSingleColorGraph(PixelFormat::R11G11B10_UFLOAT, {8u, 8u}, true, false);
                std::get<FrameRasterPass>(data.passes[0]).draws[0].blend.writeMask = badR11Mask;
                EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, std::move(data)))));
            }

            // (8) draw.depth.test == true (with a valid cleared D32 depth attachment so CollectDraw accepts the draw).
            expectFailsExportAndSample("depth.test=true", [](FrameGraphData &data) {
                const uint32_t depthIdx = static_cast<uint32_t>(data.images.size());
                data.images.push_back(MakeTransientImage(PixelFormat::D32, 16u, 12u, ImageUsageFlagBit::DEPTH_STENCIL));
                auto &pass               = std::get<FrameRasterPass>(data.passes[0]);
                pass.depth               = RasterDepthAttachment{{kGraphId, depthIdx}, LoadOp::CLEAR, StoreOp::STORE, 1.0f};
                pass.draws[0].depth.test = true;
            });

            // (9) StoreOp::DONT_CARE never defines attachment contents even with fullCoverage == true.
            expectFailsExportAndSample("StoreOp::DONT_CARE",
                                       [](FrameGraphData &data) { std::get<FrameRasterPass>(data.passes[0]).store = StoreOp::DONT_CARE; });

            // (10) D32 depth attachment with LoadOp::DONT_CARE + StoreOp::STORE + fullCoverage == true remains non-defining.
            {
                FrameGraphData data;
                data.images.push_back(MakeTransientImage(PixelFormat::RGBA8_UNORM, 8u, 8u, ImageUsageFlagBit::RENDER_TARGET));
                data.images.push_back(MakeTransientImage(PixelFormat::D32, 8u, 8u, ImageUsageFlagBit::DEPTH_STENCIL | ImageUsageFlagBit::SAMPLED));

                RasterDraw draw;
                draw.shader  = RegisterShader(data, ShaderReflection{});
                draw.command = {3u, 1u, 0u, 0u};

                FrameRasterPass pass;
                pass.fullCoverage = true;
                pass.color        = {kGraphId, 0u};
                pass.load         = LoadOp::DONT_CARE;
                pass.store        = StoreOp::STORE;
                pass.depth        = RasterDepthAttachment{{kGraphId, 1u}, LoadOp::DONT_CARE, StoreOp::STORE, 1.0f};
                pass.draws.push_back(std::move(draw));
                data.passes.push_back(std::move(pass));

                auto colorOnlyExport = data;
                colorOnlyExport.imageExports.push_back({kGraphId, 0u});
                ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, std::move(colorOnlyExport)))));

                auto depthExport = data;
                depthExport.imageExports.push_back({kGraphId, 1u});
                const auto res = AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, std::move(depthExport)));
                ASSERT_TRUE(std::holds_alternative<FrameError>(res));
            }

            // (11) MSAA color resolve with LoadOp::DONT_CARE fails whenever any full-coverage invariant is violated.
            for (uint32_t mode = 0u; mode < 7u; ++mode) {
                SCOPED_TRACE(mode);
                FrameGraphData data;
                data.images.push_back(MakeTransientImage(PixelFormat::RGBA8_UNORM, 8u, 8u, ImageUsageFlagBit::RENDER_TARGET, SampleCount::X4));
                data.images.push_back(MakeTransientImage(PixelFormat::RGBA8_UNORM, 8u, 8u, ImageUsageFlagBit::RENDER_TARGET, SampleCount::X1));
                const uint32_t depthIdx = static_cast<uint32_t>(data.images.size());
                data.images.push_back(MakeTransientImage(PixelFormat::D32, 8u, 8u, ImageUsageFlagBit::DEPTH_STENCIL, SampleCount::X4));
                data.buffers.push_back(
                    {NextBufferHandle(), BufferUsageFlagBit::INDIRECT, 16u, CopyBufferState::COMMON, CopyBufferState::COMMON, true});

                RasterDraw draw;
                draw.shader  = RegisterShader(data, ShaderReflection{});
                draw.command = {3u, 1u, 0u, 0u};

                FrameRasterPass pass;
                pass.fullCoverage = true;
                RasterColorAttachment att{{kGraphId, 0u}, LoadOp::DONT_CARE, StoreOp::DONT_CARE};
                att.resolve = RasterColorResolve{{kGraphId, 1u}, {}};
                pass.colors = {att};
                pass.draws.push_back(draw);

                if (mode == 0u) {
                    pass.fullCoverage = false;
                } else if (mode == 1u) {
                    pass.draws.clear();
                } else if (mode == 2u) {
                    pass.draws[0].blend.blendEn = true;
                } else if (mode == 3u) {
                    pass.draws[0].blend.writeMask = 0x7u;
                } else if (mode == 4u) {
                    pass.draws[0].scissor = {{0, 0}, {4u, 8u}};
                } else if (mode == 5u) {
                    pass.depth               = RasterDepthAttachment{{kGraphId, depthIdx}, LoadOp::CLEAR, StoreOp::DONT_CARE, 1.0f};
                    pass.draws[0].depth.test = true;
                } else if (mode == 6u) {
                    pass.draws[0].command  = {0u, 1u, 0u, 0u};
                    pass.draws[0].indirect = RasterIndirectDraw{{{kGraphId, 0u}, 0u, 16u}, 1u, 0u};
                }
                data.passes.push_back(std::move(pass));
                data.imageExports.push_back({kGraphId, 1u});

                EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(kGraphId, std::move(data)))));
            }
        }

        // ---- 8. VulkanConfig & NegotiateVulkanDevice TBDR Matrix ----

#if !defined(SKY_PLATFORM_IOS)
        struct TbdrFeatureProbe {
            bool rendering = true;
            bool localRead = false;
        };
        thread_local TbdrFeatureProbe *gTbdrProbe = nullptr;

        void VKAPI_CALL TbdrQueryFeatures(VkPhysicalDevice, VkPhysicalDeviceFeatures2 *value)
        {
            value->features.samplerAnisotropy         = VK_TRUE;
            value->features.independentBlend          = VK_TRUE;
            value->features.multiDrawIndirect         = VK_TRUE;
            value->features.drawIndirectFirstInstance = VK_TRUE;
            for (auto *entry = static_cast<VkBaseOutStructure *>(value->pNext); entry != nullptr; entry = entry->pNext) {
                switch (entry->sType) {
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES:
                    static_cast<VkPhysicalDeviceShaderDrawParametersFeatures *>(static_cast<void *>(entry))->shaderDrawParameters = VK_TRUE;
                    break;
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES:
                    static_cast<VkPhysicalDeviceTimelineSemaphoreFeatures *>(static_cast<void *>(entry))->timelineSemaphore = VK_TRUE;
                    break;
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES:
                    static_cast<VkPhysicalDeviceSynchronization2Features *>(static_cast<void *>(entry))->synchronization2 = VK_TRUE;
                    break;
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES:
                    static_cast<VkPhysicalDeviceDynamicRenderingFeatures *>(static_cast<void *>(entry))->dynamicRendering =
                        gTbdrProbe->rendering ? VK_TRUE : VK_FALSE;
                    break;
    #ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR:
                    static_cast<VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR *>(static_cast<void *>(entry))->dynamicRenderingLocalRead =
                        gTbdrProbe->localRead ? VK_TRUE : VK_FALSE;
                    break;
    #endif
                default: break;
                }
            }
        }

        std::vector<VkExtensionProperties> MakeVkExtensions(std::initializer_list<const char *> names)
        {
            std::vector<VkExtensionProperties> out;
            for (const char *name : names) {
                VkExtensionProperties prop{};
                std::strncpy(prop.extensionName, name, sizeof(prop.extensionName) - 1u);
                out.push_back(prop);
            }
            return out;
        }

        std::set<std::string> CollectEnabledExtensions(const VulkanDeviceNegotiation &neg)
        {
            return {neg.extensions.begin(), neg.extensions.end()};
        }

        bool HasStructureInPNextChain(const void *head, VkStructureType sType)
        {
            for (const auto *node = static_cast<const VkBaseInStructure *>(head); node != nullptr; node = node->pNext) {
                if (node->sType == sType) {
                    return true;
                }
            }
            return false;
        }

        TEST(RhiTbdrFormatsBlindTest, VulkanConfigDefaultsAndDeviceFunctionPointers)
        {
            VulkanConfig cfg{};
            EXPECT_TRUE(cfg.dynamicRendering);
            EXPECT_TRUE(cfg.preferRenderPassOnTbdr);
            EXPECT_TRUE(cfg.allowSynchronization2);
            EXPECT_TRUE(cfg.allowDescriptorIndexing);
            EXPECT_TRUE(cfg.allowDepthStencilResolve);
            EXPECT_TRUE(cfg.allowDedicatedTransferQueue);

            VulkanDeviceFunctions fn{};
            EXPECT_EQ(fn.vkCreatePipelineCache, nullptr);
            EXPECT_EQ(fn.vkDestroyPipelineCache, nullptr);
        }

        TEST(RhiTbdrFormatsBlindTest, VulkanTbdrNegotiationSelectsRenderPass2WithoutLocalReadAndPreservesOverrides)
        {
            TbdrFeatureProbe probe;
            gTbdrProbe = &probe;

            // (a) TBDR (hasMemorylessAttachment = true) WITHOUT local_read + default preferRenderPassOnTbdr = true -> RenderPass2.
            {
                probe.rendering                = true;
                probe.localRead                = false;
                const auto              exts12 = MakeVkExtensions({VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME});
                VulkanDeviceNegotiation neg12;
                ASSERT_EQ(NegotiateVulkanDevice(TbdrQueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_2, exts12, neg12, VulkanConfig{}, true), nullptr);
                EXPECT_TRUE(neg12.dynamicRenderingSupported);
                EXPECT_FALSE(neg12.dynamicRendering);
                EXPECT_FALSE(neg12.dynamicRenderingLocalRead);
                EXPECT_EQ(neg12.rendering.dynamicRendering, VK_FALSE);
                EXPECT_FALSE(CollectEnabledExtensions(neg12).contains(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME));
                EXPECT_FALSE(HasStructureInPNextChain(neg12.draw.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES));

                VulkanDeviceNegotiation neg13;
                ASSERT_EQ(NegotiateVulkanDevice(TbdrQueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, {}, neg13, VulkanConfig{}, true), nullptr);
                EXPECT_TRUE(neg13.dynamicRenderingSupported);
                EXPECT_FALSE(neg13.dynamicRendering);
                EXPECT_FALSE(neg13.dynamicRenderingLocalRead);
                EXPECT_EQ(neg13.rendering.dynamicRendering, VK_FALSE);
                EXPECT_FALSE(HasStructureInPNextChain(neg13.draw.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES));
            }

    #ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
            // (a2) TBDR with local_read extension advertised but feature VK_FALSE -> still selects RenderPass2.
            {
                probe.rendering              = true;
                probe.localRead              = false;
                const auto              exts = MakeVkExtensions({VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME});
                VulkanDeviceNegotiation neg;
                ASSERT_EQ(NegotiateVulkanDevice(TbdrQueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, exts, neg, VulkanConfig{}, true), nullptr);
                EXPECT_TRUE(neg.dynamicRenderingSupported);
                EXPECT_FALSE(neg.dynamicRendering);
                EXPECT_FALSE(neg.dynamicRenderingLocalRead);
                EXPECT_EQ(neg.localRead.dynamicRenderingLocalRead, VK_FALSE);
                EXPECT_FALSE(CollectEnabledExtensions(neg).contains(VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME));
                EXPECT_FALSE(HasStructureInPNextChain(neg.draw.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES));
            }

            // (b) TBDR WITH local_read supported (VK_TRUE) -> keeps Dynamic Rendering + local_read enabled.
            {
                probe.rendering                = true;
                probe.localRead                = true;
                const auto              exts12 = MakeVkExtensions({VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME,
                                                                   VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME});
                VulkanDeviceNegotiation neg12;
                ASSERT_EQ(NegotiateVulkanDevice(TbdrQueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_2, exts12, neg12, VulkanConfig{}, true), nullptr);
                EXPECT_TRUE(neg12.dynamicRenderingSupported);
                EXPECT_TRUE(neg12.dynamicRendering);
                EXPECT_TRUE(neg12.dynamicRenderingLocalRead);
                EXPECT_EQ(neg12.rendering.dynamicRendering, VK_TRUE);
                EXPECT_EQ(neg12.localRead.dynamicRenderingLocalRead, VK_TRUE);
                EXPECT_TRUE(CollectEnabledExtensions(neg12).contains(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME));
                EXPECT_TRUE(CollectEnabledExtensions(neg12).contains(VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME));
                EXPECT_TRUE(HasStructureInPNextChain(neg12.draw.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES));
                EXPECT_TRUE(HasStructureInPNextChain(neg12.draw.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR));

                const auto              exts13 = MakeVkExtensions({VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME});
                VulkanDeviceNegotiation neg13;
                ASSERT_EQ(NegotiateVulkanDevice(TbdrQueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, exts13, neg13, VulkanConfig{}, true), nullptr);
                EXPECT_TRUE(neg13.dynamicRendering);
                EXPECT_TRUE(neg13.dynamicRenderingLocalRead);
                EXPECT_TRUE(CollectEnabledExtensions(neg13).contains(VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME));

        #ifdef VK_API_VERSION_1_4
                VulkanDeviceNegotiation neg14;
                ASSERT_EQ(NegotiateVulkanDevice(TbdrQueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_4, {}, neg14, VulkanConfig{}, true), nullptr);
                EXPECT_TRUE(neg14.dynamicRendering);
                EXPECT_TRUE(neg14.dynamicRenderingLocalRead);
                EXPECT_TRUE(neg14.extensions.empty());
        #endif
            }
    #endif

            // (c) TBDR WITHOUT local_read + preferRenderPassOnTbdr = false -> keeps Dynamic Rendering.
            {
                probe.rendering = true;
                probe.localRead = false;
                VulkanConfig cfg{};
                cfg.preferRenderPassOnTbdr = false;
                VulkanDeviceNegotiation neg;
                ASSERT_EQ(NegotiateVulkanDevice(TbdrQueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, {}, neg, cfg, true), nullptr);
                EXPECT_TRUE(neg.dynamicRenderingSupported);
                EXPECT_TRUE(neg.dynamicRendering);
                EXPECT_FALSE(neg.dynamicRenderingLocalRead);
                EXPECT_EQ(neg.rendering.dynamicRendering, VK_TRUE);
                EXPECT_TRUE(HasStructureInPNextChain(neg.draw.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES));
            }

            // (d) Non-TBDR (hasMemorylessAttachment = false) WITHOUT local_read + preferRenderPassOnTbdr = true -> keeps Dynamic Rendering.
            {
                probe.rendering = true;
                probe.localRead = false;
                VulkanDeviceNegotiation neg;
                ASSERT_EQ(NegotiateVulkanDevice(TbdrQueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, {}, neg, VulkanConfig{}, false), nullptr);
                EXPECT_TRUE(neg.dynamicRenderingSupported);
                EXPECT_TRUE(neg.dynamicRendering);
                EXPECT_FALSE(neg.dynamicRenderingLocalRead);
            }

            // (e) Explicit config.dynamicRendering = false selects RenderPass2 regardless of TBDR or local_read.
            for (const bool hasMemoryless : {false, true}) {
                for (const bool preferRp : {false, true}) {
                    probe.rendering = true;
                    probe.localRead = true;
                    VulkanConfig cfg{};
                    cfg.dynamicRendering       = false;
                    cfg.preferRenderPassOnTbdr = preferRp;
    #ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
                    const auto exts = MakeVkExtensions({VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME});
    #else
                    const auto exts = MakeVkExtensions({});
    #endif
                    VulkanDeviceNegotiation neg;
                    ASSERT_EQ(NegotiateVulkanDevice(TbdrQueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, exts, neg, cfg, hasMemoryless), nullptr);
                    EXPECT_TRUE(neg.dynamicRenderingSupported);
                    EXPECT_FALSE(neg.dynamicRendering);
                    EXPECT_FALSE(neg.dynamicRenderingLocalRead);
                    EXPECT_FALSE(HasStructureInPNextChain(neg.draw.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES));
                }
            }

            // (f) Default trailing parameter (5-arg and 6-arg calls) stays source-compatible and behaves as hasMemorylessAttachment = false.
            {
                probe.rendering = true;
                probe.localRead = false;
                VulkanDeviceNegotiation neg5;
                ASSERT_EQ(NegotiateVulkanDevice(TbdrQueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, {}, neg5), nullptr);
                EXPECT_TRUE(neg5.dynamicRendering);

                VulkanDeviceNegotiation neg6;
                ASSERT_EQ(NegotiateVulkanDevice(TbdrQueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, {}, neg6, VulkanConfig{}), nullptr);
                EXPECT_TRUE(neg6.dynamicRendering);
            }

            gTbdrProbe = nullptr;
        }
#endif

    } // namespace
} // namespace sky::aurora
