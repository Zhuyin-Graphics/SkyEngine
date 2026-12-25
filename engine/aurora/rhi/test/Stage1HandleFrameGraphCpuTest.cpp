#include <aurora/backend/BackendTypes.h>
#include <aurora/rdg/FrameBindings.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/rhi/Core.h>
#include <aurora/rhi/ShaderReflection.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace sky::aurora;

namespace {

    BufferHandle MakeBufferHandle(uint32_t index, uint32_t gen = 1u, uint32_t epoch = 1u) noexcept
    {
        return BufferHandle{index, gen, epoch};
    }

    ImageHandle MakeImageHandle(uint32_t index, uint32_t gen = 1u, uint32_t epoch = 1u) noexcept
    {
        return ImageHandle{index, gen, epoch};
    }

    SamplerHandle MakeSamplerHandle(uint32_t index, uint32_t gen = 1u, uint32_t epoch = 1u) noexcept
    {
        return SamplerHandle{index, gen, epoch};
    }

    ShaderHandle MakeShaderHandle(uint32_t index, uint32_t gen = 1u, uint32_t epoch = 1u) noexcept
    {
        return ShaderHandle{index, gen, epoch};
    }

    SurfaceHandle MakeSurfaceHandle(uint32_t index, uint32_t gen = 1u, uint32_t epoch = 1u) noexcept
    {
        return SurfaceHandle{index, gen, epoch};
    }

    FrameGraphBuffer MakeImportedBuffer(BufferHandle     handle,
                                        BufferUsageFlags usage,
                                        uint64_t         size        = 256u,
                                        bool             initialized = true,
                                        CopyBufferState  initial     = CopyBufferState::COMMON,
                                        CopyBufferState  final       = CopyBufferState::COMMON)
    {
        FrameGraphBuffer buf;
        buf.buffer      = handle;
        buf.usage       = usage;
        buf.size        = size;
        buf.initial     = initial;
        buf.final       = final;
        buf.initialized = initialized;
        return buf;
    }

    FrameGraphBuffer MakeTransientBuffer(BufferUsageFlags usage, uint64_t size = 256u)
    {
        FrameGraphBuffer buf;
        buf.usage     = usage;
        buf.size      = size;
        buf.transient = Buffer::Descriptor{size, usage, MemoryType::GPU_ONLY};
        return buf;
    }

    FrameGraphImage MakeTransientColorImage(PixelFormat format = PixelFormat::RGBA8_UNORM, Extent3D extent = {8u, 8u, 1u})
    {
        FrameGraphImage img;
        img.transient              = true;
        img.initial                = ImageLayout::UNDEFINED;
        img.final                  = ImageLayout::GENERAL;
        img.descriptor.imageType   = ImageType::IMAGE_2D;
        img.descriptor.format      = format;
        img.descriptor.extent      = extent;
        img.descriptor.mipLevels   = 1u;
        img.descriptor.arrayLayers = 1u;
        img.descriptor.samples     = SampleCount::X1;
        img.descriptor.usage       = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_SRC;
        img.descriptor.memory      = MemoryType::GPU_ONLY;
        return img;
    }

    FrameGraphImage MakeImportedColorImage(ImageHandle handle, PixelFormat format = PixelFormat::RGBA8_UNORM, Extent3D extent = {8u, 8u, 1u})
    {
        FrameGraphImage img;
        img.image                  = handle;
        img.transient              = false;
        img.initial                = ImageLayout::GENERAL;
        img.final                  = ImageLayout::GENERAL;
        img.descriptor.imageType   = ImageType::IMAGE_2D;
        img.descriptor.format      = format;
        img.descriptor.extent      = extent;
        img.descriptor.mipLevels   = 1u;
        img.descriptor.arrayLayers = 1u;
        img.descriptor.samples     = SampleCount::X1;
        img.descriptor.usage       = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
        img.descriptor.memory      = MemoryType::GPU_ONLY;
        return img;
    }

    std::shared_ptr<ShaderReflection> MakeEmptyRasterReflection()
    {
        auto refl    = std::make_shared<ShaderReflection>();
        refl->stages = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
        return refl;
    }

    std::shared_ptr<ShaderReflection> MakeEmptyComputeReflection()
    {
        auto refl                = std::make_shared<ShaderReflection>();
        refl->stages             = ShaderStageFlagBit::CS;
        refl->threadGroupSize[0] = 1u;
        refl->threadGroupSize[1] = 1u;
        refl->threadGroupSize[2] = 1u;
        return refl;
    }

    std::shared_ptr<ShaderReflection> MakeSampledRasterReflection(ShaderStageFlags imageStages   = ShaderStageFlagBit::FS,
                                                                  ShaderStageFlags samplerStages = ShaderStageFlagBit::FS,
                                                                  uint32_t         components    = 4u)
    {
        auto refl    = std::make_shared<ShaderReflection>();
        refl->stages = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;

        ShaderResource tex;
        tex.name    = "gSource";
        tex.set     = 0u;
        tex.binding = 0u;
        tex.count   = 1u;
        tex.type    = ShaderResourceType::SAMPLED_IMAGE;
        tex.texture = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, components};
        tex.access  = ShaderResourceAccess::READ_ONLY;
        tex.stages  = imageStages;
        refl->resources.push_back(tex);

        ShaderResource smp;
        smp.name    = "gSampler";
        smp.set     = 0u;
        smp.binding = 1u;
        smp.count   = 1u;
        smp.type    = ShaderResourceType::SAMPLER;
        smp.sampler = ShaderSamplerType::REGULAR;
        smp.stages  = samplerStages;
        refl->resources.push_back(smp);

        refl->declarations = refl->resources;
        return refl;
    }

    bool GroupsEquivalent(const FrameBindingGroup *lhs, const FrameBindingGroup *rhs) noexcept
    {
        const FrameBindingGroupLess  less;
        const FrameBindingGroupEqual equal;
        const bool                   orderEq = !less(lhs, rhs) && !less(rhs, lhs);
        EXPECT_EQ(orderEq, equal(lhs, rhs));
        return orderEq;
    }

} // namespace

