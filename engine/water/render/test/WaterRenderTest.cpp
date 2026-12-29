//
// Created on 2026/12/17.
//

#include <water/render/WaterRenderFeature.h>

#include "WaterPayload.h"

#include <aurora/shader/ShaderCompilerSlang.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <chrono>
#include <cmath>
#include <core/file/FileSystem.h>
#include <core/math/MathUtil.h>
#include <core/math/Transform.h>
#include <cstring>
#include <gtest/gtest.h>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <water/WaterSnapshot.h>
#include <water/body/OceanWaterBody.h>
#include <water/body/RiverWaterBody.h>
#include <water/body/WaterfallWaterBody.h>
#include <water/geometry/CustomMeshGeometry.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/geometry/SimpleMeshGeometry.h>
#include <water/wave/GerstnerWaveSimulator.h>
#include <water/wave/WaveParticleSimulator.h>

#if __has_include(<water/WaterSession.h>) || __has_include(<framework/world/World.h>)
    #error Water rendering must not inherit simulation host or World headers.
#endif

using namespace sky;
using namespace sky::water;

namespace {
    struct FakeWaterBuffer {
        aurora::Buffer::Descriptor desc;
        std::vector<uint8_t>       data;
    };

    class TwoPassBuildContext final : public aurora::FrameGraphBuildContext {
        class PrepareAdapter final : public aurora::FrameFeaturePrepareContext {
        public:
            explicit PrepareAdapter(TwoPassBuildContext &o) : owner(o) {}
            aurora::RendererInfo            GetRendererInfo() const override { return owner.info; }
            const aurora::FrameBuildInputs &GetInputs() const override { return owner.inputs; }
            std::variant<aurora::FrameError, aurora::ShaderHandle> CreateShader(const aurora::RenderTechniqueData &data) override
            {
                return owner.CreateShader(data);
            }
            aurora::FrameOperationResult DestroyShader(aurora::ShaderHandle h) override
            {
                return owner.DestroyShader(h);
            }
            std::shared_ptr<const aurora::ShaderReflection> GetShaderReflection(aurora::ShaderHandle h) const noexcept override
            {
                return owner.GetShaderReflection(h);
            }
            std::shared_ptr<const aurora::ShaderParameterTable> GetShaderParameterTable(aurora::ShaderHandle h) const noexcept override
            {
                return owner.GetShaderParameterTable(h);
            }
            std::variant<aurora::FrameError, aurora::BufferHandle> CreatePersistentBuffer(const aurora::Buffer::Descriptor &desc) override
            {
                return owner.CreatePreparePersistentBuffer(desc);
            }
            aurora::FrameOperationResult DestroyPersistentBuffer(aurora::BufferHandle h) override
            {
                owner.persistentBuffers.erase(h.index);
                return aurora::FrameOperationComplete{};
            }
            aurora::FrameOperationResult WritePersistentBuffer(aurora::BufferHandle h, uint64_t offset, std::span<const std::byte> data) override
            {
                const auto it = owner.persistentBuffers.find(h.index);
                if (it == owner.persistentBuffers.end() || it->second.desc.memory == aurora::MemoryType::GPU_ONLY)
                    return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, "Invalid staging buffer"};
                if (offset + data.size() > it->second.data.size())
                    return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, "Staging write out of bounds"};
                if (!data.empty())
                    std::memcpy(it->second.data.data() + offset, data.data(), data.size());
                return aurora::FrameOperationComplete{};
            }

