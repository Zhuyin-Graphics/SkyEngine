#include <editor/render/UiRenderFeature.h>
#include <editor/render/UiSnapshotProducer.h>

#include "ShaderArtifactTestHelper.h"
#include <aurora/renderer/RendererTypes.h>
#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

using namespace sky;
using namespace sky::aurora;
using namespace sky::editor;

namespace {
    class UiBuildCapture final : public FrameGraphBuildContext {
    public:
        explicit UiBuildCapture(API backend) : backendApi(backend)
        {
            inputs.slot               = {0, 1, 1};
            target.output.viewport    = {0, 1};
            target.output.extent      = {256, 128};
            target.color              = {1, 0};
            target.logicalToClip.v[5] = -1;
        }
        const FrameBuildInputs &GetInputs() const override
        {
            return inputs;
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
            return GraphImageHandle{1, 1};
        }
        std::variant<FrameError, ShaderHandle> CreateShader(const RenderTechniqueData &code) override
        {
            // This CPU capture varies coordinate conventions without creating a native shader.
            EXPECT_EQ(code.backend, API::METAL);
            shaderReflection = std::make_shared<ShaderReflection>(code.reflection);
            return ShaderHandle{1, 1, 1};
        }
        std::shared_ptr<const ShaderReflection> GetShaderReflection(ShaderHandle) const noexcept override
        {
            return shaderReflection;
        }
        std::variant<FrameError, SamplerHandle> CreateSampler(const Sampler::Descriptor &) override
        {
            return SamplerHandle{1, 1, 1};
        }
        std::optional<BackendSamplerDesc> GetSamplerDesc(SamplerHandle) const noexcept override
        {
            return BackendSamplerDesc{};
        }
        std::variant<FrameError, RasterBufferRange> Upload(std::span<const std::byte> bytes, BufferUsageFlags usage, uint64_t = 0) override
        {
            if (usage.TestBit(BufferUsageFlagBit::VERTEX)) {
                vertices.resize(bytes.size() / sizeof(RenderUiVertex));
                std::memcpy(vertices.data(), bytes.data(), bytes.size());
            }
            return RasterBufferRange{{1, nextBuffer++}, 0, bytes.size()};
        }
        std::variant<FrameError, RasterUniformBinding> WriteUniform(uint32_t, uint32_t, std::span<const std::byte>, ShaderResourceType) override
        {
            ADD_FAILURE() << "UI pass has no uniform buffers";
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        std::variant<FrameError, GraphBufferHandle> CreateBuffer(const Buffer::Descriptor &) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        FrameOperationResult Copy(BufferCopyPass) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        FrameOperationResult Copy(BufferImageCopyPass) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        FrameOperationResult Custom(FrameCustomPass) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        FrameOperationResult ClearImage(ClearImagePass) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        FrameOperationResult Export(GraphBufferExport) override
        {
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        FrameOperationResult Export(GraphImageHandle image) override
        {
            if (image != target.color)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            target.exportRequested = true;
            return FrameOperationComplete{};
        }
        std::variant<FrameError, GraphImageHandle> CreateImage(const Image::Descriptor &) override
        {
            ADD_FAILURE() << "UI pass uses imported images";
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        FrameOperationResult Raster(FrameRasterPass pass) override
        {
            rasters.push_back(std::move(pass));
            return FrameOperationComplete{};
        }
        FrameOperationResult Compute(FrameComputePass) override
        {
            ADD_FAILURE() << "UI pass has no compute work";
            return FrameError{FrameErrorCode::UNSUPPORTED};
        }
        API                                     backendApi = API::VULKAN;
        std::shared_ptr<const ShaderReflection> shaderReflection;
        FrameBuildInputs                        inputs;
        FrameRenderTarget            target;
        std::vector<RenderUiVertex>  vertices;
        std::vector<FrameRasterPass> rasters;
        uint32_t                     nextBuffer = 0;
    };
} // namespace

TEST(UiSnapshotProducerTest, B14InvalidAtlasUpdateReportsErrorWithoutReplacingOwnedPixels)
{
    UiSnapshotProducer producer(1);
    const auto         texture = producer.RegisterTexture({1, 1, {255, 0, 0, 255}});
    ASSERT_GE(texture, 2u);
    producer.UpdateTexture(texture, {2, 2, {0, 0, 255, 255}});
    EXPECT_EQ(producer.CpuBytes(), 8u);
    const auto result = producer.Snapshot(Name("ui"), {0, 1}, {32, 32}, {}, {});
    ASSERT_TRUE(std::holds_alternative<aurora::RendererError>(result));
    EXPECT_EQ(std::get<aurora::RendererError>(result).code, aurora::RendererErrorCode::INVALID_ARGUMENT);
}

TEST(UiRenderFeature, MetalDx12AndVulkanKeepTopAndBottomClipsInTheSamePhysicalRows)
{
    RenderUiSnapshot snapshot;
    snapshot.output   = {0, 1};
    snapshot.vertices = {{0, 0}, {1, 0}, {0, 1}};
    snapshot.indices  = {0, 1, 2};
    const RenderResourceKey white{Uuid::Create(), 1, 0, 1};
    for (const auto clip : {std::array{.125f, .125f, .75f, .375f}, std::array{.125f, .625f, .75f, .875f}})
        snapshot.draws.push_back({.firstIndex = 0, .indexCount = 3, .clip = clip, .image = white});
    const auto encoded = EncodeRenderUiSnapshot(Name("ui.clip"), snapshot);
    ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(encoded));
    const auto &encodedPayload = std::get<FrameExtensionPayload>(encoded);
    EXPECT_TRUE(encodedPayload.bytes.empty());
    const auto *typedSnapshot = CastExtensionSnapshot<RenderUiSnapshot>(encodedPayload.snapshot);
    ASSERT_NE(typedSnapshot, nullptr);
    const auto originalVertices = typedSnapshot->vertices;
    const auto originalDraws    = typedSnapshot->draws;
    constexpr std::string_view     source = R"MSL(
        #include <metal_stdlib>
        using namespace metal;
        struct UiInput { float2 position [[attribute(0)]]; float2 uv [[attribute(1)]]; float4 color [[attribute(2)]]; };
        struct UiVarying { float4 position [[position]]; float2 uv; float4 color; };
        vertex UiVarying VSMain(UiInput input [[stage_in]]) {
            return {float4(input.position, 0, 1), input.uv, input.color};
        }
        fragment float4 FSMain(UiVarying input [[stage_in]], texture2d<float> image [[texture(0)]], sampler imageSampler [[sampler(1)]]) {
            return image.sample(imageSampler, input.uv) * input.color;
        }
    )MSL";
    const std::span<const uint8_t> bytes{reinterpret_cast<const uint8_t *>(source.data()), source.size()};
    ShaderResource                 image{"image", ShaderResourceType::SAMPLED_IMAGE, 3, 0, 1};
    image.texture          = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, 4, false, false};
    image.stages           = ShaderStageFlagBit::FS;
    image.declarationOwner = "editor-test/Ui.metal";
    ShaderResource sampler{"imageSampler", ShaderResourceType::SAMPLER, 3, 1, 1};
    sampler.sampler          = ShaderSamplerType::REGULAR;
    sampler.stages           = ShaderStageFlagBit::FS;
    sampler.declarationOwner = image.declarationOwner;
    ShaderReflection vertexReflection, fragmentReflection;
    vertexReflection.declarations = fragmentReflection.declarations = {image, sampler};
    fragmentReflection.resources                                    = {image, sampler};
    fragmentReflection.nativeBindings                               = {{3, 0, ShaderStageFlagBit::FS, 0}, {3, 1, ShaderStageFlagBit::FS, 1}};
    fragmentReflection.nativeBindings[0].category                   = ShaderNativeCategory::METAL_TEXTURE;
    fragmentReflection.nativeBindings[1].category                   = ShaderNativeCategory::METAL_SAMPLER;
    RenderTechniqueData program;
    program.backend = API::METAL;
    program.vertex =
        test::MakeTestShaderArtifact(ShaderTarget::MSL, ShaderStageFlagBit::VS, bytes, "VSMain", std::move(vertexReflection), image.declarationOwner);
    program.fragment = test::MakeTestShaderArtifact(ShaderTarget::MSL, ShaderStageFlagBit::FS, bytes, "FSMain", std::move(fragmentReflection),
                                                    image.declarationOwner);
    ASSERT_TRUE(program.vertex);
    ASSERT_TRUE(program.fragment);
    std::string error;
    ASSERT_TRUE(MergeShaderReflections(program.vertex->reflection, program.reflection, error)) << error;
    ASSERT_TRUE(MergeShaderReflections(program.fragment->reflection, program.reflection, error)) << error;
    for (const auto backend : {API::METAL, API::DX12, API::VULKAN}) {
        SCOPED_TRACE(static_cast<uint32_t>(backend));
        auto created = CreateUiRenderFeature(Name("ui.clip"), program);
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<IFrameGraphFeature>>(created));
        auto           feature = std::get<std::shared_ptr<IFrameGraphFeature>>(created);
        UiBuildCapture context(backend);
        const auto     result = feature->BuildFrame(context, std::get<FrameExtensionPayload>(encoded));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(result));
        EXPECT_TRUE(context.target.exportRequested);
        ASSERT_EQ(context.rasters.size(), 1u);
        ASSERT_EQ(context.rasters.front().draws.size(), 2u);
        for (size_t draw = 0; draw < 2; ++draw) {
            const auto &scissor = context.rasters.front().draws[draw].scissor;
            EXPECT_EQ(scissor.offset.x, 32);
            EXPECT_EQ(scissor.offset.y, draw == 0 ? 16 : 80);
            EXPECT_EQ(scissor.extent.width, 160u);
            EXPECT_EQ(scissor.extent.height, 32u);
        }
        ASSERT_EQ(context.vertices.size(), 3u);
        EXPECT_EQ(context.vertices.front().y, 1.f);
        ASSERT_EQ(typedSnapshot->vertices.size(), originalVertices.size());
        EXPECT_EQ(std::memcmp(typedSnapshot->vertices.data(), originalVertices.data(), originalVertices.size() * sizeof(RenderUiVertex)), 0);
        EXPECT_EQ(typedSnapshot->draws.size(), originalDraws.size());
        UiBuildCapture   emptyContext(backend);
        RenderUiSnapshot emptySnapshot;
        emptySnapshot.output    = emptyContext.target.output.viewport;
        const auto emptyPayload = EncodeRenderUiSnapshot(Name("ui.clip"), emptySnapshot);
        ASSERT_TRUE(std::holds_alternative<FrameExtensionPayload>(emptyPayload));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(feature->BuildFrame(emptyContext, std::get<FrameExtensionPayload>(emptyPayload))));
        ASSERT_EQ(emptyContext.rasters.size(), 1u);
        EXPECT_TRUE(emptyContext.rasters.front().draws.empty());
        EXPECT_EQ(emptyContext.rasters.front().load, LoadOp::CLEAR);
        EXPECT_TRUE(emptyContext.target.exportRequested);
        feature->OnRetired();
    }
}