TEST(Stage1HandleFrameGraphCpuTest, FrameGraphBufferMutualExclusionDuplicateIdentityUsageMismatchAndPartialRanges)
{
    // Valid pure-handle copy graph between imported and transient buffers.
    {
        FrameGraphData data;
        data.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(0u), BufferUsageFlagBit::TRANSFER_SRC, 128u, true));
        data.buffers.push_back(MakeTransientBuffer(BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC, 128u));
        data.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(1u), BufferUsageFlagBit::TRANSFER_DST, 128u, false));
        data.passes.push_back(BufferCopyPass{{1u, 0u}, {1u, 1u}, 0u, 0u, 128u});
        data.passes.push_back(BufferCopyPass{{1u, 1u}, {1u, 2u}, 0u, 0u, 128u});
        data.exports.push_back({{1u, 2u}, 0u, 128u});

        const auto analyzed = AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(data)));
        ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed));
        EXPECT_EQ(std::get<FrameGraphAnalysis>(analyzed).livePasses, (std::vector<uint32_t>{0u, 1u}));
    }

    // Transient vs imported mutual exclusion: both set OR neither set must fail.
    {
        FrameGraphData both;
        auto           buf = MakeImportedBuffer(MakeBufferHandle(0u), BufferUsageFlagBit::TRANSFER_SRC, 64u, true);
        buf.transient      = Buffer::Descriptor{64u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY};
        both.buffers.push_back(buf);
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(both)))));

        FrameGraphData neither;
        FrameGraphBuffer empty;
        empty.usage = BufferUsageFlagBit::TRANSFER_SRC;
        empty.size  = 64u;
        neither.buffers.push_back(empty);
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(neither)))));
    }

    // Duplicate BufferHandle identity must be rejected, while differing generation is distinct.
    {
        FrameGraphData dup;
        dup.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(5u, 2u, 1u), BufferUsageFlagBit::TRANSFER_SRC, 64u, true));
        dup.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(5u, 2u, 1u), BufferUsageFlagBit::TRANSFER_SRC, 64u, true));
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(dup)))));

        FrameGraphData distinctGen;
        distinctGen.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(5u, 2u, 1u), BufferUsageFlagBit::TRANSFER_SRC, 64u, true));
        distinctGen.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(5u, 3u, 1u), BufferUsageFlagBit::TRANSFER_DST, 64u, false));
        distinctGen.passes.push_back(BufferCopyPass{{1u, 0u}, {1u, 1u}, 0u, 0u, 64u});
        distinctGen.exports.push_back({{1u, 1u}, 0u, 64u});
        EXPECT_TRUE(std::holds_alternative<FrameGraphAnalysis>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(distinctGen)))));
    }

    // Usage mismatch rejection: copy source missing TRANSFER_SRC, copy destination missing TRANSFER_DST, zero size, END state.
    {
        FrameGraphData badSrc;
        badSrc.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(0u), BufferUsageFlagBit::UNIFORM, 64u, true));
        badSrc.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(1u), BufferUsageFlagBit::TRANSFER_DST, 64u, false));
        badSrc.passes.push_back(BufferCopyPass{{1u, 0u}, {1u, 1u}, 0u, 0u, 64u});
        badSrc.exports.push_back({{1u, 1u}, 0u, 64u});
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(badSrc)))));

        FrameGraphData badDst;
        badDst.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(0u), BufferUsageFlagBit::TRANSFER_SRC, 64u, true));
        badDst.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(1u), BufferUsageFlagBit::STORAGE, 64u, false));
        badDst.passes.push_back(BufferCopyPass{{1u, 0u}, {1u, 1u}, 0u, 0u, 64u});
        badDst.exports.push_back({{1u, 1u}, 0u, 64u});
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(badDst)))));

        FrameGraphData zeroSize;
        zeroSize.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(0u), BufferUsageFlagBit::TRANSFER_SRC, 0u, false));
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(zeroSize)))));

        FrameGraphData badState;
        badState.buffers.push_back(
            MakeImportedBuffer(MakeBufferHandle(0u), BufferUsageFlagBit::TRANSFER_SRC, 64u, true, CopyBufferState::END, CopyBufferState::COMMON));
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(badState)))));
    }

    // Partial initializedRanges: adjacent/overlapping spans merge cleanly; reading a hole fails.
    {
        FrameGraphBuffer partial = MakeImportedBuffer(MakeBufferHandle(0u), BufferUsageFlagBit::TRANSFER_SRC, 256u, false);
        partial.initializedRanges = {{32u, 32u}, {0u, 32u}, {128u, 64u}};
        const auto resolved = ResolveInitializedBufferContents(partial);
        ASSERT_TRUE(std::holds_alternative<std::vector<BufferContentRange>>(resolved));
        EXPECT_EQ(std::get<std::vector<BufferContentRange>>(resolved), (std::vector<BufferContentRange>{{0u, 64u}, {128u, 64u}}));

        FrameGraphData ok;
        ok.buffers.push_back(partial);
        ok.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(1u), BufferUsageFlagBit::TRANSFER_DST, 256u, false));
        ok.passes.push_back(BufferCopyPass{{1u, 0u}, {1u, 1u}, 16u, 0u, 48u});
        ok.passes.push_back(BufferCopyPass{{1u, 0u}, {1u, 1u}, 128u, 48u, 64u});
        ok.exports.push_back({{1u, 1u}, 0u, 112u});
        EXPECT_TRUE(std::holds_alternative<FrameGraphAnalysis>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(ok)))));

        FrameGraphData hole;
        hole.buffers.push_back(partial);
        hole.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(1u), BufferUsageFlagBit::TRANSFER_DST, 256u, false));
        hole.passes.push_back(BufferCopyPass{{1u, 0u}, {1u, 1u}, 48u, 0u, 96u});
        hole.exports.push_back({{1u, 1u}, 0u, 96u});
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(hole)))));

        // Conflicting whole + partial, transient + partial, out-of-bounds, and over-budget ranges rejected.
        auto conflictWhole        = partial;
        conflictWhole.initialized = true;
        EXPECT_TRUE(std::holds_alternative<FrameError>(ResolveInitializedBufferContents(conflictWhole)));

        auto oobRange              = partial;
        oobRange.initializedRanges = {{200u, 100u}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(ResolveInitializedBufferContents(oobRange)));

        auto overflowRange              = partial;
        overflowRange.initializedRanges = {{UINT64_MAX - 8ull, 16u}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(ResolveInitializedBufferContents(overflowRange)));

        auto overBudget = partial;
        overBudget.initializedRanges.assign(MAX_BUFFER_INITIAL_RANGES + 1u, {0u, 1u});
        EXPECT_TRUE(std::holds_alternative<FrameError>(ResolveInitializedBufferContents(overBudget)));
    }
}