        private:
            TwoPassBuildContext &owner;
        };

    public:
        TwoPassBuildContext()
        {
            prepared                  = std::make_shared<aurora::PreparedFrame>();
            prepared->extensions.push_back(aurora::FrameExtensionPayload{.conservativeRasterVisibility = true});
            inputs.prepared           = prepared;
            target.output             = {{0, 1}, 1, {64, 64}, aurora::PixelFormat::RGBA16_SFLOAT};
            target.color              = {1, 0};
            view.view.output          = {0, 1};
            view.view.depthMode       = aurora::RenderDepthMode::REVERSE;
            view.view.view            = aurora::RenderIdentityMatrix();
            view.view.projection      = aurora::RenderIdentityMatrix();
        }

        operator aurora::FrameFeaturePrepareContext &() noexcept
        {
            return prepareAdapter;
        }

        aurora::BackendCapabilities GetBackendCapabilities() const noexcept override
        {
            return caps;
        }

        std::optional<aurora::Image::Descriptor> GetImageDescriptor(aurora::GraphImageHandle image) const noexcept override
        {
            if (image == target.color && sceneColorDesc)
                return sceneColorDesc;
            if (const auto it = imageDescs.find(image.index); it != imageDescs.end())
                return it->second;
            return {};
        }

        bool IsTransientImage(aurora::GraphImageHandle image) const noexcept override
        {
            return transientImages.contains(image.index);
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

        std::optional<aurora::GraphImageHandle> ResolveImage(const aurora::RenderResourceKey &key) const override
        {
            for (const auto &entry : resolvedImages) {
                if (entry.first == key)
                    return entry.second;
            }
            return {};
        }

        std::variant<aurora::FrameError, aurora::ShaderHandle> CreateShader(const aurora::RenderTechniqueData &data) override
        {
            auto        table = std::make_shared<aurora::ShaderParameterTable>();
            std::string error;
            if (!aurora::BuildShaderParameterTable(data.reflection, 1, {}, *table, error))
                return aurora::FrameError{aurora::FrameErrorCode::COMPILE_FAILED, std::move(error)};
            const aurora::ShaderHandle handle{nextHandle++, 1u};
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
            return it != shaderReflections.end() ? it->second : nullptr;
        }

        std::shared_ptr<const aurora::ShaderParameterTable> GetShaderParameterTable(aurora::ShaderHandle handle) const noexcept override
        {
            const auto it = shaderTables.find(handle.index);
            return it != shaderTables.end() ? it->second : nullptr;
        }

        std::variant<aurora::FrameError, aurora::SamplerHandle> CreateSampler(const aurora::Sampler::Descriptor &) override
        {
            ++samplerCreations;
            return aurora::SamplerHandle{nextHandle++, 1u};
        }

        std::variant<aurora::FrameError, aurora::RasterBufferRange>
        Upload(std::span<const std::byte> bytes, aurora::BufferUsageFlags usage, uint64_t = 0) override
        {
            uploads.push_back({usage, bytes.size()});
            return aurora::RasterBufferRange{{1, nextHandle++}, 0, bytes.size()};
        }

        std::variant<aurora::FrameError, aurora::RasterUniformBinding>
        WriteUniform(uint32_t set, uint32_t binding, std::span<const std::byte> bytes, aurora::ShaderResourceType) override
        {
            return aurora::RasterUniformBinding{set, binding, {{1, nextHandle++}, 0, bytes.size()}, 0};
        }

        std::variant<aurora::FrameError, aurora::GraphBufferHandle> CreateBuffer(const aurora::Buffer::Descriptor &desc) override
        {
            if (!supportComputeMeshlets)
                return aurora::FrameError{aurora::FrameErrorCode::UNSUPPORTED};
            createdBuffers.push_back(desc);
            return aurora::GraphBufferHandle{1, nextHandle++};
        }

        std::variant<aurora::FrameError, aurora::GraphImageHandle> CreateImage(const aurora::Image::Descriptor &desc) override
        {
            createdImages.push_back(desc);
            const aurora::GraphImageHandle handle{1, nextHandle++};
            imageDescs[handle.index] = desc;
            transientImages.insert(handle.index);
            return handle;
        }

        std::variant<aurora::FrameError, aurora::BufferHandle> CreatePreparePersistentBuffer(const aurora::Buffer::Descriptor &desc)
        {
            if (!supportPersistentBuffers)
                return aurora::FrameError{aurora::FrameErrorCode::UNSUPPORTED};
            const aurora::BufferHandle handle{nextHandle++, 1u};
            persistentBuffers[handle.index] = FakeWaterBuffer{desc, std::vector<uint8_t>(static_cast<size_t>(desc.size))};
            return handle;
        }

        std::variant<aurora::FrameError, aurora::GraphBufferHandle>
        ImportBuffer(aurora::BufferHandle, aurora::CopyBufferState, aurora::CopyBufferState, bool) override
        {
            if (!supportPersistentBuffers)
                return aurora::FrameError{aurora::FrameErrorCode::UNSUPPORTED};
            ++bufferImports;
            return aurora::GraphBufferHandle{1, nextHandle++};
        }

        aurora::FrameOperationResult Copy(aurora::BufferCopyPass) override
        {
            ++bufferCopies;
            return aurora::FrameOperationComplete{};
        }
        aurora::FrameOperationResult Copy(aurora::BufferImageCopyPass) override { return aurora::FrameOperationComplete{}; }
        aurora::FrameOperationResult Raster(aurora::FrameRasterPass pass) override
        {
            rasterPasses.push_back(std::move(pass));
            return aurora::FrameOperationComplete{};
        }
        aurora::FrameOperationResult Compute(aurora::FrameComputePass pass) override
        {
            computePasses.push_back(std::move(pass));
            return aurora::FrameOperationComplete{};
        }
        aurora::FrameOperationResult ClearImage(aurora::ClearImagePass pass) override
        {
            clearPasses.push_back(std::move(pass));
            return aurora::FrameOperationComplete{};
        }
        aurora::FrameOperationResult Export(aurora::GraphBufferExport) override { return aurora::FrameOperationComplete{}; }
        aurora::FrameOperationResult Export(aurora::GraphImageHandle) override { return aurora::FrameOperationComplete{}; }

        PrepareAdapter                                           prepareAdapter{*this};
        aurora::RendererInfo                                     info{aurora::API::VULKAN, 2, 1, 1};
        aurora::BackendCapabilities                              caps;
        std::shared_ptr<aurora::PreparedFrame>                   prepared;
        aurora::FrameBuildInputs                                 inputs;
        aurora::FrameRenderTarget                                target;
        std::optional<aurora::Image::Descriptor>                 sceneColorDesc;
        aurora::PreparedViewData                                 view;
        uint32_t                                                                 nextHandle               = 10;
        uint32_t                                                                 samplerCreations         = 0;
        uint32_t                                                                 bufferImports            = 0;
        uint32_t                                                                 bufferCopies             = 0;
        bool                                                                     supportPersistentBuffers = false;
        bool                                                                     supportComputeMeshlets   = false;
        std::unordered_map<uint32_t, std::shared_ptr<aurora::ShaderReflection>>     shaderReflections;
        std::unordered_map<uint32_t, std::shared_ptr<aurora::ShaderParameterTable>> shaderTables;
        std::unordered_map<uint32_t, FakeWaterBuffer>                               persistentBuffers;
        std::unordered_map<uint32_t, aurora::Image::Descriptor>                  imageDescs;
        std::unordered_set<uint32_t>                                             transientImages;
        std::vector<std::pair<aurora::RenderResourceKey, aurora::GraphImageHandle>> resolvedImages;
        std::vector<aurora::Image::Descriptor>                   createdImages;
        std::vector<aurora::Buffer::Descriptor>                  createdBuffers;
        std::vector<std::pair<aurora::BufferUsageFlags, size_t>> uploads;
        std::vector<aurora::FrameRasterPass>                     rasterPasses;
        std::vector<aurora::FrameComputePass>                    computePasses;
        std::vector<aurora::ClearImagePass>                      clearPasses;
    };

    struct WireHeaderView {
        uint32_t             version           = WaterPayload::VERSION;
        uint32_t             enabled           = 1;
        uint32_t             drawCount         = 0;
        uint32_t             hasSource         = 0;
        uint32_t             synchronizedClock = 0;
        WaterShadingSettings compositeShading;
        Vector3              wind{};
        double               wavePhaseSeconds = 0.0;
        WaterStamp           source;
    };

    struct WireDrawRecordView {
        WaterRenderBodyDraw draw;
        uint32_t            flowResourceIndex = std::numeric_limits<uint32_t>::max();
        uint32_t            vertexCount       = 0;
        uint32_t            indexCount        = 0;
        uint64_t            customMeshKey     = 0;
    };

    WaterRenderFrame MakeMultiBodyFrame(WaterDebugView debugView = WaterDebugView::WATER_DEPTH)
    {
        OceanBodyParams oceanParams;
        oceanParams.seaLevel = 1.5f;
        WaterShadingSettings oceanShading;
        oceanShading.debugView = debugView;
        OceanWaterBody ocean(Uuid::Create(), oceanParams, std::make_unique<GerstnerWaveSimulator>(),
                             std::make_unique<InfiniteOceanGeometry>(InfiniteOceanMeshSettings{512.f, 2u, 8u, 2.0f, true}),
                             oceanShading);

        RiverBodyParams riverParams;
        riverParams.surfaceElevation = 4.f;
        riverParams.flowVelocity     = {3.f, 0.f};
        RiverWaterBody river(Uuid::Create(), riverParams, std::make_unique<WaveParticleSimulator>(),
                             std::make_unique<SimpleMeshGeometry>(SimpleMeshSettings{4u, 4u, false}));

        WaterSnapshot snapshot;
        snapshot.wavePhaseSeconds = 3.25;
        snapshot.bodies           = {ocean.CaptureSurface(), river.CaptureSurface()};

        WaterRenderFrame frame;
        frame.compositeShading.debugView = debugView;
        EXPECT_FALSE(snapshot.BuildRenderFrame(nullptr, frame).has_value());
        frame.compositeShading.debugView = debugView;
        return frame;
    }

    WaterMeshPatch MakeTrianglePatch()
    {
        WaterMeshPatch patch;
        patch.vertices = {
            {{0.f, 0.f, 0.f, 0.f}, {0.f, 1.f, 0.f, 0.f}},
            {{4.f, 0.f, 0.f, 1.f}, {0.f, 1.f, 0.f, 0.f}},
            {{0.f, 0.f, 4.f, 0.f}, {0.f, 1.f, 0.f, 1.f}},
        };
        patch.indices = {0u, 1u, 2u};
        return patch;
    }
} // namespace