TEST(Stage1HandleFrameGraphCpuTest, FrameGraphImagePresentLayoutLegalitySurfaceVsNonSurface)
{
    // Surface-backed image with valid ImageHandle, SurfaceHandle, and nonzero acquireSerial allows final PRESENT.
    {
        FrameGraphData data;
        auto           surfImg       = MakeImportedColorImage(MakeImageHandle(0u), PixelFormat::BGRA8_UNORM, {16u, 16u, 1u});
        surfImg.surface              = MakeSurfaceHandle(0u);
        surfImg.surfaceAcquireSerial = 42u;
        surfImg.initial              = ImageLayout::UNDEFINED;
        surfImg.final                = ImageLayout::PRESENT;
        data.images.push_back(surfImg);

        FrameRasterPass pass;
        pass.color = {1u, 0u};
        pass.load  = LoadOp::CLEAR;
        pass.store = StoreOp::STORE;
        data.passes.push_back(pass);
        data.imageExports.push_back({1u, 0u});

        const auto analyzed = AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(data)));
        ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed));
        EXPECT_EQ(std::get<FrameGraphAnalysis>(analyzed).livePasses, (std::vector<uint32_t>{0u}));
    }

    // Non-surface imported image with PRESENT final or initial layout must be rejected.
    for (const bool presentAsInitial : {false, true}) {
        FrameGraphData data;
        auto           img = MakeImportedColorImage(MakeImageHandle(0u), PixelFormat::BGRA8_UNORM, {16u, 16u, 1u});
        img.initial        = presentAsInitial ? ImageLayout::PRESENT : ImageLayout::UNDEFINED;
        img.final          = presentAsInitial ? ImageLayout::GENERAL : ImageLayout::PRESENT;
        data.images.push_back(img);

        FrameRasterPass pass;
        pass.color = {1u, 0u};
        data.passes.push_back(pass);
        data.imageExports.push_back({1u, 0u});

        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(data)))))
            << "presentAsInitial=" << presentAsInitial;
    }

    // Transient image with PRESENT final layout must be rejected.
    {
        FrameGraphData data;
        auto           img = MakeTransientColorImage(PixelFormat::BGRA8_UNORM, {16u, 16u, 1u});
        img.final          = ImageLayout::PRESENT;
        data.images.push_back(img);
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(data)))));
    }

    // SurfaceHandle set with surfaceAcquireSerial == 0, or acquireSerial != 0 without SurfaceHandle, must be rejected.
    {
        FrameGraphData missingSerial;
        auto           img       = MakeImportedColorImage(MakeImageHandle(0u), PixelFormat::BGRA8_UNORM, {16u, 16u, 1u});
        img.surface              = MakeSurfaceHandle(0u);
        img.surfaceAcquireSerial = 0u;
        img.initial              = ImageLayout::UNDEFINED;
        img.final                = ImageLayout::PRESENT;
        missingSerial.images.push_back(img);
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(missingSerial)))));

        FrameGraphData straySerial;
        auto           img2       = MakeImportedColorImage(MakeImageHandle(0u), PixelFormat::BGRA8_UNORM, {16u, 16u, 1u});
        img2.surfaceAcquireSerial = 7u;
        img2.initial              = ImageLayout::UNDEFINED;
        img2.final                = ImageLayout::GENERAL;
        straySerial.images.push_back(img2);
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(straySerial)))));
    }

    // Transient + valid ImageHandle, duplicate ImageHandle, and END layout must be rejected.
    {
        FrameGraphData both;
        auto           img = MakeImportedColorImage(MakeImageHandle(3u));
        img.transient      = true;
        both.images.push_back(img);
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(both)))));

        FrameGraphData dup;
        dup.images.push_back(MakeImportedColorImage(MakeImageHandle(3u, 1u, 1u)));
        dup.images.push_back(MakeImportedColorImage(MakeImageHandle(3u, 1u, 1u)));
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(dup)))));

        FrameGraphData badLayout;
        auto           endImg = MakeImportedColorImage(MakeImageHandle(4u));
        endImg.final          = ImageLayout::END;
        badLayout.images.push_back(endImg);
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(badLayout)))));
    }
}