TEST(WaterRender, FeatureContractAndMultiBodyPayloadRoundTrip)
{
    const auto frame   = MakeMultiBodyFrame();
    const auto encoded = EncodeWaterFrame(frame, {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto &payload = std::get<aurora::FrameExtensionPayload>(encoded);

    WaterRenderFeature feature;
    EXPECT_EQ(feature.GetName(), Name("water.surface"));
    EXPECT_EQ(feature.GetOrder(), 75u);
    EXPECT_TRUE(feature.RequiresDepth());
    EXPECT_TRUE(feature.RequiresSampledDepth());
    EXPECT_TRUE(feature.SupportsReverseDepth());
    EXPECT_EQ(feature.GetTemporalResponse(), aurora::SceneTemporalResponse::REACTIVE);
    EXPECT_FALSE(feature.Validate(payload).has_value());

    const auto decoded = DecodeWaterRenderFrame(payload);
    ASSERT_TRUE(std::holds_alternative<WaterRenderFrame>(decoded));
    const auto &out = std::get<WaterRenderFrame>(decoded);
    EXPECT_EQ(out.drawCount, 2u);
    EXPECT_EQ(out.draws[0].bodyType, WaterBodyType::RIVER);
    EXPECT_EQ(out.draws[1].bodyType, WaterBodyType::OCEAN);
    EXPECT_DOUBLE_EQ(out.wavePhaseSeconds, 3.25);
}

TEST(WaterRender, MalformedPayloadRejectsCorruptEnumBoolAndSize)
{
    const auto frame   = MakeMultiBodyFrame();
    const auto encoded = EncodeWaterFrame(frame, {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto valid = std::get<aurora::FrameExtensionPayload>(encoded);
    ASSERT_EQ(valid.bytes.size(), sizeof(WireHeaderView) + frame.drawCount * sizeof(WireDrawRecordView));

    WaterRenderFeature feature;

    auto badVersion = valid;
    const uint32_t v2 = 2u;
    std::memcpy(badVersion.bytes.data(), &v2, sizeof(v2));
    EXPECT_TRUE(feature.Validate(badVersion).has_value());

    auto           badEnum = valid;
    const uint32_t endType = static_cast<uint32_t>(WaterBodyType::END);
    std::memcpy(badEnum.bytes.data() + sizeof(WireHeaderView) + offsetof(WireDrawRecordView, draw) + offsetof(WaterRenderBodyDraw, bodyType),
                &endType, sizeof(endType));
    EXPECT_TRUE(feature.Validate(badEnum).has_value());

    auto       badBool    = valid;
    const auto flagOffset = offsetof(WireHeaderView, compositeShading) + offsetof(WaterShadingSettings, refraction) +
                            offsetof(WaterRefractionSettings, enabled);
    std::memset(badBool.bytes.data() + flagOffset, 2, sizeof(bool));
    EXPECT_TRUE(feature.Validate(badBool).has_value());

    auto badMatrix = valid;
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    std::memcpy(badMatrix.bytes.data() + sizeof(WireHeaderView) + offsetof(WireDrawRecordView, draw) +
                    offsetof(WaterRenderBodyDraw, modelMatrix),
                &nanVal, sizeof(nanVal));
    EXPECT_TRUE(feature.Validate(badMatrix).has_value());

    auto truncated = valid;
    truncated.bytes.pop_back();
    EXPECT_TRUE(feature.Validate(truncated).has_value());

    auto trailing = valid;
    trailing.bytes.push_back(0u);
    EXPECT_TRUE(feature.Validate(trailing).has_value());
}

TEST(WaterRender, PayloadV3ExtrasCustomMeshAndFlowResourceRoundTripAndValidation)
{
    WaterRenderFrame singleFrame;
    singleFrame.drawCount = 1u;
    singleFrame.draws[0].bodyType        = WaterBodyType::RIVER;
    singleFrame.draws[0].customMeshAsset = Uuid::Create();
    singleFrame.draws[0].flowMapAsset    = Uuid::Create();
    singleFrame.draws[0].flowMapStrength = 0.85f;
    singleFrame.draws[0].flowUvScale     = 2.25f;
    Transform trs;
    trs.translation                  = {10.f, 2.f, -5.f};
    singleFrame.draws[0].modelMatrix = trs.ToMatrix();

    WaterMeshPatch customPatch = MakeTrianglePatch();
    std::array<WaterEncodedDrawExtras, 1> extras = {{{0u, &customPatch}}};
    const auto encoded = EncodeWaterFrame(singleFrame, {0, 1}, extras);
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    auto payload = std::get<aurora::FrameExtensionPayload>(encoded);

    // Out-of-range flowResourceIndex is rejected while payload.resources is empty.
    EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterPayload(payload)));

    payload.resources.push_back(aurora::RenderResourceKey{Uuid::Create(), 1u, 1u});
    const auto decoded = DecodeWaterPayload(payload);
    ASSERT_TRUE(std::holds_alternative<WaterPayload>(decoded));
    const auto &wire = std::get<WaterPayload>(decoded);
    EXPECT_EQ(wire.flowResourceIndices[0], 0u);
    EXPECT_EQ(wire.customMeshes[0].vertices.size(), 3u);
    EXPECT_EQ(wire.customMeshes[0].indices.size(), 3u);
    EXPECT_FLOAT_EQ(wire.draws[0].flowMapStrength, 0.85f);
    EXPECT_FLOAT_EQ(wire.draws[0].flowUvScale, 2.25f);
    EXPECT_FLOAT_EQ(wire.draws[0].modelMatrix.v[12], 10.f);

    // Corrupt custom mesh index out of bounds at tail.
    auto badIdx = payload;
    const uint32_t oob = 99u;
    std::memcpy(badIdx.bytes.data() + badIdx.bytes.size() - sizeof(uint32_t), &oob, sizeof(oob));
    EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterPayload(badIdx)));

    // Corrupt indexCount % 3 != 0 and vertexCount overflow.
    const size_t idxCountOff =
        sizeof(WireHeaderView) + offsetof(WireDrawRecordView, indexCount);
    const size_t vertCountOff =
        sizeof(WireHeaderView) + offsetof(WireDrawRecordView, vertexCount);
    auto badTri = payload;
    const uint32_t twoIndices = 2u;
    std::memcpy(badTri.bytes.data() + idxCountOff, &twoIndices, sizeof(twoIndices));
    EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterPayload(badTri)));

    auto overflowCounts = payload;
    const uint32_t hugeCount = std::numeric_limits<uint32_t>::max();
    std::memcpy(overflowCounts.bytes.data() + vertCountOff, &hugeCount, sizeof(hugeCount));
    EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(DecodeWaterPayload(overflowCounts)));

    // EncodeWaterFrame rejects mismatched extras count and invalid mesh topology.
    std::array<WaterEncodedDrawExtras, 2> wrongExtras{};
    EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(EncodeWaterFrame(singleFrame, {0, 1}, wrongExtras)));

    WaterMeshPatch badMesh = customPatch;
    badMesh.indices.pop_back(); // % 3 != 0
    extras[0].customMesh = &badMesh;
    EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(EncodeWaterFrame(singleFrame, {0, 1}, extras)));

    badMesh.indices = {0u, 1u, 55u}; // out of bounds
    EXPECT_TRUE(std::holds_alternative<aurora::RendererError>(EncodeWaterFrame(singleFrame, {0, 1}, extras)));
}