TEST(Stage1HandleFrameGraphCpuTest, CompressedInitializedRegionsBlockAlignmentAcrossBC5BC7AndASTC)
{
    struct CompressedCase {
        PixelFormat format;
        uint32_t    blockW;
        uint32_t    blockH;
        Extent3D    extent;
    };

    const std::array<CompressedCase, 6> cases = {{
        {PixelFormat::BC5_UNORM_BLOCK, 4u, 4u, {16u, 16u, 1u}},
        {PixelFormat::BC7_UNORM_BLOCK, 4u, 4u, {16u, 16u, 1u}},
        {PixelFormat::BC7_SRGB_BLOCK, 4u, 4u, {16u, 16u, 1u}},
        {PixelFormat::ASTC_4x4_UNORM_BLOCK, 4u, 4u, {16u, 16u, 1u}},
        {PixelFormat::ASTC_6x6_UNORM_BLOCK, 6u, 6u, {24u, 24u, 1u}},
        {PixelFormat::ASTC_8x8_UNORM_BLOCK, 8u, 8u, {32u, 32u, 1u}},
    }};

    for (const auto &tc : cases) {
        FrameGraphImage img;
        img.image                  = MakeImageHandle(0u);
        img.descriptor.imageType   = ImageType::IMAGE_2D;
        img.descriptor.format      = tc.format;
        img.descriptor.extent      = tc.extent;
        img.descriptor.mipLevels   = 2u;
        img.descriptor.arrayLayers = 1u;
        img.descriptor.samples     = SampleCount::X1;
        img.descriptor.usage       = ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::SAMPLED;
        img.initial                = ImageLayout::SHADER_READ_ONLY;
        img.final                  = ImageLayout::SHADER_READ_ONLY;

        // Block-aligned sub-rect at mip 0 must succeed.
        img.initializedRegions = {{0u, 0u, {{static_cast<int32_t>(tc.blockW), 0}, {tc.blockW * 2u, tc.blockH}}}};
        const auto valid       = ResolveInitializedImageContents(img);
        ASSERT_TRUE(std::holds_alternative<ResolvedImageContents>(valid)) << "format=" << static_cast<uint32_t>(tc.format);
        EXPECT_FALSE(std::get<ResolvedImageContents>(valid).ranges.empty());

        FrameGraphData validData;
        validData.images.push_back(img);
        EXPECT_TRUE(std::holds_alternative<FrameGraphAnalysis>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(validData)))));

        // Misaligned X offset rejected.
        auto badOffX               = img;
        badOffX.initializedRegions = {{0u, 0u, {{1, 0}, {tc.blockW, tc.blockH}}}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(ResolveInitializedImageContents(badOffX)))
            << "badOffX format=" << static_cast<uint32_t>(tc.format);

        // Misaligned Y offset rejected.
        auto badOffY               = img;
        badOffY.initializedRegions = {{0u, 0u, {{0, 1}, {tc.blockW, tc.blockH}}}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(ResolveInitializedImageContents(badOffY)))
            << "badOffY format=" << static_cast<uint32_t>(tc.format);

        // Misaligned width not reaching image right edge rejected.
        auto badExtW               = img;
        badExtW.initializedRegions = {{0u, 0u, {{0, 0}, {tc.blockW + 2u, tc.blockH}}}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(ResolveInitializedImageContents(badExtW)))
            << "badExtW format=" << static_cast<uint32_t>(tc.format);

        // Misaligned height not reaching image bottom edge rejected.
        auto badExtH               = img;
        badExtH.initializedRegions = {{0u, 0u, {{0, 0}, {tc.blockW, tc.blockH - 1u}}}};
        EXPECT_TRUE(std::holds_alternative<FrameError>(ResolveInitializedImageContents(badExtH)))
            << "badExtH format=" << static_cast<uint32_t>(tc.format);
    }

    // Edge-clamped tail mip smaller than block size (e.g. 2x2 mip 2 of 10x10 BC7) must be accepted for full mip rect.
    FrameGraphImage tailImg;
    tailImg.image                  = MakeImageHandle(1u);
    tailImg.descriptor.imageType   = ImageType::IMAGE_2D;
    tailImg.descriptor.format      = PixelFormat::BC7_UNORM_BLOCK;
    tailImg.descriptor.extent      = {10u, 10u, 1u};
    tailImg.descriptor.mipLevels   = 3u;
    tailImg.descriptor.arrayLayers = 1u;
    tailImg.descriptor.usage       = ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::SAMPLED;
    tailImg.initial                = ImageLayout::SHADER_READ_ONLY;
    tailImg.final                  = ImageLayout::SHADER_READ_ONLY;
    tailImg.initializedRegions     = {{2u, 0u, {{0, 0}, {2u, 2u}}}};
    EXPECT_TRUE(std::holds_alternative<ResolvedImageContents>(ResolveInitializedImageContents(tailImg)));
}

TEST(Stage1HandleFrameGraphCpuTest, GraphShaderAndSamplerMetadataLookupMissingRejectionAndFormatFeatures)
{
    const auto shaderH = MakeShaderHandle(10u, 3u, 2u);
    const auto smpH    = MakeSamplerHandle(20u, 5u, 2u);
    const auto refl    = MakeSampledRasterReflection(ShaderStageFlagBit::FS, ShaderStageFlagBit::FS, 4u);

    BackendSamplerDesc linearSmp{};
    linearSmp.minFilter  = Filter::LINEAR;
    linearSmp.magFilter  = Filter::LINEAR;
    linearSmp.mipmapMode = MipFilter::LINEAR;

    FrameGraphData data;
    data.shaders.push_back(GraphShaderMetadata{shaderH, refl});
    data.samplers.push_back(GraphSamplerMetadata{smpH, linearSmp});

    // Direct metadata lookup validates full handle (index + generation + epoch).
    EXPECT_EQ(data.FindShaderReflection(shaderH), refl.get());
    EXPECT_EQ(data.FindShaderReflection(ShaderHandle{}), nullptr);
    EXPECT_EQ(data.FindShaderReflection(MakeShaderHandle(10u, 4u, 2u)), nullptr);
    EXPECT_EQ(data.FindShaderReflection(MakeShaderHandle(10u, 3u, 9u)), nullptr);

    const auto *foundSmp = data.FindSamplerDesc(smpH);
    ASSERT_NE(foundSmp, nullptr);
    EXPECT_EQ(foundSmp->minFilter, Filter::LINEAR);
    EXPECT_EQ(data.FindSamplerDesc(SamplerHandle{}), nullptr);
    EXPECT_EQ(data.FindSamplerDesc(MakeSamplerHandle(20u, 6u, 2u)), nullptr);
    EXPECT_EQ(data.FindSamplerDesc(MakeSamplerHandle(20u, 5u, 9u)), nullptr);

    // Complete sampling graph using pure handles + embedded metadata succeeds.
    data.images.push_back(MakeTransientColorImage(PixelFormat::RGBA8_UNORM));
    auto floatTex = MakeTransientColorImage(PixelFormat::RGBA32_SFLOAT);
    data.images.push_back(floatTex);

    FrameRasterPass initTex;
    initTex.color = {1u, 1u};
    data.passes.push_back(initTex);

    RasterDraw draw;
    draw.shader         = shaderH;
    draw.command        = {3u, 1u, 0u, 0u};
    draw.scissor.extent = {8u, 8u};
    RasterBindingDraft draft;
    draft.images.push_back({0u, 0u, {1u, 1u}, {}});
    draft.samplers.push_back({0u, 1u, smpH});
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *refl, std::move(draft))));

    FrameRasterPass samplePass;
    samplePass.color      = {1u, 0u};
    samplePass.sideEffect = true;
    samplePass.draws.push_back(std::move(draw));
    data.passes.push_back(std::move(samplePass));

    const auto analyzed = AnalyzeFrameGraph(FrozenFrameGraph(1u, data));
    ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed));

    // ValidateFrameFormatFeatures consumes GraphSamplerMetadata::desc purely on CPU.
    const auto noFilter = [](PixelFormat) { return PixelFormatFeatureFlagBit::COLOR | PixelFormatFeatureFlagBit::SAMPLE; };
    const auto withFilter = [](PixelFormat) {
        return PixelFormatFeatureFlagBit::COLOR | PixelFormatFeatureFlagBit::SAMPLE | PixelFormatFeatureFlagBit::SAMPLE_FILTER;
    };
    const auto rejectedFilter = ValidateFrameFormatFeatures(data, std::get<FrameGraphAnalysis>(analyzed), noFilter);
    ASSERT_TRUE(rejectedFilter.has_value());
    EXPECT_EQ(rejectedFilter->code, FrameErrorCode::UNSUPPORTED);
    EXPECT_FALSE(ValidateFrameFormatFeatures(data, std::get<FrameGraphAnalysis>(analyzed), withFilter).has_value());

    // Missing shader metadata is rejected cleanly by AnalyzeFrameGraph (even on dead passes).
    {
        auto missingShader = data;
        missingShader.shaders.clear();
        std::get<FrameRasterPass>(missingShader.passes[1]).sideEffect = false;
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(missingShader)))));
    }

    // Null reflection pointer inside GraphShaderMetadata is rejected cleanly.
    {
        auto nullRefl                     = data;
        nullRefl.shaders[0].reflection    = nullptr;
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(nullRefl)))));
    }

    // Missing sampler metadata is rejected cleanly by AnalyzeFrameGraph.
    {
        auto missingSampler = data;
        missingSampler.samplers.clear();
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(missingSampler)))));
    }

    // Compute pass with unregistered ShaderHandle is rejected cleanly.
    {
        FrameGraphData csData;
        FrameComputePass csPass;
        csPass.shader     = MakeShaderHandle(99u, 1u, 1u);
        csPass.dispatch   = CmdDispatch{1u, 1u, 1u};
        csPass.sideEffect = true;
        csData.passes.push_back(std::move(csPass));
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(csData)))));
    }
}

TEST(Stage1HandleFrameGraphCpuTest, PureHandleFrameBindingGroupCanonicalizationDeterministicHashingAndExplicitReflectionHelpers)
{
    const auto shaderA = MakeShaderHandle(1u, 1u, 1u);
    const auto shaderB = MakeShaderHandle(1u, 2u, 1u);
    const auto shaderC = MakeShaderHandle(1u, 1u, 2u);
    const auto smpA    = MakeSamplerHandle(7u, 1u, 1u);
    const auto smpB    = MakeSamplerHandle(7u, 2u, 1u);

    auto makeGroupData = [&](ShaderHandle owner, SamplerHandle smp) {
        FrameBindingGroupData d;
        d.layoutOwner = owner;
        d.set         = 1u;
        d.buffers     = {
            {5u, {{42u, 1u}, 64u, 32u}, FrameBufferBindingKind::STORAGE},
            {0u, {{42u, 0u}, 0u, 16u}, FrameBufferBindingKind::UNIFORM},
        };
        d.images   = {{3u, {42u, 0u}, {}, FrameImageBindingKind::SAMPLED}, {1u, {42u, 1u}, {}, FrameImageBindingKind::SAMPLED}};
        d.samplers = {{4u, smp}, {2u, MakeSamplerHandle(8u, 1u, 1u)}};
        return d;
    };

    const auto        baseData = makeGroupData(shaderA, smpA);
    FrameBindingGroup g1(baseData);

    // Reversed input order must canonicalize to identical sorted data, equal hash, and equivalence.
    auto reorderedData = baseData;
    std::reverse(reorderedData.buffers.begin(), reorderedData.buffers.end());
    std::reverse(reorderedData.images.begin(), reorderedData.images.end());
    std::reverse(reorderedData.samplers.begin(), reorderedData.samplers.end());
    FrameBindingGroup g2(reorderedData);

    EXPECT_TRUE(GroupsEquivalent(&g1, &g2));
    EXPECT_EQ(g1.GetHash(), g2.GetHash());
    EXPECT_EQ(FrameBindingGroupHash{}(&g1), FrameBindingGroupHash{}(&g2));
    ASSERT_EQ(g2.GetData().buffers.size(), 2u);
    EXPECT_EQ(g2.GetData().buffers[0].binding, 0u);
    EXPECT_EQ(g2.GetData().buffers[1].binding, 5u);
    EXPECT_EQ(g2.GetData().images[0].binding, 1u);
    EXPECT_EQ(g2.GetData().samplers[0].binding, 2u);

    // Independent construction across simulated frames yields bit-identical deterministic hash.
    const uint64_t hashFrame1 = FrameBindingGroup(makeGroupData(shaderA, smpA)).GetHash();
    const uint64_t hashFrame2 = FrameBindingGroup(makeGroupData(shaderA, smpA)).GetHash();
    EXPECT_EQ(hashFrame1, hashFrame2);
    EXPECT_EQ(hashFrame1, g1.GetHash());

    // Changing ShaderHandle generation/epoch or SamplerHandle generation breaks equality.
    const FrameBindingGroup diffShaderGen(makeGroupData(shaderB, smpA));
    const FrameBindingGroup diffShaderEpoch(makeGroupData(shaderC, smpA));
    const FrameBindingGroup diffSamplerGen(makeGroupData(shaderA, smpB));
    EXPECT_FALSE(GroupsEquivalent(&g1, &diffShaderGen));
    EXPECT_FALSE(GroupsEquivalent(&g1, &diffShaderEpoch));
    EXPECT_FALSE(GroupsEquivalent(&g1, &diffSamplerGen));

    // FreezeRasterBindingGroup & SetRasterBindings take explicit const ShaderReflection &.
    const auto         refl = MakeSampledRasterReflection();
    RasterBindingDraft draft;
    draft.images.push_back({0u, 0u, {42u, 0u}, {}});
    draft.samplers.push_back({0u, 1u, smpA});

    const auto frozenUseRes = FreezeRasterBindingGroup(shaderA, *refl, 0u, draft);
    ASSERT_TRUE(std::holds_alternative<FrameBindingGroupUse>(frozenUseRes));
    const auto &frozenUse = std::get<FrameBindingGroupUse>(frozenUseRes);
    ASSERT_NE(frozenUse.group, nullptr);
    EXPECT_EQ(frozenUse.group->GetData().layoutOwner, shaderA);
    ASSERT_EQ(frozenUse.group->GetData().samplers.size(), 1u);
    EXPECT_EQ(frozenUse.group->GetData().samplers[0].sampler, smpA);

    // Invalid ShaderHandle fails FreezeRasterBindingGroup cleanly.
    EXPECT_TRUE(std::holds_alternative<FrameError>(FreezeRasterBindingGroup(ShaderHandle{}, *refl, 0u, draft)));

    // SetRasterBindings publishes groups and preserves prior published groups on failure.
    RasterDraw draw;
    draw.shader = shaderA;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *refl, draft)));
    const auto published = draw.groups[0].group;
    ASSERT_NE(published, nullptr);
    EXPECT_FALSE(ValidateBindingGroups(shaderA, draw.groups).has_value());
    EXPECT_TRUE(ValidateBindingGroups(shaderB, draw.groups).has_value());

    // Round-trip via ResolveRasterBindings preserves pure-handle SamplerHandle.
    const auto resolvedDraft = ResolveRasterBindings(draw);
    ASSERT_EQ(resolvedDraft.samplers.size(), 1u);
    EXPECT_EQ(resolvedDraft.samplers[0].sampler, smpA);

    // Out-of-bounds set fails SetRasterBindings without mutating previously published groups.
    auto badDraft              = draft;
    badDraft.samplers[0].set   = MAX_SHADER_SETS;
    EXPECT_TRUE(std::holds_alternative<FrameError>(SetRasterBindings(draw, *refl, std::move(badDraft))));
    EXPECT_EQ(draw.groups[0].group, published);

    draw.shader = ShaderHandle{};
    EXPECT_TRUE(std::holds_alternative<FrameError>(SetRasterBindings(draw, *refl, draft)));
    EXPECT_EQ(draw.groups[0].group, published);
}