TEST(WaterRender, TwoPassDepthAndSurfaceBuildCompilesShadersAndEmitsBothPasses)
{
    aurora::ShaderCompilerSlang compiler;
    aurora::IShaderCompiler    *previous = aurora::ShaderCompilerFactory::Get().GetCompiler();
    aurora::ShaderCompilerFactory::Get().Register(&compiler);

    NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
    auto             loaded = aurora::LoadShaderResources(bundle, aurora::API::VULKAN, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);

    WaterRenderFeature  feature(std::get<aurora::ShaderResources>(std::move(loaded)));
    TwoPassBuildContext ctx;
    const auto          prepareRes = feature.Prepare(ctx);
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(prepareRes))
        << std::get<aurora::FrameError>(prepareRes).message;

    const auto frame   = MakeMultiBodyFrame();
    const auto encoded = EncodeWaterFrame(frame, {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));

    aurora::SceneRenderStageContext stage{ctx.view};
    stage.color            = {1, 0};
    stage.depth            = {1, 1};
    stage.extent           = {64, 64};
    stage.temporalResponse = {1, 2};

    const auto buildRes = feature.Build(ctx, stage, std::get<aurora::FrameExtensionPayload>(encoded));
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(buildRes))
        << std::get<aurora::FrameError>(buildRes).message;

    ASSERT_EQ(ctx.createdImages.size(), 16u);
    EXPECT_EQ(ctx.createdImages[0].format, aurora::PixelFormat::RGBA16_SFLOAT);  // detail fallback
    EXPECT_EQ(ctx.createdImages[1].format, aurora::PixelFormat::RGBA32_SFLOAT);  // fft H0 atlas
    EXPECT_EQ(ctx.createdImages[2].format, aurora::PixelFormat::RGBA32_SFLOAT);  // fft temp 0
    EXPECT_EQ(ctx.createdImages[3].format, aurora::PixelFormat::RGBA32_SFLOAT);  // fft temp 1
    EXPECT_EQ(ctx.createdImages[4].format, aurora::PixelFormat::RGBA16_SFLOAT);  // fft disp 0
    EXPECT_EQ(ctx.createdImages[4].extent.width, 256u);
    EXPECT_EQ(ctx.createdImages[5].format, aurora::PixelFormat::RGBA16_SFLOAT);  // fft deriv 0
    EXPECT_EQ(ctx.createdImages[5].extent.width, 256u);
    EXPECT_EQ(ctx.createdImages[5].mipLevels, 5u);
    EXPECT_EQ(ctx.createdImages[10].format, aurora::PixelFormat::RGBA16_SFLOAT); // flow fallback
    EXPECT_EQ(ctx.createdImages[10].extent.width, 1u);
    EXPECT_EQ(ctx.createdImages[11].format, aurora::PixelFormat::RGBA16_SFLOAT); // scene fallback
    EXPECT_EQ(ctx.createdImages[12].format, aurora::PixelFormat::D32);
    EXPECT_EQ(ctx.createdImages[13].format, aurora::PixelFormat::RGBA16_SFLOAT); // surfaceData
    EXPECT_EQ(ctx.createdImages[14].format, aurora::PixelFormat::RGBA8_UNORM);   // bodyAux
    EXPECT_EQ(ctx.createdImages[15].format, aurora::PixelFormat::R32_SFLOAT);    // clipDepth
    ASSERT_EQ(ctx.computePasses.size(), 6u);
    EXPECT_EQ(ctx.computePasses[0].profileLabel, "water.fft.init");
    EXPECT_EQ(ctx.computePasses[1].profileLabel, "water.fft.horiz");
    EXPECT_EQ(ctx.computePasses[2].profileLabel, "water.fft.vert");
    for (uint32_t c = 0u; c < 3u; ++c)
        EXPECT_EQ(ctx.computePasses[3u + c].profileLabel, "water.fft.mip");
    ASSERT_EQ(ctx.clearPasses.size(), 3u);
    EXPECT_EQ(ctx.clearPasses[0].profileLabel, "water.detail.fallback");
    EXPECT_EQ(ctx.clearPasses[1].profileLabel, "water.flow.fallback");
    EXPECT_EQ(ctx.clearPasses[2].profileLabel, "water.scene.fallback");
    EXPECT_EQ(ctx.samplerCreations, 3u);

    ASSERT_EQ(ctx.rasterPasses.size(), 3u);
    EXPECT_EQ(ctx.rasterPasses[0].profileLabel, "water.depth");
    EXPECT_EQ(ctx.rasterPasses[0].colors.size(), 3u);
    EXPECT_GE(ctx.rasterPasses[0].draws.size(), 2u);
    EXPECT_TRUE(ctx.rasterPasses[0].depth.has_value());
    EXPECT_EQ(ctx.rasterPasses[0].depth->store, aurora::StoreOp::DONT_CARE);
    EXPECT_EQ(ctx.rasterPasses[0].draws[0].vertices.size(), 2u);
    EXPECT_EQ(ctx.rasterPasses[0].draws[0].vertices[0].rate, aurora::VertexInputRate::PER_VERTEX);
    EXPECT_EQ(ctx.rasterPasses[0].draws[0].vertices[1].rate, aurora::VertexInputRate::PER_INSTANCE);
    ASSERT_TRUE(ctx.rasterPasses[0].draws[0].indexed.has_value());
    EXPECT_EQ(ctx.rasterPasses[0].draws[0].indexed->type, aurora::IndexType::U16);
    EXPECT_EQ(ctx.rasterPasses[1].profileLabel, "water.surface");
    EXPECT_EQ(ctx.rasterPasses[1].draws.size(), 1u);
    EXPECT_EQ(ctx.rasterPasses[2].profileLabel, "water.tsaa.reactive");
    EXPECT_FALSE(ctx.uploads.empty());

    // Samplers are cached across frames until OnRetired().
    ctx.rasterPasses.clear();
    ctx.clearPasses.clear();
    const auto buildRes2 = feature.Build(ctx, stage, std::get<aurora::FrameExtensionPayload>(encoded));
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(buildRes2));
    EXPECT_EQ(ctx.samplerCreations, 3u);

    aurora::ShaderCompilerFactory::Get().Register(previous);
}

TEST(WaterRender, CustomMeshResolvedFlowMapAllDebugViewsAndRetireWorkCleanly)
{
    aurora::ShaderCompilerSlang compiler;
    aurora::IShaderCompiler    *previous = aurora::ShaderCompilerFactory::Get().GetCompiler();
    aurora::ShaderCompilerFactory::Get().Register(&compiler);

    NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
    auto             loaded = aurora::LoadShaderResources(bundle, aurora::API::VULKAN, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);

    WaterRenderFeature  feature(std::get<aurora::ShaderResources>(std::move(loaded)));
    TwoPassBuildContext ctx;
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.Prepare(ctx)));

    const aurora::RenderResourceKey flowKey{Uuid::Create(), 1u, 1u};
    ctx.resolvedImages.emplace_back(flowKey, aurora::GraphImageHandle{2, 99});

    aurora::SceneRenderStageContext stage{ctx.view};
    stage.color            = {1, 0};
    stage.depth            = {1, 1};
    stage.extent           = {64, 64};
    stage.temporalResponse = {1, 2};

    const std::array<WaterDebugView, 13> modes = {{
        WaterDebugView::NONE,
        WaterDebugView::WATER_DEPTH,
        WaterDebugView::SURFACE_NORMAL,
        WaterDebugView::FLOW_VELOCITY,
        WaterDebugView::FOAM_MASK,
        WaterDebugView::QUADTREE_LOD,
        WaterDebugView::WIREFRAME,
        WaterDebugView::OCTREE_SPATIAL,
        WaterDebugView::WAVE_VELOCITY,
        WaterDebugView::WAVE_ENERGY,
        WaterDebugView::WAVE_PARTICLES,
        WaterDebugView::FFT_CASCADES,
        WaterDebugView::ANOMALY_PATCHES,
    }};

    aurora::Image::Descriptor sampledColorDesc;
    sampledColorDesc.format = aurora::PixelFormat::RGBA16_SFLOAT;
    sampledColorDesc.extent = {64, 64, 1};
    sampledColorDesc.usage  = aurora::ImageUsageFlagBit::RENDER_TARGET | aurora::ImageUsageFlagBit::SAMPLED;
    ctx.sceneColorDesc      = sampledColorDesc;

    for (const auto mode : modes) {
        auto           frame = MakeMultiBodyFrame(mode);
        WaterMeshPatch customPatch = MakeTrianglePatch();
        std::array<WaterEncodedDrawExtras, 2> extras = {{
            {0u, &customPatch}, // River with resolved flow map + custom mesh
            {0u, nullptr},      // Ocean with resolved flow map + quadtree LOD
        }};
        auto encoded = EncodeWaterFrame(frame, {0, 1}, extras);
        ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
        auto payload = std::get<aurora::FrameExtensionPayload>(encoded);
        payload.resources.push_back(flowKey);

        ctx.createdImages.clear();
        ctx.clearPasses.clear();
        ctx.rasterPasses.clear();
        ctx.computePasses.clear();
        ctx.uploads.clear();
        const auto buildRes = feature.Build(ctx, stage, payload);
        ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(buildRes))
            << std::get<aurora::FrameError>(buildRes).message;
        ASSERT_EQ(ctx.computePasses.size(), 6u);
        if (mode == WaterDebugView::NONE) {
            EXPECT_EQ(ctx.clearPasses.size(), 1u);
            EXPECT_EQ(ctx.clearPasses[0].profileLabel, "water.detail.fallback");
            EXPECT_EQ(ctx.createdImages.size(), 15u); // detailFallback + 9 FFT + halfResCopy + 4 G-buffer
            EXPECT_EQ(ctx.createdImages[10].format, aurora::PixelFormat::RGBA16_SFLOAT);
            EXPECT_EQ(ctx.createdImages[10].extent.width, 32u);
            EXPECT_EQ(ctx.createdImages[10].extent.height, 32u);
            ASSERT_EQ(ctx.rasterPasses.size(), 4u);  // water.scene.copy, water.depth, water.surface, water.tsaa.reactive
            EXPECT_EQ(ctx.rasterPasses[0].profileLabel, "water.scene.copy");
            EXPECT_EQ(ctx.rasterPasses[1].profileLabel, "water.depth");
            EXPECT_GE(ctx.rasterPasses[1].draws.size(), 2u);
            EXPECT_EQ(ctx.rasterPasses[2].profileLabel, "water.surface");
            EXPECT_TRUE(ctx.rasterPasses[2].draws[0].blend.blendEn);
            EXPECT_EQ(ctx.rasterPasses[2].draws[0].blend.srcColor, aurora::BlendFactor::SRC_ALPHA);
            EXPECT_EQ(ctx.rasterPasses[3].profileLabel, "water.tsaa.reactive");
        } else {
            // Debug views skip the fullscreen scene-color copy pass and bind 1x1 fallback instead.
            ASSERT_EQ(ctx.clearPasses.size(), 2u);
            EXPECT_EQ(ctx.clearPasses[0].profileLabel, "water.detail.fallback");
            EXPECT_EQ(ctx.clearPasses[1].profileLabel, "water.scene.fallback");
            EXPECT_EQ(ctx.createdImages.size(), 15u); // detailFallback + 9 FFT + sceneFallback + 4 G-buffer
            ASSERT_EQ(ctx.rasterPasses.size(), 3u);  // water.depth, water.surface, water.tsaa.reactive
            EXPECT_EQ(ctx.rasterPasses[0].profileLabel, "water.depth");
            EXPECT_GE(ctx.rasterPasses[0].draws.size(), 2u);
            EXPECT_EQ(ctx.rasterPasses[1].profileLabel, "water.surface");
            EXPECT_FALSE(ctx.rasterPasses[1].draws[0].blend.blendEn);
            EXPECT_EQ(ctx.rasterPasses[2].profileLabel, "water.tsaa.reactive");
        }
        // First draw uploaded exact custom triangle vertex + index + 1-instance buffer sizes.
        ASSERT_GE(ctx.uploads.size(), 3u);
        EXPECT_EQ(ctx.uploads[0].second, 3u * sizeof(WaterMeshVertex));
        EXPECT_EQ(ctx.uploads[1].second, 3u * sizeof(uint32_t));
        EXPECT_EQ(ctx.uploads[2].second, sizeof(WaterPatchInstance));
    }

    // OnRetired() clears cached shaders & samplers; Prepare + Build succeeds afterwards.
    feature.OnRetired();
    ctx.sceneColorDesc.reset();
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.Prepare(ctx)));
    const auto fallbackEncoded = EncodeWaterFrame(MakeMultiBodyFrame(WaterDebugView::FLOW_VELOCITY), {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(fallbackEncoded));
    ctx.clearPasses.clear();
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
        feature.Build(ctx, stage, std::get<aurora::FrameExtensionPayload>(fallbackEncoded))));
    EXPECT_EQ(ctx.samplerCreations, 6u);
    EXPECT_EQ(ctx.clearPasses.size(), 3u);

    aurora::ShaderCompilerFactory::Get().Register(previous);
}