TEST(Stage1HandleFrameGraphCpuTest, FramePushConstantsBoundariesAlignmentAndReflectedCoverage)
{
    auto rasterRefl = MakeEmptyRasterReflection();
    rasterRefl->pushConstants.push_back(PushConstantRange{ShaderStageFlagBit::VS | ShaderStageFlagBit::FS, 0u, 64u});

    const auto rasterShader = MakeShaderHandle(1u);
    auto       makeRaster   = [&](FramePushConstants pc) {
        FrameGraphData data;
        data.shaders.push_back({rasterShader, rasterRefl});
        data.images.push_back(MakeTransientColorImage());
        FrameRasterPass pass;
        pass.color      = {1u, 0u};
        pass.sideEffect = true;
        RasterDraw draw;
        draw.shader        = rasterShader;
        draw.command       = {3u, 1u, 0u, 0u};
        draw.scissor       = {{0, 0}, {8u, 8u}};
        draw.pushConstants = pc;
        pass.draws.push_back(std::move(draw));
        data.passes.push_back(std::move(pass));
        return data;
    };

    // Valid 64B 4-byte aligned payload accepted.
    FramePushConstants validRaster{};
    validRaster.size   = 64u;
    validRaster.stages = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
    validRaster.data[0] = 0x42u;
    EXPECT_FALSE(ValidatePushConstants(validRaster, *rasterRefl, ShaderStageFlagBit::VS | ShaderStageFlagBit::FS).has_value());
    EXPECT_TRUE(std::holds_alternative<FrameGraphAnalysis>(AnalyzeFrameGraph(FrozenFrameGraph(1u, makeRaster(validRaster)))));

    // Exact 128B maximum accepted when reflection matches.
    auto maxRefl = MakeEmptyComputeReflection();
    maxRefl->pushConstants.push_back(PushConstantRange{ShaderStageFlagBit::CS, 0u, MAX_PUSH_CONSTANT_BYTES});
    FramePushConstants validMax{};
    validMax.size   = MAX_PUSH_CONSTANT_BYTES;
    validMax.stages = ShaderStageFlagBit::CS;
    EXPECT_FALSE(ValidatePushConstants(validMax, *maxRefl, ShaderStageFlagBit::CS).has_value());

    // Oversized (> 128B) rejected.
    for (const uint32_t badSize : {132u, 256u, UINT32_MAX}) {
        auto oversized = validRaster;
        oversized.size = badSize;
        EXPECT_TRUE(ValidatePushConstants(oversized, *rasterRefl, ShaderStageFlagBit::VS | ShaderStageFlagBit::FS).has_value()) << badSize;
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, makeRaster(oversized))))) << badSize;
    }

    // Unaligned sizes (1, 2, 3, 6, 66, 127) rejected.
    for (const uint32_t badSize : {1u, 2u, 3u, 6u, 66u, 127u}) {
        auto unaligned = validRaster;
        unaligned.size = badSize;
        EXPECT_TRUE(ValidatePushConstants(unaligned, *rasterRefl, ShaderStageFlagBit::VS | ShaderStageFlagBit::FS).has_value()) << badSize;
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, makeRaster(unaligned))))) << badSize;
    }

    // Undersized payload (32B vs 64B reflected) and omitted push constants (0B vs 64B reflected) rejected.
    for (const uint32_t under : {0u, 32u}) {
        auto underPc = validRaster;
        underPc.size = under;
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, makeRaster(underPc))))) << under;
    }

    // Disallowed stage (CS on raster draw) and missing required reflected stage (VS-only when VS|FS reflected) rejected.
    {
        auto wrongStage   = validRaster;
        wrongStage.stages = ShaderStageFlagBit::CS;
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, makeRaster(wrongStage)))));

        auto partialStage   = validRaster;
        partialStage.stages = ShaderStageFlagBit::VS;
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, makeRaster(partialStage)))));
    }

    // Non-empty push constants on a shader declaring no push constants rejected.
    {
        const auto noPcShader = MakeShaderHandle(2u);
        FrameGraphData data;
        data.shaders.push_back({noPcShader, MakeEmptyComputeReflection()});
        FrameComputePass pass;
        pass.shader               = noPcShader;
        pass.dispatch             = CmdDispatch{1u, 1u, 1u};
        pass.sideEffect           = true;
        pass.pushConstants.size   = 16u;
        pass.pushConstants.stages = ShaderStageFlagBit::CS;
        data.passes.push_back(std::move(pass));
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(data)))));
    }
}