TEST(WaterRender, PersistentInstancedHighDetailOceanCachingAndSpeedup)
{
    aurora::ShaderCompilerSlang compiler;
    aurora::IShaderCompiler    *previous = aurora::ShaderCompilerFactory::Get().GetCompiler();
    aurora::ShaderCompilerFactory::Get().Register(&compiler);

    NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
    auto             loaded = aurora::LoadShaderResources(bundle, aurora::API::VULKAN, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);

    OceanWaterBody ocean(
        Uuid::Create(), OceanBodyParams{}, std::make_unique<GerstnerWaveSimulator>(),
        std::make_unique<InfiniteOceanGeometry>(InfiniteOceanMeshSettings{2048.f, 7u, 32u, 2.2f, true}),
        WaterShadingSettings{});
    WaterSnapshot snapshot;
    snapshot.wavePhaseSeconds = 1.5;
    snapshot.bodies           = {ocean.CaptureSurface()};

    WaterRenderFrame frame;
    ASSERT_FALSE(snapshot.BuildRenderFrame(nullptr, frame).has_value());
    const auto encoded = EncodeWaterFrame(frame, {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));

    TwoPassBuildContext ctx;
    ctx.supportPersistentBuffers = true;
    ctx.supportComputeMeshlets   = true;
    // Place perspective camera looking forward across the ocean so quadtree leaves span near->far LODs.
    {
        const Vector3 eye{0.f, 12.f, -30.f};
        const Vector3 target{0.f, 0.f, 40.f};
        Vector3       f = target - eye;
        f.Normalize();
        Vector3 r = Vector3{0.f, 1.f, 0.f}.Cross(f);
        r.Normalize();
        const Vector3 u = f.Cross(r);
        Matrix4       v = aurora::RenderIdentityMatrix();
        v.v[0] = r.x; v.v[1] = u.x; v.v[2]  = f.x;
        v.v[4] = r.y; v.v[5] = u.y; v.v[6]  = f.y;
        v.v[8] = r.z; v.v[9] = u.z; v.v[10] = f.z;
        v.v[12] = -r.Dot(eye); v.v[13] = -u.Dot(eye); v.v[14] = -f.Dot(eye);
        ctx.view.view.view       = v;
        ctx.view.view.projection = MakePerspectiveReverseZFinite(0.95f, 16.f / 9.f, 0.2f, 2000.f);
    }
    ctx.prepared->extensions.push_back(std::get<aurora::FrameExtensionPayload>(encoded));

    WaterRenderFeature feature(std::get<aurora::ShaderResources>(std::move(loaded)));
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.Prepare(ctx)));

    aurora::SceneRenderStageContext stage{ctx.view};
    stage.color            = {1, 0};
    stage.depth            = {1, 1};
    stage.extent           = {1280, 720};
    stage.temporalResponse = {1, 2};

    // Frame 1: one-time Copy upload of persistent U16 16x16 unit grid + Octree seed buffer + Hi-Z + Compute cull + 1 indirect draw.
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
        feature.Build(ctx, stage, std::get<aurora::FrameExtensionPayload>(encoded))));
    EXPECT_EQ(ctx.bufferCopies, 3u); // 1 unit grid (VB + IB) + 1 initial Octree seed upload
    ASSERT_EQ(ctx.computePasses.size(), 10u); // 6 FFT + 2 Hi-Z + 2 Meshlet
    EXPECT_EQ(ctx.computePasses[6].profileLabel, "water.hiz.base");
    EXPECT_EQ(ctx.computePasses[7].profileLabel, "water.hiz.mip");
    EXPECT_EQ(ctx.computePasses[8].profileLabel, "water.meshlet.init");
    EXPECT_EQ(ctx.computePasses[9].profileLabel, "water.meshlet.cull");
    ASSERT_EQ(ctx.createdBuffers.size(), 2u);
    EXPECT_TRUE(ctx.createdBuffers[0].usage.TestBit(aurora::BufferUsageFlagBit::STORAGE));
    EXPECT_TRUE(ctx.createdBuffers[0].usage.TestBit(aurora::BufferUsageFlagBit::VERTEX));
    EXPECT_TRUE(ctx.createdBuffers[1].usage.TestBit(aurora::BufferUsageFlagBit::STORAGE));
    EXPECT_TRUE(ctx.createdBuffers[1].usage.TestBit(aurora::BufferUsageFlagBit::INDIRECT));
    ASSERT_EQ(ctx.rasterPasses.size(), 3u);
    ASSERT_EQ(ctx.rasterPasses[0].draws.size(), 1u);
    {
        const auto &instDraw = ctx.rasterPasses[0].draws[0];
        ASSERT_TRUE(instDraw.indexed.has_value());
        ASSERT_TRUE(instDraw.indirect.has_value());
        EXPECT_EQ(instDraw.indexed->type, aurora::IndexType::U16);
        EXPECT_EQ(instDraw.indexed->command.indexCount, 0u); // required zero for indirect indexed draws
        EXPECT_EQ(instDraw.indirect->drawCount, 1u);
        EXPECT_EQ(instDraw.indirect->arguments.offset, 0u);
    }

    // Frame 2 (unchanged camera): zero uploads, zero buffer copies, cached CPU octree + persistent GPU seed buffer.
    ctx.bufferCopies = 0u;
    ctx.uploads.clear();
    ctx.rasterPasses.clear();
    ctx.computePasses.clear();
    ctx.createdBuffers.clear();
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.Prepare(ctx)));
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
        feature.Build(ctx, stage, std::get<aurora::FrameExtensionPayload>(encoded))));
    EXPECT_EQ(ctx.bufferCopies, 0u);
    EXPECT_TRUE(ctx.uploads.empty());

    // Frame 3 (camera moved): rebuilds Octree and uploads only the compact seed buffer (<= 512 seeds = 16 KB).
    {
        const Vector3 eye{14.f, 12.f, -22.f};
        const Vector3 target{14.f, 0.f, 48.f};
        Vector3       f = target - eye;
        f.Normalize();
        Vector3 r = Vector3{0.f, 1.f, 0.f}.Cross(f);
        r.Normalize();
        const Vector3 u = f.Cross(r);
        Matrix4       v = aurora::RenderIdentityMatrix();
        v.v[0] = r.x; v.v[1] = u.x; v.v[2]  = f.x;
        v.v[4] = r.y; v.v[5] = u.y; v.v[6]  = f.y;
        v.v[8] = r.z; v.v[9] = u.z; v.v[10] = f.z;
        v.v[12] = -r.Dot(eye); v.v[13] = -u.Dot(eye); v.v[14] = -f.Dot(eye);
        ctx.view.view.view = v;
    }
    ctx.bufferCopies = 0u;
    ctx.uploads.clear();
    ctx.rasterPasses.clear();
    ctx.computePasses.clear();
    ctx.createdBuffers.clear();
    const auto t0 = std::chrono::steady_clock::now();
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
        feature.Build(ctx, stage, std::get<aurora::FrameExtensionPayload>(encoded))));
    const double newUs = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
    EXPECT_EQ(ctx.bufferCopies, 1u);
    ASSERT_EQ(ctx.uploads.size(), 1u);
    EXPECT_TRUE(ctx.uploads[0].first.TestBit(aurora::BufferUsageFlagBit::STORAGE));
    const size_t uploadedBytes = ctx.uploads[0].second;
    EXPECT_LE(uploadedBytes, 512u * sizeof(WaterPatchInstance));

    // Compare CPU bytes & time vs legacy full-mesh generation at 2048m / lod=7 / subdiv=32.
    auto sceneToLogical = aurora::RenderIdentityMatrix();
    sceneToLogical.v[5] = -1.f;
    const auto viewProj = ctx.target.logicalToClip * sceneToLogical * ctx.view.view.projection * ctx.view.view.view;
    const auto camInv   = ctx.view.view.view.Inverse();
    const Vector3 camPos{camInv.v[12], camInv.v[13], camInv.v[14]};
    const auto   legacyT0   = std::chrono::steady_clock::now();
    const auto   legacyMesh = BuildWaterMeshFromRenderDesc(frame.draws[0].geometry, camPos, &viewProj);
    const double legacyUs   = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - legacyT0).count();
    const size_t legacyBytes =
        legacyMesh.vertices.size() * sizeof(WaterMeshVertex) + legacyMesh.indices.size() * sizeof(uint32_t);
    const uint64_t legacyTris = static_cast<uint64_t>(legacyMesh.indices.size() / 3u);
    EXPECT_GT(legacyBytes / std::max<size_t>(uploadedBytes, 1u), 100u);
    const uint32_t seedCount = static_cast<uint32_t>(uploadedBytes / sizeof(WaterPatchInstance));
    const uint32_t maxMeshlets = seedCount * 4u;
    std::fprintf(stderr,
                 "[WaterRenderBench] legacy=(%.2f ms, %.2f MB, %llu tris) octree_radial16=(%.3f ms, %.2f KB, %u seeds -> %u max meshlets) "
                 "speedup_bytes=%.0fx speedup_cpu=%.1fx\n",
                 legacyUs / 1000.0, static_cast<double>(legacyBytes) / (1024.0 * 1024.0),
                 static_cast<unsigned long long>(legacyTris), newUs / 1000.0,
                 static_cast<double>(uploadedBytes) / 1024.0, seedCount, maxMeshlets,
                 static_cast<double>(legacyBytes) / std::max<double>(uploadedBytes, 1.0),
                 legacyUs / std::max(newUs, 1.0));

    aurora::ShaderCompilerFactory::Get().Register(previous);
}

TEST(WaterRender, TbdrSubpassChainUsesMemorylessStoresAndTileInputs)
{
    aurora::ShaderCompilerSlang compiler;
    aurora::IShaderCompiler    *previous = aurora::ShaderCompilerFactory::Get().GetCompiler();
    aurora::ShaderCompilerFactory::Get().Register(&compiler);

    NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
    auto             loaded = aurora::LoadShaderResources(bundle, aurora::API::METAL, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);

    TwoPassBuildContext ctx;
    ctx.info.backend                    = aurora::API::METAL;
    ctx.caps.supportsMemoryless         = true;
    ctx.caps.supportsTileLocalRead      = true;
    ctx.caps.supportsDepthTileLocalRead = false;
    ctx.caps.tileLocalReadRequiresAlignedSlots = true;
    ctx.caps.maxTileColorBytesPerPixel  = 64u;

    aurora::Image::Descriptor sampledColorDesc;
    sampledColorDesc.format = aurora::PixelFormat::RGBA16_SFLOAT;
    sampledColorDesc.extent = {64, 64, 1};
    sampledColorDesc.usage  = aurora::ImageUsageFlagBit::RENDER_TARGET | aurora::ImageUsageFlagBit::SAMPLED;
    ctx.sceneColorDesc      = sampledColorDesc;

    WaterRenderFeature feature(std::get<aurora::ShaderResources>(std::move(loaded)));
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.Prepare(ctx)));

    const auto encoded = EncodeWaterFrame(MakeMultiBodyFrame(WaterDebugView::NONE), {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));

    aurora::SceneRenderStageContext stage{ctx.view};
    stage.color            = {1, 0};
    stage.depth            = {1, 1};
    stage.extent           = {64, 64};
    stage.temporalResponse = {1, 2};

    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
        feature.Build(ctx, stage, std::get<aurora::FrameExtensionPayload>(encoded))));

    ASSERT_EQ(ctx.rasterPasses.size(), 4u);
    const auto &depthPass    = ctx.rasterPasses[1];
    const auto &surfacePass  = ctx.rasterPasses[2];
    const auto &reactivePass = ctx.rasterPasses[3];

    EXPECT_EQ(depthPass.profileLabel, "water.depth");
    ASSERT_EQ(depthPass.colors.size(), 3u);
    EXPECT_EQ(depthPass.colors[0].store, aurora::StoreOp::STORE);
    EXPECT_EQ(depthPass.colors[1].store, aurora::StoreOp::STORE);
    EXPECT_EQ(depthPass.colors[2].store, aurora::StoreOp::STORE);
    ASSERT_TRUE(depthPass.depth.has_value());
    EXPECT_EQ(depthPass.depth->store, aurora::StoreOp::DONT_CARE);

    EXPECT_EQ(surfacePass.profileLabel, "water.surface");
    ASSERT_EQ(surfacePass.inputAttachments.size(), 3u);
    ASSERT_EQ(surfacePass.colors.size(), 1u);
    EXPECT_EQ(surfacePass.colors[0].image, stage.color);
    EXPECT_EQ(surfacePass.colors[0].load, aurora::LoadOp::LOAD);
    EXPECT_EQ(surfacePass.colors[0].store, aurora::StoreOp::STORE);
    EXPECT_EQ(surfacePass.colors[0].slot, 3u);
    EXPECT_TRUE(surfacePass.draws[0].blend.blendEn);
    EXPECT_EQ(surfacePass.draws[0].blend.srcColor, aurora::BlendFactor::SRC_ALPHA);
    EXPECT_EQ(surfacePass.draws[0].blend.dstColor, aurora::BlendFactor::ONE_MINUS_SRC_ALPHA);

    EXPECT_EQ(reactivePass.profileLabel, "water.tsaa.reactive");
    ASSERT_EQ(reactivePass.inputAttachments.size(), 1u);
    ASSERT_EQ(reactivePass.colors.size(), 1u);
    EXPECT_EQ(reactivePass.colors[0].image, stage.temporalResponse);
    EXPECT_EQ(reactivePass.colors[0].load, aurora::LoadOp::LOAD);
    EXPECT_EQ(reactivePass.colors[0].store, aurora::StoreOp::STORE);
    EXPECT_EQ(reactivePass.colors[0].slot, 4u);

    aurora::ShaderCompilerFactory::Get().Register(previous);
}