TEST(Stage1HandleFrameGraphCpuTest, GpuDrivenIndirectRetainsUpstreamProducersAndEnforcesStorageHazardRules)
{
    // Pass 0 copies initial dst -> Pass 1 writes args -> Pass 2 indirect CS reads args (INDIRECT+RO STORAGE+UBO) ->
    // Pass 3 indirect raster renders color target.
    const auto prodShader     = MakeShaderHandle(1u);
    const auto indirectCs     = MakeShaderHandle(2u);
    const auto indirectRaster = MakeShaderHandle(3u);

    auto prodRefl = MakeEmptyComputeReflection();
    {
        ShaderResource outArgs;
        outArgs.name       = "gArgsOut";
        outArgs.set        = 0u;
        outArgs.binding    = 0u;
        outArgs.type       = ShaderResourceType::STORAGE_BUFFER;
        outArgs.access     = ShaderResourceAccess::READ_WRITE;
        outArgs.bufferKind = ShaderBufferKind::RAW;
        outArgs.stages     = ShaderStageFlagBit::CS;
        prodRefl->resources.push_back(outArgs);
        prodRefl->declarations = prodRefl->resources;
    }

    auto indCsRefl = MakeEmptyComputeReflection();
    {
        ShaderResource roStorage;
        roStorage.name       = "gReadOnly";
        roStorage.set        = 0u;
        roStorage.binding    = 0u;
        roStorage.type       = ShaderResourceType::STORAGE_BUFFER;
        roStorage.access     = ShaderResourceAccess::READ_ONLY;
        roStorage.bufferKind = ShaderBufferKind::RAW;
        roStorage.stages     = ShaderStageFlagBit::CS;

        ShaderResource ubo;
        ubo.name    = "gParams";
        ubo.set     = 0u;
        ubo.binding = 1u;
        ubo.type    = ShaderResourceType::UNIFORM_BUFFER;
        ubo.access  = ShaderResourceAccess::READ_ONLY;
        ubo.stages  = ShaderStageFlagBit::CS;

        ShaderResource rwOut;
        rwOut.name       = "gResult";
        rwOut.set        = 0u;
        rwOut.binding    = 2u;
        rwOut.type       = ShaderResourceType::STORAGE_BUFFER;
        rwOut.access     = ShaderResourceAccess::READ_WRITE;
        rwOut.bufferKind = ShaderBufferKind::RAW;
        rwOut.stages     = ShaderStageFlagBit::CS;

        indCsRefl->resources    = {roStorage, ubo, rwOut};
        indCsRefl->declarations = indCsRefl->resources;

        ShaderBlockLayout paramsBlock;
        paramsBlock.name       = "gParams";
        paramsBlock.structName = "ParamsData";
        paramsBlock.set        = 0u;
        paramsBlock.binding    = 1u;
        paramsBlock.size       = 16u;
        paramsBlock.alignment  = 16u;
        ShaderBlockMember valMember;
        valMember.name        = "value";
        valMember.size        = 16u;
        valMember.alignment   = 16u;
        valMember.scalarType  = ShaderScalarType::FLOAT;
        valMember.kind        = ShaderTypeKind::VECTOR;
        valMember.cols        = 4u;
        paramsBlock.members.push_back(valMember);
        indCsRefl->blocks.push_back(paramsBlock);
        indCsRefl->declaredBlocks.push_back(paramsBlock);
    }

    const auto rasterRefl = MakeEmptyRasterReflection();

    FrameGraphData data;
    data.shaders.push_back({prodShader, prodRefl});
    data.shaders.push_back({indirectCs, indCsRefl});
    data.shaders.push_back({indirectRaster, rasterRefl});

    // Buffer 0: imported initial clear source.
    data.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(0u), BufferUsageFlagBit::TRANSFER_SRC, 64u, true));
    // Buffer 1: transient output buffer initialized by Pass 0, modified by indirect Pass 2.
    data.buffers.push_back(MakeTransientBuffer(BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::STORAGE, 64u));
    // Buffer 2: imported persistent indirect/storage/uniform buffer written by Pass 1, read by Pass 2 & Pass 3.
    data.buffers.push_back(MakeImportedBuffer(
        MakeBufferHandle(2u), BufferUsageFlagBit::INDIRECT | BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::UNIFORM, 128u, false));
    // Image 0: output color target.
    data.images.push_back(MakeTransientColorImage());

    // Pass 0: upstream copy initializes buffer 1.
    data.passes.push_back(BufferCopyPass{{1u, 0u}, {1u, 1u}, 0u, 0u, 64u});

    // Pass 1: compute producer fills indirect arguments + params in buffer 2.
    {
        FrameComputePass prod;
        prod.shader   = prodShader;
        prod.dispatch = CmdDispatch{1u, 1u, 1u};
        ComputeBindingDraft draft;
        draft.buffers.push_back({0u, 0u, {{1u, 2u}, 0u, 128u}, 0u, FrameAccessMode::WRITE, FrameBufferBindingKind::STORAGE,
                                 ShaderResourceAccess::READ_WRITE, ShaderBufferKind::RAW, 0u});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(prod, std::move(draft))));
        data.passes.push_back(std::move(prod));
    }

    // Pass 2: ComputeIndirectDispatch reads disjoint INDIRECT [0,16) + RO STORAGE [16,32) + UNIFORM [32,48) on buffer 2.
    {
        FrameComputePass ind;
        ind.shader   = indirectCs;
        ind.dispatch = ComputeIndirectDispatch{{{1u, 2u}, 0u, 16u}};
        ComputeBindingDraft draft;
        draft.buffers.push_back({0u, 0u, {{1u, 2u}, 16u, 16u}, 0u, FrameAccessMode::READ, FrameBufferBindingKind::STORAGE,
                                 ShaderResourceAccess::READ_ONLY, ShaderBufferKind::RAW, 0u});
        draft.buffers.push_back({0u, 1u, {{1u, 2u}, 32u, 16u}, 0u, FrameAccessMode::READ, FrameBufferBindingKind::UNIFORM});
        draft.buffers.push_back({0u, 2u, {{1u, 1u}, 0u, 64u}, 0u, FrameAccessMode::WRITE, FrameBufferBindingKind::STORAGE,
                                 ShaderResourceAccess::READ_WRITE, ShaderBufferKind::RAW, 0u});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(ind, std::move(draft))));
        data.passes.push_back(std::move(ind));
    }

    // Pass 3: indirect RasterDraw consuming buffer 2 [64, 80) for draw arguments.
    {
        FrameRasterPass rp;
        rp.color = {1u, 0u};
        rp.load  = LoadOp::CLEAR;
        RasterDraw draw;
        draw.shader   = indirectRaster;
        draw.indirect = RasterIndirectDraw{{{1u, 2u}, 64u, 16u}, 1u, 0u};
        rp.draws.push_back(std::move(draw));
        data.passes.push_back(std::move(rp));
    }

    data.exports.push_back({{1u, 1u}, 0u, 64u});
    data.imageExports.push_back({1u, 0u});

    const auto analyzed = AnalyzeFrameGraph(FrozenFrameGraph(1u, data));
    ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed));
    const auto &res = std::get<FrameGraphAnalysis>(analyzed);
    // All 4 passes survive dead-pass culling: Pass 0 cannot be culled behind indirect Pass 2, and Pass 1 produces args.
    EXPECT_EQ(res.livePasses, (std::vector<uint32_t>{0u, 1u, 2u, 3u}));

    // Writable STORAGE hazard on the same buffer being used as INDIRECT in the same compute pass must be rejected.
    {
        auto hazardRefl                = *indCsRefl;
        hazardRefl.resources[0].access = ShaderResourceAccess::READ_WRITE;
        hazardRefl.declarations        = hazardRefl.resources;
        const auto hazardShader        = MakeShaderHandle(4u);

        auto hazardData = data;
        hazardData.shaders.push_back({hazardShader, std::make_shared<const ShaderReflection>(hazardRefl)});
        auto &pass   = std::get<FrameComputePass>(hazardData.passes[2]);
        pass.shader  = hazardShader;
        ComputeBindingDraft draft;
        draft.buffers.push_back({0u, 0u, {{1u, 2u}, 0u, 32u}, 0u, FrameAccessMode::READ_WRITE, FrameBufferBindingKind::STORAGE,
                                 ShaderResourceAccess::READ_WRITE, ShaderBufferKind::RAW, 0u});
        draft.buffers.push_back({0u, 1u, {{1u, 2u}, 32u, 16u}, 0u, FrameAccessMode::READ, FrameBufferBindingKind::UNIFORM});
        draft.buffers.push_back({0u, 2u, {{1u, 1u}, 0u, 64u}, 0u, FrameAccessMode::WRITE, FrameBufferBindingKind::STORAGE,
                                 ShaderResourceAccess::READ_WRITE, ShaderBufferKind::RAW, 0u});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(pass, std::move(draft))));

        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(hazardData)))));
    }

    // Missing BufferUsageFlagBit::INDIRECT on argument buffer must be rejected.
    {
        auto noIndirectUsage                = data;
        noIndirectUsage.buffers[2].usage    = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::UNIFORM;
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(noIndirectUsage)))));
    }

    // Direct draw command combined with indirect draw on the same RasterDraw is mutually exclusive and must be rejected.
    {
        auto bothDirectAndIndirect                                                  = data;
        std::get<FrameRasterPass>(bothDirectAndIndirect.passes[3]).draws[0].command = {3u, 1u, 0u, 0u};
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(1u, std::move(bothDirectAndIndirect)))));
    }
}