TEST(WaterRender, NonOceanFrameSkipsFftComputePassesAndUsesFallback)
{
    aurora::ShaderCompilerSlang compiler;
    aurora::IShaderCompiler    *previous = aurora::ShaderCompilerFactory::Get().GetCompiler();
    aurora::ShaderCompilerFactory::Get().Register(&compiler);

    NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
    auto             loaded = aurora::LoadShaderResources(bundle, aurora::API::METAL, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);

    TwoPassBuildContext ctx;
    ctx.info.backend = aurora::API::METAL;
    WaterRenderFeature feature(std::get<aurora::ShaderResources>(std::move(loaded)));
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.Prepare(ctx)));

    WaterRenderFrame riverOnly;
    riverOnly.enabled   = true;
    riverOnly.drawCount = 1u;
    riverOnly.draws[0].bodyType              = WaterBodyType::RIVER;
    riverOnly.draws[0].baseElevation         = 2.f;
    riverOnly.draws[0].bedElevation          = -2.f;
    riverOnly.draws[0].flowVelocity          = {1.f, 0.f};
    riverOnly.draws[0].geometry.type         = WaterGeometryType::SIMPLE_MESH;
    riverOnly.draws[0].geometry.extentX      = 24.f;
    riverOnly.draws[0].geometry.extentZ      = 6.f;
    riverOnly.draws[0].geometry.subdivX      = 4u;
    riverOnly.draws[0].geometry.subdivZ      = 4u;
    riverOnly.draws[0].geometry.followCamera = false;

    const auto encoded = EncodeWaterFrame(riverOnly, {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));

    aurora::SceneRenderStageContext stage{ctx.view};
    stage.color            = {1, 0};
    stage.depth            = {1, 1};
    stage.extent           = {64, 64};
    stage.temporalResponse = {1, 2};

    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
        feature.Build(ctx, stage, std::get<aurora::FrameExtensionPayload>(encoded))));
    EXPECT_TRUE(ctx.computePasses.empty());
    bool foundFftFallback = false;
    for (const auto &clear : ctx.clearPasses) {
        if (clear.profileLabel == "water.fft.fallback")
            foundFftFallback = true;
    }
    EXPECT_TRUE(foundFftFallback);

    aurora::ShaderCompilerFactory::Get().Register(previous);
}

TEST(WaterRender, OceanFftDisabledSkipsFftPassesAndCustomSettingsRoundTrip)
{
    aurora::ShaderCompilerSlang compiler;
    aurora::IShaderCompiler    *previous = aurora::ShaderCompilerFactory::Get().GetCompiler();
    aurora::ShaderCompilerFactory::Get().Register(&compiler);

    NativeFileSystem bundle{FilePath(WATER_TEST_BUNDLE)};
    auto             loaded = aurora::LoadShaderResources(bundle, aurora::API::METAL, aurora::ShaderResourceMode::DEVELOPMENT);
    ASSERT_TRUE(std::holds_alternative<aurora::ShaderResources>(loaded)) << std::get<std::string>(loaded);

    TwoPassBuildContext ctx;
    ctx.info.backend = aurora::API::METAL;
    WaterRenderFeature feature(std::get<aurora::ShaderResources>(std::move(loaded)));
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(feature.Prepare(ctx)));

    WaterRenderFrame oceanNoFft = MakeMultiBodyFrame(WaterDebugView::NONE);
    oceanNoFft.draws[0]         = oceanNoFft.draws[1];
    oceanNoFft.drawCount        = 1u;
    ASSERT_EQ(oceanNoFft.draws[0].bodyType, WaterBodyType::OCEAN);
    ASSERT_GT(oceanNoFft.draws[0].gerstner.waveCount, 0u);
    oceanNoFft.draws[0].fft.enabled        = false;
    oceanNoFft.draws[0].fft.amplitudeScale = 1.75f;
    oceanNoFft.draws[0].fft.cascadeLengths = {300.f, 70.f, 12.f};

    const auto encoded = EncodeWaterFrame(oceanNoFft, {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encoded));
    const auto decoded = DecodeWaterRenderFrame(std::get<aurora::FrameExtensionPayload>(encoded));
    ASSERT_TRUE(std::holds_alternative<WaterRenderFrame>(decoded));
    EXPECT_FALSE(std::get<WaterRenderFrame>(decoded).draws[0].fft.enabled);
    EXPECT_FLOAT_EQ(std::get<WaterRenderFrame>(decoded).draws[0].fft.amplitudeScale, 1.75f);
    EXPECT_FLOAT_EQ(std::get<WaterRenderFrame>(decoded).draws[0].fft.cascadeLengths[0], 300.f);

    aurora::SceneRenderStageContext stage{ctx.view};
    stage.color            = {1, 0};
    stage.depth            = {1, 1};
    stage.extent           = {64, 64};
    stage.temporalResponse = {1, 2};
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
        feature.Build(ctx, stage, std::get<aurora::FrameExtensionPayload>(encoded))));
    for (const auto &pass : ctx.computePasses) {
        EXPECT_NE(pass.profileLabel, "water.fft.init");
        EXPECT_NE(pass.profileLabel, "water.fft.horiz");
        EXPECT_NE(pass.profileLabel, "water.fft.vert");
    }
    bool foundFftFallback = false;
    for (const auto &clear : ctx.clearPasses) {
        if (clear.profileLabel == "water.fft.fallback")
            foundFftFallback = true;
    }
    EXPECT_TRUE(foundFftFallback);

    // Re-enable FFT with custom settings and verify FFT passes execute.
    ctx.computePasses.clear();
    oceanNoFft.draws[0].fft.enabled = true;
    const auto encodedOn            = EncodeWaterFrame(oceanNoFft, {0, 1});
    ASSERT_TRUE(std::holds_alternative<aurora::FrameExtensionPayload>(encodedOn));
    ASSERT_TRUE(std::holds_alternative<aurora::FrameOperationComplete>(
        feature.Build(ctx, stage, std::get<aurora::FrameExtensionPayload>(encodedOn))));
    bool foundFftInit = false, foundFftHoriz = false, foundFftVert = false;
    for (const auto &pass : ctx.computePasses) {
        if (pass.profileLabel == "water.fft.init")
            foundFftInit = true;
        if (pass.profileLabel == "water.fft.horiz")
            foundFftHoriz = true;
        if (pass.profileLabel == "water.fft.vert")
            foundFftVert = true;
    }
    EXPECT_TRUE(foundFftInit);
    EXPECT_TRUE(foundFftHoriz);
    EXPECT_TRUE(foundFftVert);

    aurora::ShaderCompilerFactory::Get().Register(previous);
}

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