TEST(Stage1HandleFrameGraphCpuTest, IndexedIndirectRasterAndGraphCapacityLimits)
{
    // Indexed indirect RasterDraw validates 20-byte DRAW_INDEXED stride, INDEX buffer usage, and retains producer.
    {
        const auto shaderH = MakeShaderHandle(11u);
        FrameGraphData data;
        data.shaders.push_back({shaderH, MakeEmptyRasterReflection()});
        data.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(0u), BufferUsageFlagBit::INDEX, 64u, true));
        data.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(1u), BufferUsageFlagBit::INDIRECT, 64u, true));
        data.images.push_back(MakeTransientColorImage());

        FrameRasterPass rp;
        rp.color = {5u, 0u};
        rp.load  = LoadOp::CLEAR;
        RasterDraw draw;
        draw.shader   = shaderH;
        draw.indexed  = RasterIndexedDraw{{{5u, 0u}, 0u, 64u}, IndexType::U32, CmdDrawIndexed{}};
        draw.indirect = RasterIndirectDraw{{{5u, 1u}, 0u, 20u}, 1u, 0u};
        rp.draws.push_back(std::move(draw));
        data.passes.push_back(std::move(rp));
        data.imageExports.push_back({5u, 0u});

        const auto ok = AnalyzeFrameGraph(FrozenFrameGraph(5u, data));
        ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(ok));
        const auto &uses = std::get<FrameGraphAnalysis>(ok).passResourceUses[0].buffers;
        ASSERT_EQ(uses.size(), 2u);
        const bool hasIndex    = std::any_of(uses.begin(), uses.end(), [](const FrameBufferUse &u) { return u.kind == FrameBufferUseKind::INDEX; });
        const bool hasIndirect = std::any_of(uses.begin(), uses.end(), [](const FrameBufferUse &u) { return u.kind == FrameBufferUseKind::INDIRECT; });
        EXPECT_TRUE(hasIndex);
        EXPECT_TRUE(hasIndirect);

        // 16-byte range is too small for DRAW_INDEXED (requires >= 20 bytes).
        auto tooSmall                                                                   = data;
        std::get<FrameRasterPass>(tooSmall.passes[0]).draws[0].indirect->arguments.size = 16u;
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(5u, std::move(tooSmall)))));

        // Index buffer missing BufferUsageFlagBit::INDEX must be rejected.
        auto wrongIndexUsage             = data;
        wrongIndexUsage.buffers[0].usage = BufferUsageFlagBit::VERTEX;
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(5u, std::move(wrongIndexUsage)))));
    }

    // Exceeding centralized MAX_GRAPH_BUFFERS or MAX_GRAPH_IMAGES limits must fail cleanly.
    {
        FrameGraphData tooManyBufs;
        tooManyBufs.buffers.reserve(MAX_GRAPH_BUFFERS + 1u);
        for (uint32_t i = 0; i <= MAX_GRAPH_BUFFERS; ++i) {
            tooManyBufs.buffers.push_back(MakeImportedBuffer(MakeBufferHandle(i), BufferUsageFlagBit::TRANSFER_SRC, 16u, true));
        }
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(6u, std::move(tooManyBufs)))));

        FrameGraphData tooManyImgs;
        tooManyImgs.images.reserve(MAX_GRAPH_IMAGES + 1u);
        for (uint32_t i = 0; i <= MAX_GRAPH_IMAGES; ++i) {
            tooManyImgs.images.push_back(MakeTransientColorImage());
        }
        EXPECT_TRUE(std::holds_alternative<FrameError>(AnalyzeFrameGraph(FrozenFrameGraph(7u, std::move(tooManyImgs)))));
    }
}
